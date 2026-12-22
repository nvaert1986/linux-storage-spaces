// SPDX-License-Identifier: GPL-2.0-only
/*
 * dev_test.c - the writer's device layer (spec 005 T003, FR-003, FR-021,
 * FR-022, TR-002): exclusive read-write opens of image files, writes and
 * FUA writes read back, flushes, the end of the device, read-only devices
 * refusing writes, and the test hook seeing every write and flush in
 * order. Small invented image files in $TMPDIR only.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sspaces_int.h"
#include "test.h"

#define IMG_SIZE	65536

static char path[512];

struct rec {
	int op;
	u64 off;
	size_t len;
	unsigned int flags;
	int ret;
	u8 first;
};

static struct rec log_buf[16];
static unsigned int n_log;

static void hook(void *ctx, const struct ss_dev_io *io)
{
	struct rec *r = &log_buf[n_log < 16 ? n_log : 15];

	(void)ctx;
	r->op = io->op;
	r->off = io->off;
	r->len = io->len;
	r->flags = io->flags;
	r->ret = io->ret;
	r->first = io->len ? *(const u8 *)io->buf : 0;
	n_log++;
}

static void make_image(void)
{
	static u8 zero[IMG_SIZE];
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);

	CHECK(fd >= 0);
	CHECK(write(fd, zero, sizeof(zero)) == (ssize_t)sizeof(zero));
	close(fd);
}

static void test_exclusive(void)
{
	struct ss_dev a, b, ro;
	struct sspaces_err err;

	make_image();
	CHECK(ss_dev_open_rw(&a, path, &err) == 0);
	CHECK(a.rw && a.size == IMG_SIZE);
	/* a second writer is refused while the first holds the image */
	CHECK(ss_dev_open_rw(&b, path, &err) == -EBUSY);
	CHECK(err.code == -EBUSY);
	/* read-only opens stay as they were */
	CHECK(ss_dev_open(&ro, path, &err) == 0);
	CHECK(!ro.rw);
	ss_dev_close(&ro);
	ss_dev_close(&a);
	CHECK(ss_dev_open_rw(&b, path, &err) == 0);
	ss_dev_close(&b);
	CHECK(ss_dev_open_rw(&b, "/nonexistent/sspaces-image", &err) ==
	      -ENOENT);
}

static void test_write(void)
{
	struct ss_dev d, ro;
	struct sspaces_err err;
	u8 buf[4096], back[4096];

	make_image();
	memset(buf, 0x5A, sizeof(buf));
	CHECK(ss_dev_open_rw(&d, path, &err) == 0);
	CHECK(ss_dev_write(&d, 8192, buf, sizeof(buf), 0, &err) == 0);
	buf[0] = 0xA5;
	CHECK(ss_dev_write(&d, IMG_SIZE - 4096, buf, 4096, SS_DEV_FUA,
			   &err) == 0);
	CHECK(ss_dev_flush(&d, &err) == 0);
	CHECK(ss_dev_read(&d, 8192, back, sizeof(back), &err) == 0);
	CHECK(back[0] == 0x5A && back[4095] == 0x5A);
	CHECK(ss_dev_read(&d, IMG_SIZE - 4096, back, 4096, &err) == 0);
	CHECK(back[0] == 0xA5 && back[1] == 0x5A);
	/* the end of the device; unknown flags */
	CHECK(ss_dev_write(&d, IMG_SIZE - 4095, buf, 4096, 0, &err) ==
	      -EINVAL);
	CHECK(ss_dev_write(&d, IMG_SIZE + 1, buf, 0, 0, &err) == -EINVAL);
	CHECK(ss_dev_write(&d, 0, buf, 1, 0x80, &err) == -EINVAL);
	CHECK(ss_dev_write(&d, IMG_SIZE, buf, 0, 0, &err) == 0);
	ss_dev_close(&d);
	/* a read-only device takes no write and no flush */
	CHECK(ss_dev_open(&ro, path, &err) == 0);
	CHECK(ss_dev_write(&ro, 0, buf, 1, 0, &err) == -EROFS);
	CHECK(ss_dev_flush(&ro, &err) == -EROFS);
	CHECK(ss_dev_read(&ro, 8192, back, 1, &err) == 0 && back[0] == 0x5A);
	ss_dev_close(&ro);
}

