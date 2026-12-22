// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces-export - export a Storage Spaces virtual disk over nbd (spec
 * 002): the pool on the given members is assembled by libsspaces and
 * served with the NBD protocol's fixed newstyle handshake. Read-only by
 * default: nothing is written to a member. With --read-write (spec 005)
 * a simple or mirror space that sspaces_rw_check() grants is written
 * through the library's writer, with the members opened exclusively.
 *
 * Unix socket by default; TCP only when asked, on 127.0.0.1 unless --bind
 * says otherwise. One client at a time.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include "sspaces.h"

#define NBDMAGIC		0x4e42444d41474943ULL
#define IHAVEOPT		0x49484156454F5054ULL
#define REPLY_MAGIC		0x3e889045565a9ULL
#define REQ_MAGIC		0x25609513U
#define SIMPLE_REPLY		0x67446698U

#define FLAG_FIXED_NEWSTYLE	1
#define FLAG_NO_ZEROES		2

#define OPT_EXPORT_NAME		1
#define OPT_ABORT		2
#define OPT_LIST		3
#define OPT_INFO		6
#define OPT_GO			7

#define REP_ACK			1
#define REP_SERVER		2
#define REP_INFO		3
#define REP_ERR_UNSUP		0x80000001U
#define REP_ERR_INVALID		0x80000003U
#define REP_ERR_POLICY		0x80000002U	/* a name already in use */
#define REP_ERR_UNKNOWN		0x80000006U
#define REP_ERR_TOO_BIG		0x80000009U	/* NBD spec (review T1) */

#define INFO_EXPORT		0
#define INFO_BLOCK_SIZE		3

#define TF_HAS_FLAGS		1
#define TF_READ_ONLY		2
#define TF_SEND_FLUSH		4
#define TF_SEND_FUA		8

#define CMD_FLAG_FUA		1

#define CMD_READ		0
#define CMD_WRITE		1
#define CMD_DISC		2
#define CMD_FLUSH		3
#define CMD_TRIM		4
#define CMD_WRITE_ZEROES	6

#define NBD_EPERM		1
#define NBD_EIO			5
#define NBD_ENOMEM		12
#define NBD_EINVAL		22
#define NBD_ENOSPC		28

/* exit code of a read-write refusal (plan decision 3) */
#define EXIT_RW_REFUSED		3
/* the idle time after which marks are cleared (SSC_DRT_IDLE_MS) */
#define IDLE_MS			5000

#define MAX_REQUEST		(32U << 20)
#define MAX_OPTION		4096
#define HANDSHAKE_SECS	10

/*
 * the exports of one process: the space's own name, and with --copy-views
 * (FR-080) "copy0" to "copy<copies - 1>", read-only per-copy views
 */
#define MAX_VIEWS		3

struct export {
	struct sspaces_reader *r;
	struct sspaces_writer *w;
	uint64_t size;
	const char *name;
	int verbose;
	uint32_t block;
	unsigned int views;		/* --copy-views: the copies, else 0 */
	pthread_mutex_t busy_lock;
	bool busy[1 + MAX_VIEWS];	/* one connection per name (FR-085) */
};

/* export @e: 0 the space itself, 1 + N view N */
static bool is_view(int e)
{
	return e > 0;
}

/* the transmission flags: read-only, or writable with flush and FUA */
static uint16_t tflags(const struct export *ex, int e)
{
	if (is_view(e))		/* FR-081: read-only, no flush, trim, zeroes */
		return TF_HAS_FLAGS | TF_READ_ONLY;
	return ex->w ? TF_HAS_FLAGS | TF_SEND_FLUSH | TF_SEND_FUA :
		       TF_HAS_FLAGS | TF_READ_ONLY | TF_SEND_FLUSH;
}

/* SIGTERM or SIGINT: stop at the next request and release (FR-034) */
static atomic_int stop;	/* lock-free on Linux: safe in a handler */

/*
 * SIGTERM and SIGINT stay blocked except inside the waits (ppoll with
 * this mask), so a signal is taken either before a wait starts, which
 * then returns at once, or during it: never lost between the check of
 * @stop and the wait
 */
static sigset_t wait_mask;

/*
 * a pipe written once when the export stops (a signal, or --once after
 * the read-write client): every wait polls its read end as well, so the
 * stop wakes every connection's thread, not only the one the signal hit
 */
static int stop_pipe[2] = { -1, -1 };

/* make the stop pipe readable (a full pipe is readable already) */
static void poke(void)
{
	ssize_t r = stop_pipe[1] >= 0 ? write(stop_pipe[1], "s", 1) : 0;

	(void)r;
}

static void on_stop(int sig)
{
	(void)sig;
	atomic_store(&stop, 1);
	poke();
}

/* the client socket's time limit in seconds (set_timeout()), 0 for none */
static _Thread_local int io_secs;
/* the handshake's overall deadline (CLOCK_MONOTONIC), 0 for none (P2) */
static _Thread_local struct timespec io_deadline;

/*
 * wait until @fd is ready for @events, woken by SIGTERM or SIGINT and
 * bounded by @io_secs (review m3: a client that stalls in the middle of
 * a request or the handshake no longer holds off a signal); 0 when ready
 */
