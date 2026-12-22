// SPDX-License-Identifier: GPL-2.0-only
/*
 * init.c - the static init of the dm-sspaces test VMs (spec 003 T009).
 *
 * Mounts proc, sysfs and devtmpfs, loads /dm-sspaces.ko and runs the
 * cases of /cases.txt, one per line:
 *
 *   NAME SHA256|refuse|unplugK:SHA256|unplugK:eio DEVICE...
 *
 * unplugK: member K (0 = the first device) is set up under a dm "linear"
 * device; after the space is mapped and a first read done, that device's
 * table is swapped for the "error" target (every read fails, as when a
 * disk disappears): the whole space must then still read with the given
 * SHA-256 (rebuilt from copies or parity), or fail with an I/O error
 * ("eio"), never return other data (spec 003 scenario 3).
 *
 * For each case /sspaces-setup sets up the space on the given devices
 * (/dev/vda on, attached read-only by QEMU) as /dev/mapper/NAME; the
 * init finds its dm-N in sysfs, reads the whole device and compares its
 * SHA-256 with the expected one (the host's read through libsspaces),
 * checks that a write to the device fails, and removes it.
 * "refuse" means setup must refuse the pool. One line per case on the
 * console: "SSPACES-TEST: ok NAME" or "SSPACES-TEST: FAIL NAME: why",
 * then "SSPACES-TEST: done" and the VM powers off.
 *
 * spec 005 (T033, T053): a line "write NAME COPIES DEVICE..." names a mirror on
 * writable copies of a lab pool: it is set up with sspaces-setup
 * --read-write --copy-views, written (plain, flushed, FUA), its marks
 * checked through the dry view, read through every per-copy view beside a
 * concurrent writer (never torn), the view refusals tried, and removed in
 * both orders (views first; the read-write device first, after which a
 * view read fails); after each removal the table must be clean (the dry
 * view prints a table again). The host then checks the copies.
 *
 * The host flips one byte of copy 1 (space byte 65536 + 7) before a
 * "write" case: the read-write device must fail there, view 0 and view 1
 * must differ in exactly that byte, and a write through the device must
 * make them equal again.
 *
 * "simple NAME DEVICE...": --copy-views on a simple space is refused
 * (exit 2), and a view table naming its instance is refused.
 *
 * "replay NAME MEMBER_SECTORS ALL LOG" (T034): ALL holds the members back
 * to back, MEMBER_SECTORS each; a dm-log-writes device over ALL logs to
 * LOG, and the members are linear slices of it, so every write the target
 * issues to any member lands in one log in one order. The script: the
 * read-write setup, a plain write with a flush, a FUA write, a plain write
 * without a flush, the removal (the clean release); a log mark after each
 * step ("setup", "w1", "w2", "w3", "released"). The host replays the log
 * at every write boundary and checks each cut (tests/lab/replay-log.py).
 *
 * "swrite NAME DEVICE..." (a simple space): set up read-write, a write
 * with a flush and a FUA write, removed; the table-less space must take
 * the writes and the dry view print a table again.
 * "ro NAME DEVICE...": a read-only setup of writable members, a full read,
 * removed: the host checks that no member changed.
 * "rwrefuse NAME DEVICE...": the read-write setup must refuse (exit 3)
 * and the host checks that no member changed.
 * "dupid NAME DEVICE...": the dry view's version 2 table loaded twice:
 * the second instance with the same id must be refused.
 *
 * "fail NAME COPIES DEVICE...": FR-037 on the dm path. The last member is
 * set up under a writable dm "linear" device; after a first write its
 * table is swapped for "error": the next write must fail with EIO, the
 * device report "failed" and a suspect group, a view read of that group
 * fail, every later write fail, and after the removal the table must keep
 * its marks (the dry view refuses with 3).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <linux/dm-ioctl.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

/* --- SHA-256 (FIPS 180-4) --- */

static const uint32_t K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b,
	0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
	0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7,
	0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
	0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152,
	0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
	0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
	0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
	0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
	0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
	0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

struct sha {
	uint32_t h[8];
	uint64_t len;
	uint8_t blk[64];
	unsigned int n;
};

static inline uint32_t ROR(uint32_t x, unsigned int n)
{
	return (x >> n) | (x << (32 - n));
}

static void sha_block(struct sha *s, const uint8_t *p)
{
	uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 |
		       (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
	for (i = 16; i < 64; i++)
		w[i] = (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10) +
		       w[i - 7] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^
		       w[i - 15] >> 3) + w[i - 16];
	a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
	e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
	for (i = 0; i < 64; i++) {
		t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) +
		     ((e & f) ^ (~e & g)) + K[i] + w[i];
		t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) +
		     ((a & b) ^ (a & c) ^ (b & c));
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
	s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha_init(struct sha *s)
{
	static const uint32_t iv[8] = {
		0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
		0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
	};

	memcpy(s->h, iv, sizeof(iv));
	s->len = 0;
	s->n = 0;
}

static void sha_update(struct sha *s, const uint8_t *p, size_t len)
{
	s->len += len;
	while (len) {
		size_t k = 64 - s->n < len ? 64 - s->n : len;

		memcpy(s->blk + s->n, p, k);
		s->n += (unsigned int)k;
		p += k;
		len -= k;
		if (s->n == 64) {
			sha_block(s, s->blk);
			s->n = 0;
		}
	}
}

static void sha_final(struct sha *s, char hex[65])
{
	uint64_t bits = s->len * 8;
	uint8_t pad = 0x80, z = 0, l[8];
	int i;

	sha_update(s, &pad, 1);
	while (s->n != 56)
		sha_update(s, &z, 1);
	for (i = 0; i < 8; i++)
		l[i] = (uint8_t)(bits >> (56 - 8 * i));
	sha_update(s, l, 8);
	for (i = 0; i < 8; i++)
		sprintf(hex + 8 * i, "%08x", s->h[i]);
}

/* --- the cases --- */

#define SEP	" \t\r\n"	/* the fields of a case line */