static void test_hook(void)
{
	static u8 mem[1024];
	struct ss_dev d, m;
	struct sspaces_err err;
	u8 b1 = 1, b2 = 2, b3 = 3;

	make_image();
	n_log = 0;
	ss_dev_set_hook(hook, NULL);
	CHECK(ss_dev_open_rw(&d, path, &err) == 0);
	ss_dev_mem_rw(&m, "mem", mem, sizeof(mem));
	CHECK(ss_dev_write(&d, 100, &b1, 1, 0, &err) == 0);
	CHECK(ss_dev_write(&m, 200, &b2, 1, SS_DEV_FUA, &err) == 0);
	CHECK(ss_dev_flush(&d, &err) == 0);
	CHECK(ss_dev_write(&d, 300, &b3, 1, SS_DEV_FUA, &err) == 0);
	CHECK(ss_dev_flush(&m, &err) == 0);
	CHECK(ss_dev_write(&m, 1024, &b3, 1, 0, &err) == -EINVAL);
	ss_dev_set_hook(NULL, NULL);
	CHECK(ss_dev_write(&d, 400, &b3, 1, 0, &err) == 0);
	CHECK(n_log == 5);
	CHECK(log_buf[0].op == SS_DEV_OP_WRITE && log_buf[0].off == 100 &&
	      log_buf[0].len == 1 && log_buf[0].first == 1 &&
	      !log_buf[0].flags && !log_buf[0].ret);
	CHECK(log_buf[1].op == SS_DEV_OP_WRITE && log_buf[1].off == 200 &&
	      log_buf[1].flags == SS_DEV_FUA && log_buf[1].first == 2);
	CHECK(log_buf[2].op == SS_DEV_OP_FLUSH);
	CHECK(log_buf[3].op == SS_DEV_OP_WRITE && log_buf[3].off == 300 &&
	      log_buf[3].flags == SS_DEV_FUA);
	CHECK(log_buf[4].op == SS_DEV_OP_FLUSH);
	CHECK(mem[200] == 2);
	ss_dev_close(&d);
	/* a read-only buffer device takes no write */
	ss_dev_mem(&m, "ro", mem, sizeof(mem));
	CHECK(ss_dev_write(&m, 0, &b1, 1, 0, &err) == -EROFS);
}

/* review m5: a direct read sees what a buffered write left */
static void test_direct(void)
{
	struct ss_dev d;
	struct sspaces_err err;
	u8 buf[8192], back[8192];
	unsigned int i;
	int fd;

	make_image();
	CHECK(ss_dev_open(&d, path, &err) == 0);
	/* cache the old bytes, then change them through another descriptor */
	CHECK(ss_dev_read(&d, 4096, back, sizeof(back), &err) == 0);
	for (i = 0; i < sizeof(buf); i++)
		buf[i] = (u8)(i * 3 + 1);
	fd = open(path, O_WRONLY);
	CHECK(fd >= 0 && pwrite(fd, buf, sizeof(buf), 4096) ==
	      (ssize_t)sizeof(buf));
	close(fd);
	memset(back, 0, sizeof(back));
	CHECK(ss_dev_read_direct(&d, 4096, back, sizeof(back), &err) == 0);
	CHECK(!memcmp(back, buf, sizeof(back)));
	/* unaligned, and up to the end */
	CHECK(ss_dev_read_direct(&d, 4096 + 100, back, 1000, &err) == 0);
	CHECK(!memcmp(back, buf + 100, 1000));
	CHECK(ss_dev_read_direct(&d, IMG_SIZE - 10, back, 10, &err) == 0);
	CHECK(ss_dev_read_direct(&d, IMG_SIZE - 10, back, 11, &err) ==
	      -EINVAL);
	ss_dev_close(&d);
}

int main(void)
{
	snprintf(path, sizeof(path), "%s/sspaces-dev-test-%d.img",
		 getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp", (int)getpid());
	RUN(test_exclusive);
	RUN(test_write);
	RUN(test_hook);
	RUN(test_direct);
	unlink(path);
	TEST_DONE("dev_test");
}