static int wait_fd(int fd, short events)
{
	struct pollfd p[2] = { { fd, events, 0 }, { stop_pipe[0], POLLIN, 0 } };
	struct timespec t = { io_secs, 0 }, now;
	int n;

	for (;;) {
		if (atomic_load(&stop))
			return -1;
		/* the whole handshake, not each read, is bounded (review P2) */
		if (io_deadline.tv_sec) {
			long long left;

			clock_gettime(CLOCK_MONOTONIC, &now);
			left = (io_deadline.tv_sec - now.tv_sec) * 1000000000LL +
			       (io_deadline.tv_nsec - now.tv_nsec);
			if (left <= 0)
				return -1;
			if (!io_secs || left < (long long)io_secs * 1000000000LL) {
				t.tv_sec = left / 1000000000LL;
				t.tv_nsec = left % 1000000000LL;
			}
		}
		n = ppoll(p, 2, io_secs || io_deadline.tv_sec ? &t : NULL,
			  &wait_mask);
		if (atomic_load(&stop))
			return -1;
		if (n < 0 && errno == EINTR)
			continue;
		return n > 0 && p[0].revents ? 0 : -1;
	}
}

static int read_all(int fd, void *buf, size_t len)
{
	unsigned char *p = buf;

	while (len) {
		ssize_t n;

		if (wait_fd(fd, POLLIN))
			return -1;
		n = read(fd, p, len);
		/* non-blocking sockets (review P1): wait again */
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
			      errno == EINTR) && !atomic_load(&stop))
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int write_all(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len) {
		ssize_t n;

		if (wait_fd(fd, POLLOUT))
			return -1;
		n = write(fd, p, len);
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
			      errno == EINTR) && !atomic_load(&stop))
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static void put16(unsigned char *p, uint16_t v)
{
	p[0] = (unsigned char)(v >> 8);
	p[1] = (unsigned char)v;
}

static void put32(unsigned char *p, uint32_t v)
{
	put16(p, (uint16_t)(v >> 16));
	put16(p + 2, (uint16_t)v);
}

static void put64(unsigned char *p, uint64_t v)
{
	put32(p, (uint32_t)(v >> 32));
	put32(p + 4, (uint32_t)v);
}

static uint32_t get32(const unsigned char *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	       (uint32_t)p[2] << 8 | p[3];
}

static uint64_t get64(const unsigned char *p)
{
	return (uint64_t)get32(p) << 32 | get32(p + 4);
}

static int opt_reply(int fd, uint32_t opt, uint32_t type,
		     const void *data, uint32_t len)
{
	unsigned char h[20];

	put64(h, REPLY_MAGIC);
	put32(h + 8, opt);
	put32(h + 12, type);
	put32(h + 16, len);
	if (write_all(fd, h, sizeof(h)))
		return -1;
	return len ? write_all(fd, data, len) : 0;
}

/* the protocol limit of an export name */
#define NAME_MAX_LEN 4096

/*
 * the export a name selects: 0 for "" or the space's name, 1 + N for
 * "copy<N>" with --copy-views (FR-080); -1 for none
 */
static int name_export(const struct export *ex, const unsigned char *n,
		       uint32_t len)
{
	if (len == 0 || (strlen(ex->name) == len && !memcmp(ex->name, n, len)))
		return 0;
	if (ex->views && len == 5 && !memcmp(n, "copy", 4) &&
	    n[4] >= '0' && (unsigned int)(n[4] - '0') < ex->views)
		return 1 + (n[4] - '0');
	return -1;
}

/* claim export @e for this connection: one connection per name (FR-085) */
static bool claim(struct export *ex, int e)
{
	bool ok;

	if (!ex->views)
		return true;	/* one client at a time anyway */
	pthread_mutex_lock(&ex->busy_lock);
	ok = !ex->busy[e];
	ex->busy[e] = true;
	pthread_mutex_unlock(&ex->busy_lock);
	return ok;
}

static void unclaim(struct export *ex, int e)
{
	if (!ex->views || e < 0)
		return;
	pthread_mutex_lock(&ex->busy_lock);
	ex->busy[e] = false;
	pthread_mutex_unlock(&ex->busy_lock);
}

/* NBD_OPT_INFO and NBD_OPT_GO: 1 = go to transmission, 0 = stay, -1 end */
static int opt_info(int fd, struct export *ex, uint32_t opt,
		    const unsigned char *d, uint32_t len, int *sel)
{
	unsigned char info[18];
	uint32_t nlen = len >= 4 ? get32(d) : 0;
	int e;

	/* u32 name length, the name, u16 request count, u16 requests */
	if (len < 6 || nlen > len - 6 ||
	    len != 6 + nlen + 2u * (uint32_t)(d[4 + nlen] << 8 |
					      d[5 + nlen]))
		return opt_reply(fd, opt, REP_ERR_INVALID, NULL, 0) ? -1 : 0;
	e = name_export(ex, d + 4, nlen);
	if (e < 0)
		return opt_reply(fd, opt, REP_ERR_UNKNOWN, NULL, 0) ? -1 : 0;
	if (opt == OPT_GO && !claim(ex, e))
		return opt_reply(fd, opt, REP_ERR_POLICY, NULL, 0) ? -1 : 0;
	if (opt == OPT_GO)
		*sel = e;
	put16(info, INFO_EXPORT);
	put64(info + 2, ex->size);
	put16(info + 10, tflags(ex, e));
	if (opt_reply(fd, opt, REP_INFO, info, 12))
		return -1;
	put16(info, INFO_BLOCK_SIZE);
	put32(info + 2, ex->block);
	put32(info + 6, ex->block > 4096 ? ex->block : 4096);
	put32(info + 10, MAX_REQUEST);
	if (opt_reply(fd, opt, REP_INFO, info, 14))
		return -1;
	if (opt_reply(fd, opt, REP_ACK, NULL, 0))
		return -1;
	return opt == OPT_GO;
}