static int run(char *const argv[])
{
	pid_t pid = fork();
	int st;

	if (pid == 0) {
		execv(argv[0], argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) < 0)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* remove the device-mapper device @name */
static int remove_dev(char *name)
{
	char *argv[4];

	argv[0] = "/sspaces-setup";
	argv[1] = "--remove";
	argv[2] = name;
	argv[3] = NULL;
	return run(argv);
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void say(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	int n;

	/*
	 * one write per line: kernel messages printed while the line was
	 * written in pieces split it, and the harness missed "done" (7.3.5
	 * under load, 1.0.1 gate)
	 */
	va_start(ap, fmt);
	n = snprintf(buf, sizeof(buf), "SSPACES-TEST: ");
	n += vsnprintf(buf + n, sizeof(buf) - (size_t)n - 1, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 2)
		n = (int)sizeof(buf) - 2;
	buf[n++] = '\n';
	fflush(stdout);
	if (write(1, buf, (size_t)n) < 0)
		return;
}

/* --- device-mapper ioctls, for the member that "disappears" --- */

static void dm_init(struct dm_ioctl *io, size_t size, const char *name)
{
	memset(io, 0, size);
	io->version[0] = DM_VERSION_MAJOR;
	io->data_size = (uint32_t)size;
	io->data_start = sizeof(*io);
	snprintf(io->name, sizeof(io->name), "%s", name);
}

static int dm_table_rw(const char *name, int create, unsigned long long len,
		       const char *type, const char *params, int rw);

/* create (@create) or reload @name with one target, and resume it */
static int dm_table(const char *name, int create, unsigned long long len,
		    const char *type, const char *params)
{
	return dm_table_rw(name, create, len, type, params, 0);
}

/* the same, writable when @rw (a refusal test of the views) */
static int dm_table_rw(const char *name, int create, unsigned long long len,
		       const char *type, const char *params, int rw)
{
	char buf[sizeof(struct dm_ioctl) + sizeof(struct dm_target_spec) + 256];
	struct dm_ioctl *io = (struct dm_ioctl *)buf;
	struct dm_target_spec *ts;
	struct dm_ioctl simple;
	int fd = open("/dev/mapper/control", O_RDWR), ret = -1;

	if (fd < 0)
		return -1;
	if (create) {
		dm_init(&simple, sizeof(simple), name);
		if (ioctl(fd, DM_DEV_CREATE, &simple))
			goto out;
	}
	dm_init(io, sizeof(buf), name);
	io->target_count = 1;
	io->flags = rw ? 0 : DM_READONLY_FLAG;
	ts = (struct dm_target_spec *)(buf + sizeof(*io));
	ts->sector_start = 0;
	ts->length = len;
	snprintf(ts->target_type, sizeof(ts->target_type), "%s", type);
	snprintf((char *)(ts + 1), 200, "%s", params);
	/* a refused table: the target's own errno, for the refusal tests */
	if (ioctl(fd, DM_TABLE_LOAD, io)) {
		ret = -errno;
		goto out;
	}
	dm_init(&simple, sizeof(simple), name);
	ret = ioctl(fd, DM_DEV_SUSPEND, &simple);	/* resume */
out:
	close(fd);
	return ret;
}

/* the status line of @name: @table 0 for INFO, 1 for TABLE; 0 when read */
static int dm_status(const char *name, int table, char *out, size_t len)
{
	char buf[sizeof(struct dm_ioctl) + 8192];
	struct dm_ioctl *io = (struct dm_ioctl *)buf;
	struct dm_target_spec *ts;
	int fd = open("/dev/mapper/control", O_RDWR), ret = -1;

	if (fd < 0)
		return -1;
	dm_init(io, sizeof(buf), name);
	io->flags = table ? DM_STATUS_TABLE_FLAG : 0;
	if (!ioctl(fd, DM_TABLE_STATUS, io) && io->target_count == 1) {
		ts = (struct dm_target_spec *)(buf + io->data_start);
		snprintf(out, len, "%s", (char *)(ts + 1));
		ret = 0;
	}
	close(fd);
	return ret;
}

static void dm_remove(const char *name)
{
	struct dm_ioctl io;
	int fd = open("/dev/mapper/control", O_RDWR);

	if (fd < 0)
		return;
	dm_init(&io, sizeof(io), name);
	ioctl(fd, DM_DEV_REMOVE, &io);
	close(fd);
}

/* the size in sectors of /dev/NAME */
static unsigned long long sectors(const char *dev)
{
	char p[300];
	unsigned long long n = 0;
	FILE *f;

	snprintf(p, sizeof(p), "/sys/block/%s/size", dev + 5);
	f = fopen(p, "r");
	if (f) {
		if (fscanf(f, "%llu", &n) != 1)
			n = 0;
		fclose(f);
	}
	return n;
}

/* /dev/dm-N of the device-mapper device NAME, from sysfs */
static int dm_path(const char *name, char *out, size_t len)
{
	DIR *d = opendir("/sys/block");
	struct dirent *e;
	int found = -1;

	while (d && (e = readdir(d))) {
		char p[300], n[160];
		FILE *f;

		if (strncmp(e->d_name, "dm-", 3))
			continue;
		snprintf(p, sizeof(p), "/sys/block/%s/dm/name", e->d_name);
		f = fopen(p, "r");
		if (!f)
			continue;
		if (fgets(n, sizeof(n), f)) {
			n[strcspn(n, "\n")] = 0;
			if (!strcmp(n, name)) {
				snprintf(out, len, "/dev/%s", e->d_name);
				found = 0;
			}
		}
		fclose(f);
	}
	if (d)
		closedir(d);
	return found;
}

/*
 * hash the whole device; 0, or the errno of a failed read. O_DIRECT: the
 * reads reach the target as they are, and the page cache does not fill
 * the VM's memory
 */
static int hash_dev(const char *dev, char hex[65])
{
	static uint8_t buf[1 << 20] __attribute__((aligned(4096)));
	struct sha s;
	ssize_t n;
	int fd = open(dev, O_RDONLY | O_DIRECT);

	if (fd < 0)
		return errno;
	sha_init(&s);
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		sha_update(&s, buf, (size_t)n);
	close(fd);
	if (n < 0)
		return errno;
	sha_final(&s, hex);
	return 0;
}

static void one_case(char *line)
{
	char *argv[40], *name, *want, *tok, *save = NULL, dev[300], hex[65];
	char gdev[300] = "", one[4096];
	unsigned long long glen = 0;
	int argc = 0, fd, rc, unplug, e;

	name = strtok_r(line, SEP, &save);
	want = strtok_r(NULL, SEP, &save);
	if (!name || !want)
		return;
	unplug = -1;
	if (!strncmp(want, "unplug", 6)) {
		unplug = atoi(want + 6);
		want = strchr(want, ':');
		if (!want)
			return;
		want++;
	}
	argv[argc++] = "/sspaces-setup";
	argv[argc++] = "--name";
	argv[argc++] = name;
	while (argc < 38 && (tok = strtok_r(NULL, SEP, &save))) {
		/* the member that will disappear: under a linear device */
		if (argc - 3 == unplug) {
			char params[200];

			snprintf(params, sizeof(params), "%s 0", tok);
			if (dm_table("gone", 1, sectors(tok), "linear", params) ||
			    dm_path("gone", gdev, sizeof(gdev))) {
				say("FAIL %s: cannot stack member %d", name,
				    unplug);
				return;
			}
			glen = sectors(tok);
			tok = gdev;
		}
		argv[argc++] = tok;
	}
	argv[argc] = NULL;
	rc = run(argv);
	if (!strcmp(want, "refuse")) {
		if (rc == 0) {
			say("FAIL %s: set up, but it must be refused", name);
			remove_dev(name);
		} else {
			say("ok %s (refused)", name);
		}
		return;
	}
	if (rc) {
		say("FAIL %s: sspaces-setup exited %d", name, rc);
		return;
	}
	if (dm_path(name, dev, sizeof(dev))) {
		say("FAIL %s: no dm device", name);
		goto remove;
	}
	/*
	 * no write path (SC-002): a read-only dm device may still be opened
	 * for writing (the block layer only warns), but a write that reaches
	 * the target must fail; O_DIRECT so the page cache does not hide it
	 */
	fd = open(dev, O_WRONLY | O_DIRECT);
	if (fd >= 0) {
		static uint8_t wbuf[4096] __attribute__((aligned(4096)));
		ssize_t w = pwrite(fd, wbuf, sizeof(wbuf), 0);

		close(fd);
		if (w >= 0) {
			say("FAIL %s: a write to %s succeeded", name, dev);
			goto remove;
		}
	}
	if (unplug >= 0) {
		/* a first read, then the member disappears */
		fd = open(dev, O_RDONLY);
		if (fd < 0 || read(fd, one, sizeof(one)) != sizeof(one)) {
			say("FAIL %s: first read", name);
			if (fd >= 0)
				close(fd);
			goto remove;
		}
		close(fd);
		if (dm_table("gone", 0, glen, "error", "")) {
			say("FAIL %s: cannot make member %d fail", name,
			    unplug);
			goto remove;
		}
	}
	e = hash_dev(dev, hex);
	if (!strcmp(want, "eio")) {
		if (e == EIO)
			say("ok %s (I/O error, as it must)", name);
		else
			say("FAIL %s: %s, want an I/O error", name,
			    e ? strerror(e) : "read in full");
		goto remove;
	}
	if (e)
		say("FAIL %s: read: %s", name, strerror(e));
	else if (strcmp(hex, want))
		say("FAIL %s: sha256 %s, want %s", name, hex, want);
	else
		say("ok %s", name);
remove:
	if (remove_dev(name))
		say("FAIL %s: remove", name);
	if (gdev[0])
		dm_remove("gone");
}

/* --- spec 005: the write path and the per-copy views (T033, T053) --- */

#define BLK	65536
static uint8_t wbuf[BLK] __attribute__((aligned(4096)));
static uint8_t rbuf[BLK] __attribute__((aligned(4096)));

/* @len bytes at @off of @dev through O_DIRECT (and O_DSYNC: FUA); 0 ok */
static int dev_io(const char *dev, int wr, int fua, off_t off, uint8_t *b,
		  size_t len)
{
	int fd = open(dev, (wr ? O_RDWR : O_RDONLY) | O_DIRECT |
		      (fua ? O_DSYNC : 0));
	ssize_t n;

	if (fd < 0)
		return errno;
	n = wr ? pwrite(fd, b, len, off) : pread(fd, b, len, off);
	if (n == (ssize_t)len && wr && !fua && fdatasync(fd))
		n = -1;
	n = n == (ssize_t)len ? 0 : (n < 0 ? errno : EIO);
	close(fd);
	return (int)n;
}

/* sspaces-setup with @args then the devices */
/* "--space NAME" of the case line: one user space of several */
static char *g_space;

static int run_setup(char **devs, int ndev, const char *a1, const char *a2,
		     const char *a3, const char *a4, const char *a5)
{
	char *argv[24];
	int n = 0, i;

	argv[n++] = "/sspaces-setup";
	if (a1)
		argv[n++] = (char *)a1;
	if (a2)
		argv[n++] = (char *)a2;
	if (a3)
		argv[n++] = (char *)a3;
	if (a4)
		argv[n++] = (char *)a4;
	if (a5)
		argv[n++] = (char *)a5;
	if (g_space) {
		argv[n++] = "--space";
		argv[n++] = g_space;
	}
	for (i = 0; i < ndev && n < 23; i++)
		argv[n++] = devs[i];
	argv[n] = NULL;
	return run(argv);
}

/* the views of @name read the same block @off: equal to @want (if given) */
static int views_equal(const char *name, int copies, off_t off,
		       const uint8_t *want)
{
	char v[160], dev[64];
	int c;

	for (c = 0; c < copies; c++) {
		snprintf(v, sizeof(v), "%s-c%d", name, c);
		if (dm_path(v, dev, sizeof(dev)) ||
		    dev_io(dev, 0, 0, off, rbuf, BLK) ||
		    (want && memcmp(rbuf, want, BLK)))
			return -1;
	}
	return 0;
}

/*
 * a writer process on the space and a reader on every view, the same
 * block: every view read must be one whole version (FR-082)
 */
/*
 * the writer counts its writes in shared memory; a view read overlaps the
 * writes when the count was between 0 and 200 at its start or changed
 * while it ran (the proof that reads and writes interleaved)
 */
static int overlapped;
static int versions_seen;

static int concurrent(const char *rw, const char *name, int copies)
{
	char v[160], dev[64];
	int k, c, torn = 0, st, n = 0, seen[256] = { 0 };
	int *done = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	pid_t pid;

	if (done == MAP_FAILED)
		return -3;
	__atomic_store_n(done, 0, __ATOMIC_SEQ_CST);
	pid = fork();
	if (pid == 0) {
		for (k = 0; k < 200; k++) {
			memset(wbuf, k & 0xFF, BLK);
			if (dev_io(rw, 1, k & 1, 2 << 20, wbuf, BLK))
				_exit(1);
			__atomic_store_n(done, k + 1, __ATOMIC_SEQ_CST);
		}
		_exit(0);
	}
	overlapped = 0;
	versions_seen = 0;
	/* read until the writer is done, at least 200 rounds */
	while (n < 200 || __atomic_load_n(done, __ATOMIC_SEQ_CST) < 200) {
		for (c = 0; c < copies; c++) {
			int before = __atomic_load_n(done, __ATOMIC_SEQ_CST);

			snprintf(v, sizeof(v), "%s-c%d", name, c);
			if (dm_path(v, dev, sizeof(dev)) ||
			    dev_io(dev, 0, 0, 2 << 20, rbuf, BLK))
				return -1;
			if ((before > 0 && before < 200) ||
			    __atomic_load_n(done, __ATOMIC_SEQ_CST) != before)
				overlapped++;
			for (st = 1; st < BLK; st++)
				if (rbuf[st] != rbuf[0]) {
					torn++;
					break;
				}
			if (!seen[rbuf[0]]++)
				versions_seen++;
		}
		if (++n > 100000)
			break;
	}
	if (waitpid(pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st))
		return -2;
	munmap((void *)done, 4096);
	return torn;
}

/* the id of read-write device @name, from its table status */
static int status_id(const char *name, char id[33])
{
	char t[8192], *p, *save = NULL;
	int i;

	if (dm_status(name, 1, t, sizeof(t)))
		return -1;
	for (i = 0, p = strtok_r(t, " ", &save); p && i < 10;
	     i++, p = strtok_r(NULL, " ", &save))
		;
	if (!p || strlen(p) != 32)
		return -1;
	snprintf(id, 33, "%s", p);
	return 0;
}

static void write_case(char *line)
{
	char *name, *devs[8], rw[64], st[512], id[33], params[128], v[160];
	unsigned long long len;
	int ndev = 0, rc, torn, c, copies = 2;
	char *p;

	strtok(line, SEP);			/* "write" */
	name = strtok(NULL, SEP);
	p = strtok(NULL, SEP);
	copies = p ? atoi(p) : 0;
	if (copies < 2 || copies > 3)
		return;
	while ((p = strtok(NULL, SEP)) && ndev < 8)
		devs[ndev++] = p;
	if (!name || !ndev)
		return;
	/* the dry view before: a clean table prints */
	if (run_setup(devs, ndev, "--table", "--read-write", NULL, NULL, NULL)) {
		say("FAIL %s: the table is not clean before the test", name);
		return;
	}
	rc = run_setup(devs, ndev, "--read-write", "--copy-views", "--name", name,
		       NULL);
	if (rc || dm_path(name, rw, sizeof(rw))) {
		say("FAIL %s: sspaces-setup --read-write --copy-views exited %d",
		    name, rc);
		return;
	}
	snprintf(v, sizeof(v), "%s-c1", name);
	if (dm_path(v, st, sizeof(st))) {
		say("FAIL %s: no view %s", name, v);
		goto out;
	}
	if (!dm_status(name, 0, st, sizeof(st)))
		say("info %s: status %s", name, st);
	/* the host's flipped byte: the device EIO, each view its own copy */
	if (dev_io(rw, 0, 0, 65536, rbuf, BLK) != EIO) {
		say("FAIL %s: the device read the flipped range", name);
		goto out;
	}
	{
		static uint8_t c0[BLK] __attribute__((aligned(4096)));
		int diff = 0, k;

		snprintf(v, sizeof(v), "%s-c0", name);
		if (dm_path(v, st, sizeof(st)) ||
		    dev_io(st, 0, 0, 65536, c0, BLK)) {
			say("FAIL %s: view 0 of the flipped range", name);
			goto out;
		}
		snprintf(v, sizeof(v), "%s-c1", name);
		if (dm_path(v, st, sizeof(st)) ||
		    dev_io(st, 0, 0, 65536, rbuf, BLK)) {
			say("FAIL %s: view 1 of the flipped range", name);
			goto out;
		}
		for (k = 0; k < BLK; k++)
			diff += c0[k] != rbuf[k];
		if (diff != 1 || (c0[7] ^ rbuf[7]) != 0xFF) {
			say("FAIL %s: the views differ in %d bytes, want the flipped one",
			    name, diff);
			goto out;
		}
		memset(wbuf, 0x5A, BLK);
		if (dev_io(rw, 1, 0, 65536, wbuf, BLK) ||
		    views_equal(name, copies, 65536, wbuf)) {
			say("FAIL %s: a write did not make the copies equal", name);
			goto out;
		}
	}
	/* T033: a plain write and a flush, then a FUA write */
	memset(wbuf, 0xA1, BLK);
	if (dev_io(rw, 1, 0, 1 << 20, wbuf, BLK) ||
	    views_equal(name, copies, 1 << 20, wbuf)) {
		say("FAIL %s: write, flush and the views", name);
		goto out;
	}
	/* marked while live: the dry view refuses (exit 3) */
	rc = run_setup(devs, ndev, "--table", "--read-write", NULL, NULL, NULL);
	if (rc != 3) {
		say("FAIL %s: the dry view exited %d with marks, want 3", name,
		    rc);
		goto out;
	}
	memset(wbuf, 0xB2, BLK);
	if (dev_io(rw, 1, 1, 1 << 20, wbuf, BLK) ||
	    views_equal(name, copies, 1 << 20, wbuf)) {
		say("FAIL %s: FUA write and the views", name);
		goto out;
	}
	/* T053: views beside a concurrent writer */
	torn = concurrent(rw, name, copies);
	if (torn) {
		say("FAIL %s: concurrent writer and views: %d", name, torn);
		goto out;
	}
	if (overlapped < 10 || versions_seen < 2) {
		say("FAIL %s: no overlap (%d reads in the writes, %d versions)",
		    name, overlapped, versions_seen);
		goto out;
	}
	/*
	 * views are read-only devices: a write must be refused exactly as on
	 * a plain read-only device-mapper device (the control, a read-only
	 * linear table over the space); the target's own refusal is the
	 * writable table load below
	 */
	{
		char cdev[64];
		int ctl;

		snprintf(params, sizeof(params), "%s 0", rw);
		ctl = dm_table_rw("roctl", 1, 8, "linear", params, 0);
		ctl = ctl ? -1000 + ctl : dm_path("roctl", cdev, sizeof(cdev)) ?
		      -2000 : dev_io(cdev, 1, 0, 0, wbuf, BLK);
		dm_remove("roctl");
		snprintf(v, sizeof(v), "%s-c0", name);
		rc = dm_path(v, st, sizeof(st)) ? -1 :
		     dev_io(st, 1, 0, 0, wbuf, BLK);
		if (ctl <= 0 || rc != ctl) {
			say("FAIL %s: a write to a view gave %d, a read-only linear device %d",
			    name, rc, ctl);
			goto out;
		}
	}
	/* refusals: writable view, unknown id, copy out of range */
	len = sectors(rw);
	if (status_id(name, id)) {
		say("FAIL %s: no instance id in the status", name);
		goto out;
	}
	/* each refused by the target with its own errno; removed either way */
	snprintf(params, sizeof(params), "1 %s 0", id);
	rc = dm_table_rw("vw", 1, len, "sspaces-copy", params, 1);
	dm_remove("vw");
	if (rc != -EINVAL) {
		say("FAIL %s: a writable view table gave %d, want -EINVAL", name,
		    rc);
		goto out;
	}
	rc = dm_table("vu", 1, len, "sspaces-copy",
		      "1 00000000000000000000000000000000 0");
	dm_remove("vu");
	if (rc != -ENODEV) {
		say("FAIL %s: a view of an unknown id gave %d, want -ENODEV",
		    name, rc);
		goto out;
	}
	snprintf(params, sizeof(params), "1 %s %d", id, copies);
	rc = dm_table("vc", 1, len, "sspaces-copy", params);
	dm_remove("vc");
	if (rc != -EINVAL) {
		say("FAIL %s: a view of a copy out of range gave %d, want -EINVAL",
		    name, rc);
		goto out;
	}
	/* removal order 1: the views, then the read-write device */
	for (c = 0; c < copies; c++) {
		snprintf(v, sizeof(v), "%s-c%d", name, c);
		remove_dev(v);
	}
	remove_dev(name);
	if (run_setup(devs, ndev, "--table", "--read-write", NULL, NULL, NULL)) {
		say("FAIL %s: the table is not clean after the removal", name);
		return;
	}
	/* removal order 2: the read-write device first, a view then EIO */
	rc = run_setup(devs, ndev, "--read-write", "--copy-views", "--name", name,
		       NULL);
	if (rc || dm_path(name, rw, sizeof(rw))) {
		say("FAIL %s: the second setup exited %d", name, rc);
		return;
	}
	snprintf(v, sizeof(v), "%s-c0", name);
	if (dm_path(v, st, sizeof(st))) {
		say("FAIL %s: no view after the second setup", name);
		goto out;
	}
	/* the device alone, by ioctl: sspaces-setup --remove takes the views */
	dm_remove(name);
	rc = dev_io(st, 0, 0, 1 << 20, rbuf, BLK);
	if (!dm_status(v, 0, params, sizeof(params)))
		say("info %s: gone view status %s", name, params);
	if (rc != EIO) {
		say("FAIL %s: a view of a removed instance read (%d)", name, rc);
		goto out;
	}
	for (c = 0; c < copies; c++) {
		snprintf(v, sizeof(v), "%s-c%d", name, c);
		remove_dev(v);
	}
	if (run_setup(devs, ndev, "--table", "--read-write", NULL, NULL, NULL)) {
		say("FAIL %s: the table is not clean after the second removal",
		    name);
		return;
	}
	/* a view name in use: --copy-views refuses before any setup (P5) */
	snprintf(v, sizeof(v), "%s-c1", name);
	if (dm_table(v, 1, 8, "error", "")) {
		say("FAIL %s: no stand-in device %s", name, v);
		return;
	}
	rc = run_setup(devs, ndev, "--read-write", "--copy-views", "--name", name,
		       NULL);
	c = dm_path(name, rw, sizeof(rw));
	dm_remove(v);
	if (!rc || !c) {
		say("FAIL %s: a setup over a used view name exited %d", name, rc);
		goto out;
	}
	/* removal order 3: sspaces-setup --remove NAME takes its views */
	rc = run_setup(devs, ndev, "--read-write", "--copy-views", "--name", name,
		       NULL);
	if (rc || dm_path(name, rw, sizeof(rw))) {
		say("FAIL %s: the third setup exited %d", name, rc);
		goto out;
	}
	rc = remove_dev(name);
	for (c = 0; c < copies; c++) {
		snprintf(v, sizeof(v), "%s-c%d", name, c);
		if (!dm_path(v, st, sizeof(st))) {
			say("FAIL %s: --remove left the view %s (exit %d)", name,
			    v, rc);
			goto out;
		}
	}
	if (rc || run_setup(devs, ndev, "--table", "--read-write", NULL, NULL,
			    NULL)) {
		say("FAIL %s: not clean after --remove with views (exit %d)",
		    name, rc);
		return;
	}
	say("ok %s write (marks, flush, FUA, views, %d reads in the writes, %d versions, %s)",
	    name, overlapped, versions_seen, "refusals, three removal orders");
	return;
out:
	for (c = 0; c < copies; c++) {
		snprintf(v, sizeof(v), "%s-c%d", name, c);
		dm_remove(v);
	}
	dm_remove(name);
}

static void simple_case(char *line)
{
	char *name, *devs[8], rw[64], id[33], params[128];
	int ndev = 0, rc;
	char *p;

	strtok(line, SEP);			/* "simple" */
	name = strtok(NULL, SEP);
	while ((p = strtok(NULL, SEP)) && ndev < 8)
		devs[ndev++] = p;
	if (!name || !ndev)
		return;
	rc = run_setup(devs, ndev, "--read-write", "--copy-views", "--name", name,
		       NULL);
	if (rc != 2) {
		say("FAIL %s simple: --copy-views on a simple space exited %d",
		    name, rc);
		dm_remove(name);
		return;
	}
	rc = run_setup(devs, ndev, "--read-write", "--name", name, NULL, NULL);
	if (rc || dm_path(name, rw, sizeof(rw)) || status_id(name, id)) {
		say("FAIL %s simple: the read-write setup exited %d", name, rc);
		dm_remove(name);
		return;
	}
	snprintf(params, sizeof(params), "1 %s 0", id);
	rc = dm_table("vs", 1, sectors(rw), "sspaces-copy", params);
	dm_remove("vs");
	remove_dev(name);
	if (rc != -EINVAL) {
		say("FAIL %s simple: a view of a simple instance gave %d, want -EINVAL",
		    name, rc);
		return;
	}
	say("ok %s simple (--copy-views refused, a view of it refused)", name);
}

/* send @msg to the target of @name (DM_TARGET_MSG); 0 when taken */
static int dm_message(const char *name, const char *msg)
{
	char buf[sizeof(struct dm_ioctl) + sizeof(struct dm_target_msg) + 256];
	struct dm_ioctl *io = (struct dm_ioctl *)buf;
	struct dm_target_msg *m;
	int fd = open("/dev/mapper/control", O_RDWR), ret;

	if (fd < 0)
		return -1;
	dm_init(io, sizeof(buf), name);
	m = (struct dm_target_msg *)(buf + sizeof(*io));
	m->sector = 0;
	snprintf(m->message, 200, "%s", msg);
	ret = ioctl(fd, DM_TARGET_MSG, io);
	close(fd);
	return ret;
}

static void replay_case(char *line)
{
	char *name, *all, *logdev, lw[64], m[2][64], params[200], rw[64];
	char *devs[2];
	unsigned long long msec;
	int rc, i, fd;
	char *p;

	strtok(line, SEP);			/* "replay" */
	name = strtok(NULL, SEP);
	p = strtok(NULL, SEP);
	msec = p ? strtoull(p, NULL, 10) : 0;
	all = strtok(NULL, SEP);
	logdev = strtok(NULL, SEP);
	if (!name || !msec || !all || !logdev)
		return;
	snprintf(params, sizeof(params), "%s %s", all, logdev);
	if (dm_table_rw("lw", 1, 2 * msec, "log-writes", params, 1) ||
	    dm_path("lw", lw, sizeof(lw))) {
		say("FAIL %s replay: no log-writes device", name);
		return;
	}
	for (i = 0; i < 2; i++) {
		char sl[8];

		snprintf(sl, sizeof(sl), "m%d", i);
		snprintf(params, sizeof(params), "%s %llu", lw, i * msec);
		if (dm_table_rw(sl, 1, msec, "linear", params, 1) ||
		    dm_path(sl, m[i], sizeof(m[i]))) {
			say("FAIL %s replay: no member slice %d", name, i);
			goto out;
		}
		devs[i] = m[i];
	}
	rc = run_setup(devs, 2, "--read-write", "--name", name, NULL, NULL);
	if (rc || dm_path(name, rw, sizeof(rw))) {
		say("FAIL %s replay: the read-write setup exited %d", name, rc);
		goto out;
	}
	dm_message("lw", "mark setup");
	memset(wbuf, 0xA1, BLK);
	if (dev_io(rw, 1, 0, 1 << 20, wbuf, BLK))	/* write, flush */
		goto bad;
	dm_message("lw", "mark w1");
	memset(wbuf, 0xB2, BLK);
	if (dev_io(rw, 1, 1, 4 << 20, wbuf, BLK))	/* FUA */
		goto bad;
	dm_message("lw", "mark w2");
	memset(wbuf, 0xC3, BLK);			/* no flush, no FUA */
	fd = open(rw, O_RDWR | O_DIRECT);
	if (fd < 0 || pwrite(fd, wbuf, BLK, 1 << 20) != BLK)
		goto bad;
	close(fd);
	dm_message("lw", "mark w3");
	remove_dev(name);				/* the clean release */
	dm_message("lw", "mark released");
	say("ok %s replay (setup, w1 flushed, w2 FUA, w3 plain, released; marks logged)",
	    name);
	goto out;
bad:
	say("FAIL %s replay: a write of the script failed", name);
	dm_remove(name);
out:
	dm_remove("m0");
	dm_remove("m1");
	dm_remove("lw");			/* its end mark and super */
}

static void swrite_case(char *line)
{
	char *name, *devs[8], rw[64], *p;
	int ndev = 0, rc;

	strtok(line, SEP);
	name = strtok(NULL, SEP);
	while ((p = strtok(NULL, SEP)) && ndev < 8)
		devs[ndev++] = p;
	if (!name || !ndev)
		return;
	rc = run_setup(devs, ndev, "--read-write", "--name", name, NULL, NULL);
	if (rc || dm_path(name, rw, sizeof(rw))) {
		say("FAIL %s swrite: the read-write setup exited %d", name, rc);
		return;
	}
	memset(wbuf, 0xA1, BLK);
	rc = dev_io(rw, 1, 0, 1 << 20, wbuf, BLK);
	memset(wbuf, 0xB2, BLK);
	rc = rc ? rc : dev_io(rw, 1, 1, 1 << 20, wbuf, BLK);
	rc = rc ? rc : dev_io(rw, 0, 0, 1 << 20, rbuf, BLK);
	remove_dev(name);
	if (rc || memcmp(rbuf, wbuf, BLK)) {
		say("FAIL %s swrite: the writes or their read back (%d)", name, rc);
		return;
	}
	if (run_setup(devs, ndev, "--table", "--read-write", NULL, NULL, NULL)) {
		say("FAIL %s swrite: no table after the removal", name);
		return;
	}
	say("ok %s swrite (write, flush, FUA, read back, released)", name);
}

static void ro_case(char *line)
{
	char *name, *devs[8], dev[64], hex[65], *p;
	int ndev = 0, rc;

	strtok(line, SEP);
	name = strtok(NULL, SEP);
	while ((p = strtok(NULL, SEP)) && ndev < 8)
		devs[ndev++] = p;
	if (!name || !ndev)
		return;
	rc = run_setup(devs, ndev, "--name", name, NULL, NULL, NULL);
	if (rc || dm_path(name, dev, sizeof(dev))) {
		say("FAIL %s ro: the read-only setup exited %d", name, rc);
		return;
	}
	rc = hash_dev(dev, hex);
	remove_dev(name);
	if (rc)
		say("FAIL %s ro: the read failed (%d)", name, rc);
	else
		say("ok %s ro (read in full, removed)", name);
}

static void rwrefuse_case(char *line)
{
	char *name, *devs[8], *p;
	int ndev = 0, rc;

	strtok(line, SEP);
	name = strtok(NULL, SEP);
	while ((p = strtok(NULL, SEP)) && ndev < 8)
		devs[ndev++] = p;
	if (!name || !ndev)
		return;
	rc = run_setup(devs, ndev, "--read-write", "--name", name, NULL, NULL);
	dm_remove(name);
	if (rc != 3)
		say("FAIL %s rwrefuse: the read-write setup exited %d, want 3",
		    name, rc);
	else
		say("ok %s rwrefuse (exit 3)", name);
}

/* @argv's standard output into @path */
static int run_out(char *const argv[], const char *path)
{
	pid_t pid = fork();
	int st, fd;

	if (pid == 0) {
		fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd < 0 || dup2(fd, 1) < 0)
			_exit(126);
		execv(argv[0], argv);
		_exit(127);
	}
	if (pid < 0 || waitpid(pid, &st, 0) < 0)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* load @line, a whole table line "<start> <len> <type> <params>", as @name */
static int load_line(const char *name, char *line)
{
	static char buf[sizeof(struct dm_ioctl) + sizeof(struct dm_target_spec) +
			262144];
	struct dm_ioctl *io = (struct dm_ioctl *)buf;
	struct dm_target_spec *ts;
	struct dm_ioctl simple;
	unsigned long long start, len;
	char type[16];
	int fd = open("/dev/mapper/control", O_RDWR), pos = 0, ret = -1;

	if (fd < 0 || sscanf(line, "%llu %llu %15s %n", &start, &len, type,
			     &pos) != 3)
		goto out;
	line[strcspn(line, "\n")] = 0;
	dm_init(&simple, sizeof(simple), name);
	if (ioctl(fd, DM_DEV_CREATE, &simple))
		goto out;
	dm_init(io, sizeof(buf), name);
	io->target_count = 1;
	ts = (struct dm_target_spec *)(buf + sizeof(*io));
	ts->sector_start = start;
	ts->length = len;
	snprintf(ts->target_type, sizeof(ts->target_type), "%s", type);
	snprintf((char *)(ts + 1), 262144, "%s", line + pos);
	if (ioctl(fd, DM_TABLE_LOAD, io)) {
		ret = -errno;
		goto out;
	}
	dm_init(&simple, sizeof(simple), name);
	ret = ioctl(fd, DM_DEV_SUSPEND, &simple);
out:
	if (fd >= 0)
		close(fd);
	return ret;
}

static void dupid_case(char *line)
{
	static char t[262144];
	char *name, *devs[8], *argv[16], *p;
	int ndev = 0, n = 0, i, first, second;
	FILE *f;

	strtok(line, SEP);
	name = strtok(NULL, SEP);
	while ((p = strtok(NULL, SEP)) && ndev < 8)
		devs[ndev++] = p;
	if (!name || !ndev)
		return;
	argv[n++] = "/sspaces-setup";
	argv[n++] = "--table";
	argv[n++] = "--read-write";
	if (g_space) {
		argv[n++] = "--space";
		argv[n++] = g_space;
	}
	for (i = 0; i < ndev && n < 15; i++)
		argv[n++] = devs[i];
	argv[n] = NULL;
	f = run_out(argv, "/table.txt") ? NULL : fopen("/table.txt", "r");
	if (!f || !fgets(t, sizeof(t), f)) {
		if (f)
			fclose(f);
		say("FAIL %s dupid: no dry-view table", name);
		return;
	}
	fclose(f);
	{
		static char t2[262144];

		memcpy(t2, t, sizeof(t2));
		first = load_line("d1", t);
		second = load_line("d2", t2);
	}
	dm_remove("d2");
	dm_remove("d1");
	if (first)
		say("FAIL %s dupid: the first instance was not loaded", name);
	else if (second != -EEXIST)
		say("FAIL %s dupid: a second instance with the same id gave %d, want -EEXIST",
		    name, second);
	else
		say("ok %s dupid (the same id refused)", name);
}

static void fail_case(char *line)
{
	char *name, *devs[8], *use[8], rw[64], wrap[64], st[512], v[160];
	unsigned long long len;
	int ndev = 0, rc, c, copies;
	char *p;

	strtok(line, SEP);			/* "fail" */
	name = strtok(NULL, SEP);
	p = strtok(NULL, SEP);
	copies = p ? atoi(p) : 0;
	while ((p = strtok(NULL, SEP)) && ndev < 8)
		devs[ndev++] = p;
	if (!name || ndev < 2 || copies < 2 || copies > 3)
		return;
	/* the last member under a writable linear device */
	len = sectors(devs[ndev - 1]);
	snprintf(st, sizeof(st), "%s 0", devs[ndev - 1]);
	if (dm_table_rw("wrap", 1, len, "linear", st, 1) ||
	    dm_path("wrap", wrap, sizeof(wrap))) {
		say("FAIL %s: no linear device for the member", name);
		return;
	}
	for (c = 0; c < ndev; c++)
		use[c] = devs[c];
	use[ndev - 1] = wrap;
	rc = run_setup(use, ndev, "--read-write", "--copy-views", "--name", name,
		       NULL);
	if (rc || dm_path(name, rw, sizeof(rw))) {
		say("FAIL %s: setup on the linear member exited %d", name, rc);
		goto out;	/* a half-made setup holds the wrap device */
	}
	memset(wbuf, 0xC3, BLK);
	if (dev_io(rw, 1, 0, 1 << 20, wbuf, BLK)) {
		say("FAIL %s: the first write failed", name);
		goto out;
	}
	/* the member disappears: every request to it fails */
	if (dm_table_rw("wrap", 0, len, "error", "", 1)) {
		say("FAIL %s: the member could not be failed", name);
		goto out;
	}
	memset(wbuf, 0xD4, BLK);
	rc = dev_io(rw, 1, 0, 1 << 20, wbuf, BLK);
	if (rc != EIO) {
		say("FAIL %s: a write to a failed member gave %d, want EIO", name,
		    rc);
		goto out;
	}
	if (dm_status(name, 0, st, sizeof(st)) || !strstr(st, " failed ") ||
	    !strstr(st, "suspect 1")) {
		say("FAIL %s: status after the failure: %s", name, st);
		goto out;
	}
	say("info %s: status after the failure %s", name, st);
	snprintf(v, sizeof(v), "%s-c0", name);
	if (dm_path(v, st, sizeof(st)) ||
	    dev_io(st, 0, 0, 1 << 20, rbuf, BLK) != EIO) {
		say("FAIL %s: a view read of the suspect group did not fail", name);
		goto out;
	}
	if (dev_io(rw, 1, 0, 8 << 20, wbuf, BLK) != EIO) {
		say("FAIL %s: a later write did not fail", name);
		goto out;
	}
	for (c = 0; c < copies; c++) {
		snprintf(v, sizeof(v), "%s-c%d", name, c);
		remove_dev(v);
	}
	remove_dev(name);
	dm_remove("wrap");
	/* FR-037: the marks stay; the dry view on the members refuses */
	rc = run_setup(devs, ndev, "--table", "--read-write", NULL, NULL, NULL);
	if (rc != 3) {
		say("FAIL %s: the dry view after the failure exited %d, want 3",
		    name, rc);
		return;
	}
	say("ok %s fail (EIO, failed, suspect group, view EIO, later writes EIO, marks kept)",
	    name);
	return;
out:
	for (c = 0; c < copies; c++) {
		snprintf(v, sizeof(v), "%s-c%d", name, c);
		dm_remove(v);
	}
	/* top down: the views, the space, then the member under them */
	dm_remove(name);
	dm_remove("wrap");
}

/*
 * Review S1: a table the parser refuses (version 2) must fail, and the
 * kernel log must carry the parser's own message, intact: device-mapper
 * prints ti->error after the constructor has freed its context (on the
 * KASAN kernel the old code is a use-after-free report)
 */
static void bad_table_message(void)
{
	char buf[8192];
	ssize_t n;
	int fd, found = 0;

	/* version 3 does not exist (version 2 is the read-write table) */
	if (!dm_table("bad", 1, 8, "sspaces", "3 1")) {
		say("FAIL s1-message: a version 3 table was loaded");
		return;
	}
	fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	while (fd >= 0 && (n = read(fd, buf, sizeof(buf) - 1)) > 0) {
		buf[n] = 0;
		if (strstr(buf, "sspaces: table version"))
			found = 1;
	}
	if (fd >= 0)
		close(fd);
	if (found)
		say("ok s1-message");
	else
		say("FAIL s1-message: the parser's message is not in the log");
}

/*
 * Review L13: sspaces-setup --remove removes only sspaces devices: a
 * "linear" device of another name stays (removed here afterwards)
 */
static void remove_not_ours(void)
{
	char dev[64];

	if (dm_table("notours", 1, 8, "linear", "/dev/vda 0")) {
		say("FAIL l13-remove: no linear device to test with");
		return;
	}
	if (!remove_dev("notours"))
		say("FAIL l13-remove: a linear device was removed");
	else if (dm_path("notours", dev, sizeof(dev)))
		say("FAIL l13-remove: the linear device is gone");
	else
		say("ok l13-remove");
	dm_remove("notours");
}

int main(void)
{
	char line[4096];
	FILE *f;
	int fd;

	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	fd = open("/dm-sspaces.ko", O_RDONLY | O_CLOEXEC);
	if (fd < 0 || syscall(SYS_finit_module, fd, "", 0)) {
		say("FAIL load: dm-sspaces.ko: %s", strerror(errno));
		goto end;
	}
	close(fd);
	say("ok load");
	bad_table_message();
	remove_not_ours();
	f = fopen("/cases.txt", "r");
	while (f && fgets(line, sizeof(line), f)) {
		static char space[128];
		char *o = strstr(line, " --space ");

		/* "KIND --space NAME REST": NAME for every setup call */
		g_space = NULL;
		if (o && sscanf(o, " --space %127s", space) == 1) {
			g_space = space;
			memmove(o, o + 9 + strlen(space),
				strlen(o + 9 + strlen(space)) + 1);
		}
		if (!strncmp(line, "write ", 6))
			write_case(line);
		else if (!strncmp(line, "fail ", 5))
			fail_case(line);
		else if (!strncmp(line, "simple ", 7))
			simple_case(line);
		else if (!strncmp(line, "replay ", 7))
			replay_case(line);
		else if (!strncmp(line, "swrite ", 7))
			swrite_case(line);
		else if (!strncmp(line, "ro ", 3))
			ro_case(line);
		else if (!strncmp(line, "rwrefuse ", 9))
			rwrefuse_case(line);
		else if (!strncmp(line, "dupid ", 6))
			dupid_case(line);
		else if (line[0] != '#')
			one_case(line);
	}
	if (f)
		fclose(f);
end:
	/*
	 * only warnings and worse on the console from here (BUG, KASAN,
	 * WARNING, Oops still): the power-off messages no longer split the
	 * "done" line. Not earlier: the module's KUnit summary is an
	 * informational line the harness needs, and on 7.3.5 it can still be
	 * on its way after the load returns
	 */
	klogctl(8, NULL, 5);
	say("done");
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}
