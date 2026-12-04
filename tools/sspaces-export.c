// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces-export - export a Storage Spaces virtual disk read-only over nbd
 * (spec 002): the pool on the given members is assembled by libsspaces
 * and served with the NBD protocol's fixed newstyle handshake. Nothing is
 * ever written to a member.
 *
 * Unix socket by default; TCP only when asked, on 127.0.0.1 unless --bind
 * says otherwise. One client at a time.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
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
#define REP_ERR_UNKNOWN		0x80000006U
#define REP_ERR_TOO_BIG		0x80000009U	/* NBD spec (review T1) */

#define INFO_EXPORT		0
#define INFO_BLOCK_SIZE		3

#define TF_HAS_FLAGS		1
#define TF_READ_ONLY		2
#define TF_SEND_FLUSH		4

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

#define MAX_REQUEST		(32U << 20)
#define MAX_OPTION		4096

struct export {
	struct sspaces_reader *r;
	uint64_t size;
	const char *name;
	int verbose;
};

static int read_all(int fd, void *buf, size_t len)
{
	unsigned char *p = buf;

	while (len) {
		ssize_t n = read(fd, p, len);

		if (n < 0 && errno == EINTR)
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
		ssize_t n = write(fd, p, len);

		if (n < 0 && errno == EINTR)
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

/* an export name the client may ask for: "" or the space's name */
static int name_ok(const struct export *ex, const unsigned char *n,
		   uint32_t len)
{
	return len == 0 || (strlen(ex->name) == len &&
			    !memcmp(ex->name, n, len));
}

/* NBD_OPT_INFO and NBD_OPT_GO: 1 = go to transmission, 0 = stay, -1 end */
static int opt_info(int fd, const struct export *ex, uint32_t opt,
		    const unsigned char *d, uint32_t len)
{
	unsigned char info[18];
	uint32_t nlen = len >= 4 ? get32(d) : 0;

	/* u32 name length, the name, u16 request count, u16 requests */
	if (len < 6 || nlen > len - 6 ||
	    len != 6 + nlen + 2u * (uint32_t)(d[4 + nlen] << 8 |
					      d[5 + nlen]))
		return opt_reply(fd, opt, REP_ERR_INVALID, NULL, 0) ? -1 : 0;
	if (!name_ok(ex, d + 4, nlen))
		return opt_reply(fd, opt, REP_ERR_UNKNOWN, NULL, 0) ? -1 : 0;
	put16(info, INFO_EXPORT);
	put64(info + 2, ex->size);
	put16(info + 10, TF_HAS_FLAGS | TF_READ_ONLY | TF_SEND_FLUSH);
	if (opt_reply(fd, opt, REP_INFO, info, 12))
		return -1;
	put16(info, INFO_BLOCK_SIZE);
	put32(info + 2, 1);
	put32(info + 6, 4096);
	put32(info + 10, MAX_REQUEST);
	if (opt_reply(fd, opt, REP_INFO, info, 14))
		return -1;
	if (opt_reply(fd, opt, REP_ACK, NULL, 0))
		return -1;
	return opt == OPT_GO;
}

/* the handshake: 1 = transmission, 0 = the client left */
static int handshake(int fd, const struct export *ex)
{
	unsigned char h[18], cf[4], *data = NULL;
	uint32_t cflags;
	int ret = 0;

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

			if (!name_ok(ex, data, len))
				break;	/* no error reply exists: close */
			put64(r, ex->size);
			put16(r + 8, TF_HAS_FLAGS | TF_READ_ONLY |
			      TF_SEND_FLUSH);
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
			if (opt_reply(fd, opt, REP_ACK, NULL, 0))
				break;
			continue;
		}
		if (opt == OPT_INFO || opt == OPT_GO) {
			int r = opt_info(fd, ex, opt, data, len);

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

/* transmission until the client disconnects */
static void transmission(int fd, const struct export *ex)
{
	unsigned char *buf = malloc(MAX_REQUEST);

	if (!buf)
		return;
	for (;;) {
		unsigned char q[28];
		struct sspaces_err err;
		uint16_t type;
		uint64_t cookie, off;
		uint32_t len;

		if (read_all(fd, q, 28) || get32(q) != REQ_MAGIC)
			break;
		type = (uint16_t)(q[6] << 8 | q[7]);
		cookie = get64(q + 8);
		off = get64(q + 16);
		len = get32(q + 24);
		if (type == CMD_DISC)
			break;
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
		if (sspaces_read(ex->r, off, buf, len, &err)) {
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

static void print_usage(FILE *f)
{
	fprintf(f, "Usage: sspaces-export (--socket PATH | --port N [--bind ADDR])\n"
		"                      [--space NAME|GUID] [--copy N] [--once] DEVICE...\n"
		"Export a Storage Spaces virtual disk read-only over nbd. The\n"
		"members are opened read-only and nothing is written.\n\n"
		"  --socket PATH   listen on this Unix socket\n"
		"  --port N        listen on this TCP port instead\n"
		"  --bind ADDR     TCP address to listen on (default 127.0.0.1)\n"
		"  --space S       the virtual disk, by name or GUID (default: the\n"
		"                  only one)\n"
		"  --copy N        serve copy N of a mirror alone, without comparing\n"
		"                  (where the copies differ: read each copy)\n"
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

#define HANDSHAKE_SECS	10

static void set_timeout(int fd, int secs)
{
	struct timeval tv = { .tv_sec = secs };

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
	if (optind >= argc || (!sock == !port) || port < 0 || port > 65535) {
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
	{
		struct sspaces_open_opts oo = { 0, copy };

		c = sspaces_space_open2(s, pool, space, &oo, &ex.r, &err);
	}
	if (c) {
		fprintf(stderr, "sspaces-export: %s\n", sspaces_text(err.msg));
		goto out;
	}
	ex.size = sspaces_reader_size(ex.r);
	ex.name = s->pools[pool].spaces[space].name;
	signal(SIGPIPE, SIG_IGN);
	lfd = listen_on(sock, port, bind_addr);
	if (lfd < 0)
		goto out;
	fprintf(stderr, "sspaces-export: serving %s (%llu bytes) read-only on %s%s\n",
		sspaces_text(ex.name), (unsigned long long)ex.size, sock ? sock : bind_addr,
		sock ? "" : " (TCP)");
	rc = 0;
	do {
		int cfd = accept(lfd, NULL, NULL);

		if (cfd < 0) {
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
		if (handshake(cfd, &ex)) {
			set_timeout(cfd, 0);
			transmission(cfd, &ex);
			served = 1;
		}
		close(cfd);
	} while (!once || !served);	/* --once: a served client (L30) */
	close(lfd);
	if (sock)
		unlink(sock);
out:
	sspaces_space_close(ex.r);
	sspaces_free(s);
	return rc;
}