static int handshake_inner(int fd, struct export *ex, int *sel);

/*
 * the handshake: 1 = transmission of export *@sel, 0 = the client left;
 * HANDSHAKE_SECS for all of it, however slowly a client sends (P2)
 */
static int handshake(int fd, struct export *ex, int *sel)
{
	int ret;

	clock_gettime(CLOCK_MONOTONIC, &io_deadline);
	io_deadline.tv_sec += HANDSHAKE_SECS;
	ret = handshake_inner(fd, ex, sel);
	io_deadline.tv_sec = 0;
	io_deadline.tv_nsec = 0;
	return ret;
}

static int handshake_inner(int fd, struct export *ex, int *sel)
{
	unsigned char h[18], cf[4], *data = NULL;
	uint32_t cflags;
	unsigned int v;
	int ret = 0;

	*sel = -1;

	put64(h, NBDMAGIC);
	put64(h + 8, IHAVEOPT);
	put16(h + 16, FLAG_FIXED_NEWSTYLE | FLAG_NO_ZEROES);
	if (write_all(fd, h, 18) || read_all(fd, cf, 4))
		return 0;
	cflags = get32(cf);
	if (!(cflags & FLAG_FIXED_NEWSTYLE) ||
	    (cflags & ~(uint32_t)(FLAG_FIXED_NEWSTYLE | FLAG_NO_ZEROES)))
		return 0;
	data = malloc(MAX_OPTION);
	if (!data)
		return 0;
	for (;;) {
		unsigned char oh[16];
		uint32_t opt, len;

		if (read_all(fd, oh, 16) || get64(oh) != IHAVEOPT)
			break;
		opt = get32(oh + 8);
		len = get32(oh + 12);
		if (len > MAX_OPTION) {
			/* drain it, then refuse */
			while (len) {
				uint32_t n = len > MAX_OPTION ? MAX_OPTION : len;

				if (read_all(fd, data, n))
					goto out;
				len -= n;
			}
			/* an option too long to take (NBD spec; review L32) */
			if (opt_reply(fd, opt, REP_ERR_TOO_BIG, NULL, 0))
				goto out;
			continue;
		}
		if (len && read_all(fd, data, len))
			break;
		if (opt == OPT_EXPORT_NAME) {
			unsigned char r[10];

			*sel = name_export(ex, data, len);
			if (*sel < 0)
				break;	/* no error reply exists: close */
			if (!claim(ex, *sel)) {
				*sel = -1;
				break;	/* in use: as unknown, close */
			}
			put64(r, ex->size);
			put16(r + 8, tflags(ex, *sel));
			if (write_all(fd, r, 10))
				break;
			if (!(cflags & FLAG_NO_ZEROES)) {
				unsigned char z[124] = { 0 };

				if (write_all(fd, z, sizeof(z)))
					break;
			}
			ret = 1;
			break;
		}
		if (opt == OPT_ABORT) {
			opt_reply(fd, opt, REP_ACK, NULL, 0);
			break;
		}
		if (opt == OPT_LIST) {
			unsigned char item[4 + NAME_MAX_LEN];
			uint32_t n = (uint32_t)strlen(ex->name);

			/*
			 * the whole name, never cut (review L31: a cut name
			 * cannot be selected), and only a name that NBD_OPT_GO
			 * can carry: u32 length, the name, u16 request count
			 * in one option of at most MAX_OPTION bytes (1.0.2
			 * review); a longer one is not listed (the empty
			 * name still selects it)
			 */
			if (n <= NAME_MAX_LEN && 6 + (uint64_t)n <= MAX_OPTION) {
				put32(item, n);
				memcpy(item + 4, ex->name, n);
				if (opt_reply(fd, opt, REP_SERVER, item, 4 + n))
					break;
			}
			/* the per-copy views (FR-080) */
			for (v = 0; v < ex->views; v++) {
				put32(item, 5);
				memcpy(item + 4, "copy", 4);
				item[8] = (unsigned char)('0' + v);
				if (opt_reply(fd, opt, REP_SERVER, item, 9))
					goto out;
			}
			if (opt_reply(fd, opt, REP_ACK, NULL, 0))
				break;
			continue;
		}
		if (opt == OPT_INFO || opt == OPT_GO) {
			int r = opt_info(fd, ex, opt, data, len, sel);

			if (r < 0)
				break;
			if (r > 0) {
				ret = 1;
				break;
			}
			continue;
		}
		if (opt_reply(fd, opt, REP_ERR_UNSUP, NULL, 0))
			break;
	}
out:
	free(data);
	return ret;
}

static int simple_reply(int fd, uint32_t error, uint64_t cookie)
{
	unsigned char r[16];

	put32(r, SIMPLE_REPLY);
	put32(r + 4, error);
	put64(r + 8, cookie);
	return write_all(fd, r, 16);
}

static uint32_t nbd_err(int code)
{
	return code == -ENOMEM ? NBD_ENOMEM : code == -ENOSPC ? NBD_ENOSPC :
	       code == -EINVAL ? NBD_EINVAL : NBD_EIO;
}

