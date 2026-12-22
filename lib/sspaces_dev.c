// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_dev.c - access to a member device, an image or a buffer, with
 * every read and write checked against the device's size: read-only
 * opens, and the exclusive read-write opens, writes, FUA writes and
 * flushes of the writer (spec 005, FR-003, FR-021, FR-022).
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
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

static int dev_open(struct ss_dev *d, const char *path, bool rw,
		    struct sspaces_err *err);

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
	return dev_open(d, path, false, err);
}

/**
 * ss_dev_open_rw() - open a device or an image for writing, exclusively
 * @d: the device to fill in
 * @path: its path
 * @err: error
 *
 * A block device is opened with O_EXCL (the kernel refuses it while it is
 * mounted or claimed, as by dm-sspaces), an image file is locked with
 * flock(LOCK_EX | LOCK_NB) for as long as it stays open (FR-003).
 *
 * Return: 0; -EBUSY when another user holds the device or the image; or
 * another negative errno.
 */
int ss_dev_open_rw(struct ss_dev *d, const char *path,
		   struct sspaces_err *err)
{
	return dev_open(d, path, true, err);
}

static int dev_open(struct ss_dev *d, const char *path, bool rw,
		    struct sspaces_err *err)
{
	struct stat st;
	u64 size = 0;
	int fd, flags = O_RDONLY | O_CLOEXEC;

	memset(d, 0, sizeof(*d));
	d->path = path;
	d->fd = -1;
	if (rw) {
		if (stat(path, &st) < 0)
			return ss_fail(err, -errno, "%s: cannot open: %s",
				       path, strerror(errno));
		flags = O_RDWR | O_CLOEXEC | (S_ISBLK(st.st_mode) ? O_EXCL : 0);
	}
	fd = open(path, flags);
	if (fd < 0) {
		int e = errno;

		return ss_fail(err, rw && e == EBUSY ? -EBUSY : -e,
			       "%s: cannot open%s: %s", path,
			       rw ? " for writing" : "", strerror(e));
	}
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
		if (rw && flock(fd, LOCK_EX | LOCK_NB) < 0) {
			int e = errno == EWOULDBLOCK ? EBUSY : errno;

			close(fd);
			return ss_fail(err, -e, "%s: in use by another writer: %s",
				       path, strerror(e));
		}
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
	d->rw = rw;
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

/**
 * ss_dev_mem_rw() - use a buffer as a writable device (tests)
 * @d: the device to fill in
 * @name: name for messages
 * @buf: the data
 * @len: its length
 */
void ss_dev_mem_rw(struct ss_dev *d, const char *name, u8 *buf, size_t len)
{
	ss_dev_mem(d, name, buf, len);
	d->wmem = buf;
	d->rw = true;
}

/* the test hook (TR-002): every write and flush, in the order issued */
static ss_dev_hook_fn dev_hook;
static void *dev_hook_ctx;

/**
 * ss_dev_set_hook() - record every write and flush (tests)
 * @fn: called once per write and flush when it has completed, in order;
 *	NULL to stop
 * @ctx: passed to @fn
 */
void ss_dev_set_hook(ss_dev_hook_fn fn, void *ctx)
{
	dev_hook = fn;
	dev_hook_ctx = ctx;
}

static int dev_done(const struct ss_dev_io *io)
{
	if (dev_hook)
		dev_hook(dev_hook_ctx, io);
	return io->ret;
}

/**
 * ss_dev_write() - write exactly @len bytes at @off
 * @d: a device opened with ss_dev_open_rw() or ss_dev_mem_rw()
 * @off: byte offset
 * @buf: the bytes
 * @len: their number
 * @flags: SS_DEV_FUA: durable when the call returns (RWF_DSYNC)
 * @err: error
 *
 * A write past the end of the device is an error, never a short write.
 *
 * Return: 0; -EROFS for a device not opened for writing; -EINVAL past
 * the end; -EIO.
 */
int ss_dev_write(const struct ss_dev *d, u64 off, const void *buf,
		 size_t len, unsigned int flags, struct sspaces_err *err)
{
	struct ss_dev_io io = { SS_DEV_OP_WRITE, d, off, buf, len, flags, 0 };
	const u8 *p = buf;

	if (!d->rw)
		return ss_fail(err, -EROFS, "%s: not open for writing",
			       d->path);
	if (off > d->size || len > d->size - off || (flags & ~SS_DEV_FUA))
		return ss_fail(err, -EINVAL,
			       "%s: write of %zu bytes at %llu is past the end (%llu)",
			       d->path, len, (unsigned long long)off,
			       (unsigned long long)d->size);
	if (d->fd < 0) {
		memcpy(d->wmem + off, buf, len);
		return dev_done(&io);
	}
	while (len) {
		struct iovec iov = { (void *)p, len };
		ssize_t r = pwritev2(d->fd, &iov, 1, (off_t)off,
				     flags & SS_DEV_FUA ? RWF_DSYNC : 0);

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			io.ret = ss_fail(err, -EIO, "%s: write at %llu: %s",
					 d->path, (unsigned long long)off,
					 r < 0 ? strerror(errno) : "no progress");
			return dev_done(&io);
		}
		p += r;
		off += (u64)r;
		len -= (size_t)r;
	}
	return dev_done(&io);
}

