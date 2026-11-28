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

/* create (@create) or reload @name with one target, and resume it */
static int dm_table(const char *name, int create, unsigned long long len,
		    const char *type, const char *params)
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
	io->flags = DM_READONLY_FLAG;
	ts = (struct dm_target_spec *)(buf + sizeof(*io));
	ts->sector_start = 0;
	ts->length = len;
	snprintf(ts->target_type, sizeof(ts->target_type), "%s", type);
	snprintf((char *)(ts + 1), 200, "%s", params);
	if (ioctl(fd, DM_TABLE_LOAD, io))
		goto out;
	dm_init(&simple, sizeof(simple), name);
	ret = ioctl(fd, DM_DEV_SUSPEND, &simple);	/* resume */
out:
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

	if (!dm_table("bad", 1, 8, "sspaces", "2 1")) {
		say("FAIL s1-message: a version 2 table was loaded");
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
	while (f && fgets(line, sizeof(line), f))
		if (line[0] != '#')
			one_case(line);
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