/*
 * wait for the next request, woken by SIGTERM or SIGINT (-1: stop); in
 * read-write mode, after IDLE_MS without one, the writer flushes and
 * clears its marks (plan decision 5)
 */
static int wait_request(int fd, const struct export *ex, bool *dirty)
{
	struct pollfd p[2] = { { fd, POLLIN, 0 }, { stop_pipe[0], POLLIN, 0 } };
	struct timespec idle = { IDLE_MS / 1000, (IDLE_MS % 1000) * 1000000L };
	struct sspaces_err err;
	int n;

	for (;;) {
		if (atomic_load(&stop))
			return -1;
		n = ppoll(p, 2, ex->w && *dirty ? &idle : NULL, &wait_mask);
		if (atomic_load(&stop) || (n > 0 && !p[0].revents))
			return -1;
		if (n < 0 && errno == EINTR)
			continue;
		if (n)
			return 0;
		if (sspaces_writer_idle(ex->w, &err))
			fprintf(stderr, "sspaces-export: %s\n",
				sspaces_text(err.msg));
		*dirty = false;
		return 0;
	}
}

/* a write request: the payload, then the writer (FR-021, FR-022) */
static int do_write(int fd, const struct export *ex, unsigned char *buf,
		    uint16_t cflags, uint64_t cookie, uint64_t off,
		    uint32_t len, bool *dirty)
{
	struct sspaces_err err;
	uint32_t left = len;
	int ret;

	if (len > MAX_REQUEST) {
		while (left) {
			uint32_t n = left > MAX_REQUEST ? MAX_REQUEST : left;

			if (read_all(fd, buf, n))
				return -1;
			left -= n;
		}
		return simple_reply(fd, NBD_EINVAL, cookie);
	}
	if (read_all(fd, buf, len))
		return -1;
	if (off > ex->size || len > ex->size - off)
		return simple_reply(fd, NBD_EINVAL, cookie);
	/* the reply only when every copy holds the data (FR-022) */
	ret = sspaces_write(ex->w, off, buf, len,
			    cflags & CMD_FLAG_FUA ? SSPACES_WRITE_FUA : 0, &err);
	if (ret)
		fprintf(stderr, "sspaces-export: write at %llu: %s\n",
			(unsigned long long)off, sspaces_text(err.msg));
	*dirty = true;
	return simple_reply(fd, ret ? nbd_err(ret) : 0, cookie);
}

/* transmission until the client disconnects */
/*
 * a request to a per-copy view (FR-080, FR-081, FR-086): reads of that
 * copy only; a write's payload is drained and refused with EPERM, as are
 * trim and write-zeroes; flush is not offered. 0, or -1 to end.
 */
static int view_request(int fd, struct export *ex, int e, unsigned char *buf,
			uint16_t type, uint64_t cookie, uint64_t off,
			uint32_t len)
{
	struct sspaces_err err;
	uint32_t left = len;
	int ret;

	if (type == CMD_WRITE) {
		while (left) {
			uint32_t n = left > MAX_REQUEST ? MAX_REQUEST : left;

			if (read_all(fd, buf, n))
				return -1;
			left -= n;
		}
		return simple_reply(fd, NBD_EPERM, cookie);
	}
	if (type == CMD_TRIM || type == CMD_WRITE_ZEROES)
		return simple_reply(fd, NBD_EPERM, cookie);
	if (type != CMD_READ || len > MAX_REQUEST || off > ex->size ||
	    len > ex->size - off)
		return simple_reply(fd, NBD_EINVAL, cookie);
	ret = sspaces_writer_read_copy(ex->w, (unsigned int)(e - 1), off, buf,
				       len, &err);
	if (ret) {
		fprintf(stderr, "sspaces-export: copy%d: read at %llu: %s\n",
			e - 1, (unsigned long long)off, sspaces_text(err.msg));
		return simple_reply(fd, nbd_err(ret == -EINVAL ? -EIO : ret),
				    cookie);
	}
	return simple_reply(fd, 0, cookie) || write_all(fd, buf, len);
}

