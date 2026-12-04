// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_dev.c - read-only access to a member device, an image or a
 * buffer, with every read checked against the device's size.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/fs.h>
#include "sspaces_int.h"

/**
 * ss_fail() - fill in an error
 * @err: where to store it (may be NULL)
 * @code: negative errno
 * @fmt: printf format of the message
 *
 * Return: @code.
 */
int ss_fail(struct sspaces_err *err, int code, const char *fmt, ...)
{
	va_list ap;

	if (err) {
		err->code = code;
		va_start(ap, fmt);
		vsnprintf(err->msg, sizeof(err->msg), fmt, ap);
		va_end(ap);
	}
	return code;
}

/**
 * ss_dev_open() - open a device or an image read-only
 * @d: the device to fill in
 * @path: its path
 * @err: error
 *
 * Return: 0 or a negative errno.
 */
int ss_dev_open(struct ss_dev *d, const char *path, struct sspaces_err *err)
{
	struct stat st;
	u64 size = 0;
	int fd;

	memset(d, 0, sizeof(*d));
	d->path = path;
	d->fd = -1;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return ss_fail(err, -errno, "%s: cannot open: %s", path,
			       strerror(errno));
	if (fstat(fd, &st) < 0) {
		int e = errno;

		close(fd);
		return ss_fail(err, -e, "%s: %s", path, strerror(e));
	}
	if (S_ISBLK(st.st_mode)) {
		if (ioctl(fd, BLKGETSIZE64, &size) < 0) {
			int e = errno;

			close(fd);
			return ss_fail(err, -e, "%s: size: %s", path,
				       strerror(e));
		}
	} else if (S_ISREG(st.st_mode)) {
		size = (u64)st.st_size;
	} else {
		close(fd);
		return ss_fail(err, -EINVAL,
			       "%s: not a block device or a file", path);
	}
	/* our own copy: the caller's string need not outlive the set */
	d->own = strdup(path);
	if (!d->own) {
		close(fd);
		return ss_fail(err, -ENOMEM, "%s: out of memory", path);
	}
	d->path = d->own;
	d->fd = fd;
	d->size = size;
	return 0;
}

/**
 * ss_dev_mem() - use a buffer as a device (tests and fuzzing)
 * @d: the device to fill in
 * @name: name for messages
 * @buf: the data
 * @len: its length
 */
void ss_dev_mem(struct ss_dev *d, const char *name, const u8 *buf, size_t len)
{
	memset(d, 0, sizeof(*d));
	d->path = name;
	d->fd = -1;
	d->mem = buf;
	d->size = len;
}

/**
 * ss_dev_read() - read exactly @len bytes at @off
 * @d: the device
 * @off: byte offset
 * @buf: destination
 * @len: number of bytes
 * @err: error
 *
 * A read past the end of the device is an error, never a short read.
 *
 * Return: 0 or a negative errno.
 */
int ss_dev_read(const struct ss_dev *d, u64 off, void *buf, size_t len,
		struct sspaces_err *err)
{
	u8 *p = buf;

	if (off > d->size || len > d->size - off)
		return ss_fail(err, -EINVAL,
			       "%s: read of %zu bytes at %llu is past the end (%llu)",
			       d->path, len, (unsigned long long)off,
			       (unsigned long long)d->size);
	if (d->fd < 0) {
		memcpy(buf, d->mem + off, len);
		return 0;
	}
	while (len) {
		ssize_t r = pread(d->fd, p, len, (off_t)off);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return ss_fail(err, -EIO, "%s: read at %llu: %s",
				       d->path, (unsigned long long)off,
				       r < 0 ? strerror(errno) : "end of file");
		p += r;
		off += (u64)r;
		len -= (size_t)r;
	}
	return 0;
}

/**
 * ss_dev_close() - close a device opened with ss_dev_open()
 * @d: the device
 */
void ss_dev_close(struct ss_dev *d)
{
	if (d->fd >= 0)
		close(d->fd);
	d->fd = -1;
	if (d->own) {
		free(d->own);
		d->own = NULL;
		d->path = "";
	}
}