/**
 * ss_dev_flush() - make every completed write durable (fdatasync)
 * @d: a device opened with ss_dev_open_rw() or ss_dev_mem_rw()
 * @err: error
 *
 * Return: 0; -EROFS for a device not opened for writing; -EIO.
 */
int ss_dev_flush(const struct ss_dev *d, struct sspaces_err *err)
{
	struct ss_dev_io io = { SS_DEV_OP_FLUSH, d, 0, NULL, 0, 0, 0 };

	if (!d->rw)
		return ss_fail(err, -EROFS, "%s: not open for writing",
			       d->path);
	if (d->fd >= 0 && fdatasync(d->fd) < 0)
		io.ret = ss_fail(err, -EIO, "%s: flush: %s", d->path,
				 strerror(errno));
	return dev_done(&io);
}

#define DIRECT_ALIGN	4096U

/**
 * ss_dev_read_direct() - read exactly @len bytes at @off past the page
 *	cache (review m5: a table slot a dm target wrote is never read from
 *	a stale cached copy)
 * @d: the device
 * @off: byte offset
 * @buf: destination
 * @len: number of bytes
 * @err: error
 *
 * The path is opened again with O_DIRECT and the whole 4 KiB blocks
 * around the range are read into an aligned buffer. On a file system
 * without O_DIRECT the cached pages of the range are dropped first and
 * the range is read normally; a buffer device is read as it is.
 *
 * Return: 0 or a negative errno.
 */
int ss_dev_read_direct(const struct ss_dev *d, u64 off, void *buf,
		       size_t len, struct sspaces_err *err)
{
	u64 start, end;
	size_t span, got = 0;
	void *a = NULL;
	int fd, ret = 0;

	if (off > d->size || len > d->size - off)
		return ss_fail(err, -EINVAL,
			       "%s: read of %zu bytes at %llu is past the end (%llu)",
			       d->path, len, (unsigned long long)off,
			       (unsigned long long)d->size);
	if (d->fd < 0 || !len)
		return ss_dev_read(d, off, buf, len, err);
	fd = open(d->path, O_RDONLY | O_DIRECT | O_CLOEXEC);
	if (fd < 0) {
		if (errno != EINVAL)
			return ss_fail(err, -errno, "%s: cannot open: %s",
				       d->path, strerror(errno));
		/* no O_DIRECT here: drop the cached range, then read it */
		posix_fadvise(d->fd, (off_t)off, (off_t)len,
			      POSIX_FADV_DONTNEED);
		return ss_dev_read(d, off, buf, len, err);
	}
	start = off - off % DIRECT_ALIGN;
	end = off + len;
	end += (DIRECT_ALIGN - end % DIRECT_ALIGN) % DIRECT_ALIGN;
	span = (size_t)(end - start);
	if (posix_memalign(&a, DIRECT_ALIGN, span)) {
		close(fd);
		return ss_fail(err, -ENOMEM, "%s: out of memory", d->path);
	}
	/* a short read at the device's end is fine once the range is in */
	while (got < off + len - start) {
		ssize_t r = pread(fd, (u8 *)a + got, span - got,
				  (off_t)(start + got));

		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0) {
			ret = ss_fail(err, -EIO, "%s: direct read at %llu: %s",
				      d->path, (unsigned long long)off,
				      r < 0 ? strerror(errno) : "end of file");
			break;
		}
		got += (size_t)r;
	}
	if (!ret)
		memcpy(buf, (u8 *)a + (off - start), len);
	free(a);
	close(fd);
	return ret;
}