static void transmission(int fd, struct export *ex, int e)
{
	unsigned char *buf = malloc(MAX_REQUEST);
	bool dirty = false;

	if (!buf)
		return;
	for (;;) {
		unsigned char q[28];
		struct sspaces_err err;
		uint16_t type, cflags;
		uint64_t cookie, off;
		uint32_t len;

		if (wait_request(fd, ex, &dirty))
			break;
		if (read_all(fd, q, 28) || get32(q) != REQ_MAGIC)
			break;
		cflags = (uint16_t)(q[4] << 8 | q[5]);
		type = (uint16_t)(q[6] << 8 | q[7]);
		cookie = get64(q + 8);
		off = get64(q + 16);
		len = get32(q + 24);
		if (type == CMD_DISC)
			break;
		if (is_view(e)) {
			if (view_request(fd, ex, e, buf, type, cookie, off, len))
				break;
			continue;
		}
		if (type == CMD_WRITE && ex->w) {
			if (do_write(fd, ex, buf, cflags, cookie, off, len,
				     &dirty))
				break;
			continue;
		}
		if (type == CMD_FLUSH && ex->w) {
			int ret = sspaces_flush(ex->w, &err);

			if (ret)
				fprintf(stderr, "sspaces-export: flush: %s\n",
					sspaces_text(err.msg));
			if (simple_reply(fd, ret ? NBD_EIO : 0, cookie))
				break;
			continue;
		}
		/* no trim and no write-zeroes in 2.0 (FR-024, decision 4) */
		if ((type == CMD_TRIM || type == CMD_WRITE_ZEROES) && ex->w) {
			if (simple_reply(fd, NBD_EINVAL, cookie))
				break;
			continue;
		}
		if (type == CMD_WRITE) {
			/* read and drop the payload: the export is read-only */
			uint32_t left = len;

			while (left) {
				uint32_t n = left > MAX_REQUEST ? MAX_REQUEST :
					     left;

				if (read_all(fd, buf, n))
					goto out;
				left -= n;
			}
			if (simple_reply(fd, NBD_EPERM, cookie))
				break;
			continue;
		}
		if (type == CMD_FLUSH) {
			if (simple_reply(fd, 0, cookie))
				break;
			continue;
		}
		/* writing commands on a read-only export: EPERM (L32) */
		if (type == CMD_TRIM || type == CMD_WRITE_ZEROES) {
			if (simple_reply(fd, NBD_EPERM, cookie))
				break;
			continue;
		}
		if (type != CMD_READ) {
			if (simple_reply(fd, NBD_EINVAL, cookie))
				break;
			continue;
		}
		if (len > MAX_REQUEST || off > ex->size ||
		    len > ex->size - off) {
			if (simple_reply(fd, NBD_EINVAL, cookie))
				break;
			continue;
		}
		if (ex->w ? sspaces_writer_read(ex->w, off, buf, len, &err) :
		    sspaces_read(ex->r, off, buf, len, &err)) {
			fprintf(stderr, "sspaces-export: read at %llu: %s\n",
				(unsigned long long)off, sspaces_text(err.msg));
			if (simple_reply(fd, err.code == -ENOMEM ? NBD_ENOMEM :
					 NBD_EIO, cookie))
				break;
			continue;
		}
		if (simple_reply(fd, 0, cookie) || write_all(fd, buf, len))
			break;
	}
out:
	free(buf);
}

static void set_timeout(int fd, int secs);

/* --once with views: the read-write client is done, not a signal */
static atomic_int once_done;

/* one connection of the threaded loop (plan decision 12) */
struct conn {
	pthread_t t;
	int fd;
	struct export *ex;
	int once;
	atomic_int done;
	bool used;
};

#define MAX_CONNS	8	/* the space and up to three views, and spares */

static void end_export(void)
{
	atomic_store(&stop, 1);
	poke();
}

static void *conn_main(void *arg)
{
	struct conn *c = arg;
	struct export *ex = c->ex;
	struct sspaces_err err;
	int sel = -1;

	set_timeout(c->fd, HANDSHAKE_SECS);
	if (handshake(c->fd, ex, &sel)) {
		set_timeout(c->fd, 0);
		if (is_view(sel))
			fprintf(stderr, "sspaces-export: copy%d: connected\n",
				sel - 1);
		transmission(c->fd, ex, sel);
		if (is_view(sel))
			fprintf(stderr, "sspaces-export: copy%d: disconnected\n",
				sel - 1);
		/* the read-write export: the release at disconnect */
		if (sel == 0 && sspaces_writer_idle(ex->w, &err))
			fprintf(stderr, "sspaces-export: %s\n",
				sspaces_text(err.msg));
		/* --once: the read-write client's end ends the views (FR-085) */
		if (sel == 0 && c->once) {
			atomic_store(&once_done, 1);
			end_export();
		}
	}
	unclaim(ex, sel);
	close(c->fd);
	atomic_store(&c->done, 1);
	return NULL;
}

/*
 * --copy-views: a thread per connection; the writer's lock serialises
 * every request across them (FR-051, FR-082); at the end every connection
 * is woken (the stop pipe) and joined before the writer is released
 */
static int serve_threads(int lfd, struct export *ex, int once)
{
	static struct conn conns[MAX_CONNS];
	int rc = 0, i;

	for (;;) {
		struct pollfd lp[2] = { { lfd, POLLIN, 0 },
					{ stop_pipe[0], POLLIN, 0 } };
		int cfd;

		for (i = 0; i < MAX_CONNS; i++)
			if (conns[i].used && atomic_load(&conns[i].done)) {
				pthread_join(conns[i].t, NULL);
				conns[i].used = false;
			}
		if (atomic_load(&stop))
			break;
		if (ppoll(lp, 2, NULL, &wait_mask) < 0 && errno != EINTR) {
			perror("sspaces-export: poll");
			rc = 1;
			break;
		}
		if (atomic_load(&stop) || !lp[0].revents)
			continue;
		/* non-blocking: a client that stops reading cannot hold a
		 * thread past the stop (review P1)
		 */
		cfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno != EAGAIN && errno != EINTR &&
			    errno != ECONNABORTED && errno != EPROTO) {
				/* log and back off, never spin (review P3) */
				perror("sspaces-export: accept");
				nanosleep(&(struct timespec){ 0, 100000000L }, NULL);
			}
			continue;
		}
		/* threads that ended meanwhile free their slots (P2) */
		for (i = 0; i < MAX_CONNS; i++)
			if (conns[i].used && atomic_load(&conns[i].done)) {
				pthread_join(conns[i].t, NULL);
				conns[i].used = false;
			}
		for (i = 0; i < MAX_CONNS && conns[i].used; i++)
			;
		if (i == MAX_CONNS) {
			close(cfd);	/* every name is served already */
			continue;
		}
		conns[i].fd = cfd;
		conns[i].ex = ex;
		conns[i].once = once;
		atomic_store(&conns[i].done, 0);
		conns[i].used = true;
		/* the threads inherit the blocked signals; they wait in ppoll */
		if (pthread_create(&conns[i].t, NULL, conn_main, &conns[i])) {
			conns[i].used = false;
			close(cfd);
		}
	}
	end_export();
	for (i = 0; i < MAX_CONNS; i++)
		if (conns[i].used) {
			pthread_join(conns[i].t, NULL);
			conns[i].used = false;
		}
	return rc;
}

static void print_usage(FILE *f)
{
	fprintf(f, "Usage: sspaces-export (--socket PATH | --port N [--bind ADDR])\n"
		"                      [--space NAME|GUID] [--copy N | --read-write\n"
		"                      [--compare-copies]] [--once] DEVICE...\n"
		"Export a Storage Spaces virtual disk over nbd, read-only unless\n"
		"--read-write is given: then the members are opened read-write and\n"
		"exclusively, and no other host may use the pool at the same time.\n\n"
		"  --socket PATH   listen on this Unix socket\n"
		"  --port N        listen on this TCP port instead\n"
		"  --bind ADDR     TCP address to listen on (default 127.0.0.1)\n"
		"  --space S       the virtual disk, by name or GUID (default: the\n"
		"                  only one)\n"
		"  --copy N        serve copy N of a mirror alone, without comparing\n"
		"                  (where the copies differ: read each copy)\n"
		"  --read-write    serve a simple or mirror space writable (exit 3\n"
		"                  when it may not be written)\n"
		"  --compare-copies with --read-write: compare every mirror copy\n"
		"                  with copy 0 first and repair what differs\n"
		"  --source-copy N with --compare-copies: copy N is the source of\n"
		"                  the comparison and of the resync (default 0)\n"
		"  --copy-views    with --read-write on a mirror: also serve each\n"
		"                  copy read-only as the export copy0, copy1 (copy2)\n"
		"  --once          exit after the first client\n");
}

/* the user's space to export: by name or GUID, or the only one */
static int pick_space(const struct sspaces_set *s, const char *want,
		      unsigned int *pool, unsigned int *space)
{
	unsigned int i, j, found = 0;

	for (i = 0; i < s->n_pools; i++) {
		const struct sspaces_pool *p = &s->pools[i];

		if (p->error.code)
			continue;
		for (j = 0; j < p->n_spaces; j++) {
			const struct sspaces_space *sp = &p->spaces[j];
			char g[SSPACES_GUID_STRLEN];

			if (sp->kind != 2)
				continue;
			sspaces_guid_str(sp->guid, g);
			if (want && strcmp(want, sp->name) &&
			    strcasecmp(want, g))
				continue;
			*pool = i;
			*space = j;
			found++;
		}
	}
	return found == 1 ? 0 : found ? -2 : -1;
}

static void set_timeout(int fd, int secs)
{
	struct timeval tv = { .tv_sec = secs };

	io_secs = secs;	/* the waits of read_all() and write_all() too */
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/*
 * a Unix socket left behind by a killed server blocks the next start
 * (review L14): remove it only when it is a socket and nobody listens on
 * it (connect fails with ECONNREFUSED); a live socket or any other kind of
 * file stays, and bind() then reports it. The probe does not block: a
 * live server with a full backlog answers EAGAIN (or EINPROGRESS), which
 * counts as live, as a connection does (1.0.2 review).
 *
 * A server that has bound the path but not yet called listen() also
 * refuses, so a second export started in that instant on the same path
 * removes the first one's socket name. Accepted: two exports on one path
 * is a mistake of the caller, and the first keeps serving its open
 * connections.
 */
static void drop_stale_socket(const struct sockaddr_un *a)
{
	struct stat st;
	int fd;

	if (lstat(a->sun_path, &st) || !S_ISSOCK(st.st_mode))
		return;
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return;
	/* only "nobody listens" removes it; success or anything else keeps */
	if (connect(fd, (const struct sockaddr *)a, sizeof(*a)) &&
	    errno == ECONNREFUSED)
		unlink(a->sun_path);
	close(fd);
}

static int listen_on(const char *sock, int port, const char *bind_addr)
{
	int fd, one = 1;
	mode_t mask;
	bool bad;

	if (sock) {
		struct sockaddr_un a = { .sun_family = AF_UNIX };

		if (strlen(sock) >= sizeof(a.sun_path)) {
			fprintf(stderr, "sspaces-export: socket path too long\n");
			return -1;
		}
		strcpy(a.sun_path, sock);
		drop_stale_socket(&a);
		fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
		/*
		 * review S8: the socket is the whole space to whoever can
		 * connect: owner only (umask 0077), whatever the caller's umask
		 */
		mask = umask(0077);
		bad = fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a));
		umask(mask);
		if (bad || listen(fd, 8)) {
			perror(sock);
			if (fd >= 0)
				close(fd);
			return -1;
		}
		return fd;
	}
	{
		struct sockaddr_in a = { .sin_family = AF_INET,
					 .sin_port = htons((uint16_t)port) };

		if (inet_pton(AF_INET, bind_addr, &a.sin_addr) != 1) {
			fprintf(stderr, "sspaces-export: bad address %s\n",
				bind_addr);
			return -1;
		}
		fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0 ||
		    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one,
			       sizeof(one)) ||
		    bind(fd, (struct sockaddr *)&a, sizeof(a)) ||
		    listen(fd, 8)) {
			perror("sspaces-export: listen");
			if (fd >= 0)
				close(fd);
			return -1;
		}
		return fd;
	}
}

int main(int argc, char **argv)
{
	unsigned long v;
	static const struct option opts[] = {
		{ "socket", required_argument, NULL, 's' },
		{ "port", required_argument, NULL, 'p' },
		{ "bind", required_argument, NULL, 'b' },
		{ "space", required_argument, NULL, 'S' },
		{ "once", no_argument, NULL, 'o' },
		{ "copy", required_argument, NULL, 'c' },
		{ "read-write", no_argument, NULL, 'w' },
		{ "compare-copies", no_argument, NULL, 'C' },
		{ "source-copy", required_argument, NULL, 'n' },
		{ "copy-views", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ "version", no_argument, NULL, 'V' },
		{ NULL, 0, NULL, 0 },
	};
	const char *sock = NULL, *bind_addr = "127.0.0.1", *want = NULL;
	struct sspaces_err err = { 0 };
	struct sspaces_set *s;
	struct export ex = { 0 };
	unsigned int pool = 0, space = 0, i;
	int port = 0, once = 0, served = 0, c, lfd, rc = 1, copy = -1;
	int rw = 0, compare = 0, source = -1, views = 0;

	while ((c = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
		switch (c) {
		case 's':
			sock = optarg;
			break;
		case 'p':
			if (sspaces_parse_uint(optarg, 65535, &v) || !v) {
				print_usage(stderr);
				return 2;
			}
			port = (int)v;
			break;
		case 'b':
			bind_addr = optarg;
			break;
		case 'S':
			want = optarg;
			break;
		case 'o':
			once = 1;
			break;
		case 'c':
			if (sspaces_parse_uint(optarg, INT_MAX, &v))
				copy = -1;
			else
				copy = (int)v;
			if (copy < 0) {
				print_usage(stderr);
				return 2;
			}
			break;
		case 'w':
			rw = 1;
			break;
		case 'C':
			compare = 1;
			break;
		case 'n':
			if (sspaces_parse_uint(optarg, MAX_VIEWS - 1, &v)) {
				print_usage(stderr);
				return 2;
			}
			source = (int)v;
			break;
		case 'v':
			views = 1;
			break;
		case 'h':
			print_usage(stdout);
			return 0;
		case 'V':
			printf("%s (linux-storage-spaces) %s\n", "sspaces-export",
			       SSPACES_VERSION);
			return 0;
		default:
			print_usage(stderr);
			return 2;
		}
	}
	/* FR-004: --copy stays read-only; --compare-copies needs -w */
	if (optind >= argc || (!sock == !port) || port < 0 || port > 65535 ||
	    (rw && copy >= 0) || (compare && !rw) ||
	    (source >= 0 && !compare) || (views && !rw)) {
		print_usage(stderr);
		return 2;
	}
	s = sspaces_scan((const char *const *)argv + optind,
			 (unsigned int)(argc - optind), &err);
	if (!s) {
		fprintf(stderr, "sspaces-export: %s\n", sspaces_text(err.msg));
		return 1;
	}
	for (i = 0; i < s->n_failed; i++)
		fprintf(stderr, "sspaces-export: %s\n", sspaces_text(s->failed[i].err.msg));
	for (i = 0; i < s->n_pools; i++)
		if (s->pools[i].error.code)
			fprintf(stderr, "sspaces-export: %s\n",
				s->pools[i].error.msg);
	c = pick_space(s, want, &pool, &space);
	if (c) {
		fprintf(stderr, "sspaces-export: %s\n", c == -2 ?
			"more than one virtual disk: choose one with --space" :
			"no such virtual disk");
		goto out;
	}
	ex.block = 1;
	/* FR-080, FR-081: views of a mirror only, and no name clash */
	if (views) {
		const struct sspaces_space *sp = &s->pools[pool].spaces[space];

		if (sp->resiliency != SSPACES_MIRROR) {
			fprintf(stderr, "sspaces-export: --copy-views: %s %s\n",
				sspaces_text(sp->name),
				"is not a mirror: it has no copies");
			rc = 2;
			goto out;
		}
		if (!strncmp(sp->name, "copy", 4) && sp->name[4] >= '0' &&
		    sp->name[4] <= '2' && !sp->name[5]) {
			fprintf(stderr, "sspaces-export: --copy-views: %s %s\n",
				sspaces_text(sp->name), "is the name of a view");
			rc = 2;
			goto out;
		}
	}
	if (rw) {
		const struct sspaces_rw_verdict *vd;
		char line[512];

		c = sspaces_writer_open(s, pool, space,
					(compare ? SSPACES_WRITE_COMPARE : 0) |
					(source >= 0 ?
					 SSPACES_WRITE_SOURCE(source) : 0),
					&ex.w, &err);
		if (c) {
			fprintf(stderr, "sspaces-export: %s\n",
				sspaces_text(err.msg));
			if (c == -EBUSY)
				fprintf(stderr, "%s: a member is in use elsewhere\n",
					"sspaces-export");
			if (c == -EROFS)
				rc = EXIT_RW_REFUSED;
			goto out;
		}
		vd = sspaces_writer_verdict(ex.w);
		if (vd->table_state == SSPACES_TABLE_MARKS ||
		    vd->table_state == SSPACES_TABLE_TORN) {
			fprintf(stderr, "sspaces-export: %s: resynced from copy 0%s\n",
				vd->table_state == SSPACES_TABLE_TORN ?
				"a torn or invalid table slot" :
				"marked groups in the dirty region table",
				vd->table_state == SSPACES_TABLE_TORN ?
				" (a full resync)" : "");
			fprintf(stderr, "%s: %s\n", "sspaces-export",
				"after a crash of a Linux writer, set the pool up read-write on Linux once before Windows uses it");
		}
		if (sspaces_writer_report(ex.w, line, sizeof(line)) > 0)
			fprintf(stderr, "sspaces-export: %s\n", line);
		fprintf(stderr, "%s: %s\n", "sspaces-export",
			"members open read-write: no other host may use this pool until the export ends");
		if (views)
			ex.views = sspaces_writer_copies(ex.w);
		ex.size = sspaces_writer_size(ex.w);
		ex.block = sspaces_writer_block(ex.w);
	} else {
		struct sspaces_open_opts oo = { 0, copy };

		c = sspaces_space_open2(s, pool, space, &oo, &ex.r, &err);
		if (c) {
			fprintf(stderr, "sspaces-export: %s\n",
				sspaces_text(err.msg));
			goto out;
		}
		ex.size = sspaces_reader_size(ex.r);
	}
	ex.name = s->pools[pool].spaces[space].name;
	pthread_mutex_init(&ex.busy_lock, NULL);
	if (pipe2(stop_pipe, O_CLOEXEC | O_NONBLOCK)) {
		perror("sspaces-export: pipe");
		goto out;
	}
	signal(SIGPIPE, SIG_IGN);
	{
		/* taken only inside the waits (ppoll with wait_mask) */
		struct sigaction sa;
		sigset_t blk;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_stop;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigemptyset(&blk);
		sigaddset(&blk, SIGTERM);
		sigaddset(&blk, SIGINT);
		sigprocmask(SIG_BLOCK, &blk, &wait_mask);
		sigdelset(&wait_mask, SIGTERM);
		sigdelset(&wait_mask, SIGINT);
	}
	lfd = listen_on(sock, port, bind_addr);
	if (lfd < 0)
		goto out;
	fprintf(stderr, "sspaces-export: serving %s (%llu bytes) %s on %s%s\n",
		sspaces_text(ex.name), (unsigned long long)ex.size,
		ex.w ? "read-write" : "read-only", sock ? sock : bind_addr,
		sock ? "" : " (TCP)");
	if (ex.views)
		fprintf(stderr, "sspaces-export: per-copy views (read-only):%s%s%s\n",
			" copy0", ex.views > 1 ? " copy1" : "",
			ex.views > 2 ? " copy2" : "");
	rc = 0;
	if (ex.views) {
		rc = serve_threads(lfd, &ex, once);
		goto served;
	}
	do {
		struct pollfd lp[2] = { { lfd, POLLIN, 0 },
					{ stop_pipe[0], POLLIN, 0 } };
		int cfd, sel;

		/* wait for a client, woken by SIGTERM or SIGINT */
		if (!atomic_load(&stop) && ppoll(lp, 2, NULL, &wait_mask) < 0 &&
		    errno != EINTR) {
			perror("sspaces-export: poll");
			rc = 1;
			break;
		}
		if (atomic_load(&stop))
			break;
		cfd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (cfd < 0) {
			if (atomic_load(&stop))
				break;
			if (errno == EAGAIN)
				continue;
			/* a client that went away before accept (L29) */
			if (errno == EINTR || errno == ECONNABORTED ||
			    errno == EPROTO)
				continue;
			perror("sspaces-export: accept");
			rc = 1;
			break;
		}
		/*
		 * review S8: one client at a time, so a client that connects
		 * and sends nothing must not hold the server: the handshake
		 * has HANDSHAKE_SECS; a connected client may then be idle
		 */
		set_timeout(cfd, HANDSHAKE_SECS);
		if (handshake(cfd, &ex, &sel)) {
			set_timeout(cfd, 0);
			transmission(cfd, &ex, sel);
			served = 1;
			/* the release at disconnect: flushed, marks cleared */
			if (ex.w && sspaces_writer_idle(ex.w, &err))
				fprintf(stderr, "sspaces-export: %s\n",
					sspaces_text(err.msg));
		}
		close(cfd);
	} while ((!once || !served) && !atomic_load(&stop));	/* --once: a served client (L30) */
served:
	if (atomic_load(&stop) && !atomic_load(&once_done))
		fprintf(stderr, "sspaces-export: stopped by a signal%s\n",
			ex.w ? ": releasing (flush, clean table)" : "");
	close(lfd);
	if (sock)
		unlink(sock);
out:
	if (ex.w && sspaces_writer_close(ex.w, &err)) {
		fprintf(stderr, "sspaces-export: %s\n", sspaces_text(err.msg));
		rc = 1;
	}
	sspaces_space_close(ex.r);
	sspaces_free(s);
	return rc;
}
