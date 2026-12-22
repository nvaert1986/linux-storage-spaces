// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_write.c - the userspace writer (spec 005): a space granted by
 * sspaces_rw_check() is opened with its members read-write and
 * exclusive, brought in step (ss_resync()), and then written through the
 * shared core: the write plan of ssc_write_plan() (FR-021 to FR-023) and,
 * for a mirror, the dirty region table cycle of struct ssc_drt (FR-030 to
 * FR-037), so that the kernel target and this writer produce the same
 * bytes. One caller at a time: a read never overlaps a write in flight
 * (FR-051).
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include "sspaces_int.h"
#include "sspaces_core.h"

struct sspaces_writer {
	const struct sspaces_set *set;
	const struct sspaces_pool *p;
	const struct sspaces_space *s;
	unsigned int pool;
	unsigned int space;
	struct sspaces_reader *r;
	const struct ssc_space *sp;
	struct sspaces_rw_verdict v;
	struct ss_resync_report rep;
	struct ss_dev *dev;
	bool own_devs;
	u8 *used;		/* members holding the space or its table */
	bool mirror;
	struct ssc_drt drt;
	u8 *slot;
	bool failed;
	unsigned int block;
	pthread_mutex_t lock;	/* one request at a time (FR-051, FR-082) */
};

static int fail_dev(struct sspaces_writer *w, struct sspaces_err *err,
		    int ret)
{
	w->failed = true;
	if (ret != -EIO)
		ss_fail(err, -EIO, "space %s: a write failed (%d): every further write fails",
			w->s->name, ret);
	return -EIO;
}

/* a table write: slot A on every copy, durable, then slot B (FR-030) */
static int table_write(struct sspaces_writer *w, struct sspaces_err *err)
{
	const struct sspaces_drt *d = &w->v.drt;
	unsigned int slot, i;
	int ret = 0;

	for (slot = 0; !ret && slot < 2; slot++)
		for (i = slot; !ret && i < d->n_slots; i += 2) {
			const struct sspaces_drt_slot *t = &d->slots[i];

			ret = ssc_drt_build(w->slot, w->drt.next,
					    w->drt.n_next,
					    t->why == SSPACES_DRT_VALID ?
					    t->kept : NULL);
			if (!ret)
				ret = ss_dev_write(&w->dev[t->member], t->off,
						   w->slot, SSC_DRT_SLOT,
						   SS_DEV_FUA, err);
		}
	ssc_drt_done(&w->drt, ret);
	return ret;
}

/* a flush to every member holding the space or its table (decision 6) */
static int flush_all(struct sspaces_writer *w, struct sspaces_err *err)
{
	u64 id = w->mirror ? ssc_drt_flush_begin(&w->drt) : 0;
	unsigned int i;
	int ret = 0;

	for (i = 0; !ret && i < w->p->n_members; i++)
		if (w->used[i])
			ret = ss_dev_flush(&w->dev[i], err);
	if (w->mirror)
		ssc_drt_flush_end(&w->drt, id, ret);
	return ret;
}

/* remove the candidates from the table (FR-032, FR-033) */
static int remove_candidates(struct sspaces_writer *w,
			     struct sspaces_err *err)
{
	int ret = flush_all(w, err);

	if (!ret)
		ret = ssc_drt_select(&w->drt, SSC_DRT_REMOVE);
	if (ret == -EAGAIN)
		return 0;
	if (!ret)
		ret = table_write(w, err);
	return ret;
}

int ss_writer_open_devs(const struct sspaces_set *set, unsigned int pool,
			unsigned int space, unsigned int flags,
			struct ss_dev *devs, struct sspaces_writer **out,
			struct sspaces_err *err)
{
	struct sspaces_writer *w;
	unsigned int i;
	u32 source;
	int ret;

	*out = NULL;
	w = calloc(1, sizeof(*w));
	if (!w)
		return ss_fail(err, -ENOMEM, "out of memory");
	pthread_mutex_init(&w->lock, NULL);
	w->set = set;
	w->pool = pool;
	w->space = space;
	ret = sspaces_rw_check(set, pool, space, &w->v);
	if (ret) {
		ss_fail(err, ret, "%s", w->v.msg);
		goto bad;
	}
	w->p = &set->pools[pool];
	w->s = &w->p->spaces[space];
	w->mirror = w->s->resiliency == SSPACES_MIRROR;
	/* FR-019: the pool's logical sector size, as the version 2 table */
	if (w->p->logical_sector != 512 && w->p->logical_sector != 4096) {
		ret = ss_fail(err, -EINVAL, "logical sector size %llu",
			      (unsigned long long)w->p->logical_sector);
		goto bad;
	}
	w->block = (unsigned int)w->p->logical_sector;
	w->dev = devs;
	w->used = calloc(w->p->n_members + 1, 1);
	w->slot = malloc(SSC_DRT_SLOT);
	if (!w->used || !w->slot) {
		ret = ss_fail(err, -ENOMEM, "out of memory");
		goto bad;
	}
	for (i = 0; i < w->s->n_extents; i++)
		w->used[w->p->drives[w->s->extents[i].drive].member] = 1;
	for (i = 0; i < w->v.drt.n_slots; i++)
		w->used[w->v.drt.slots[i].member] = 1;
	/* FR-044: a source copy only with the comparison, below the copies */
	source = flags >> 8 ? (flags >> 8) - 1 : 0;
	if ((flags >> 8 && !(flags & SSPACES_WRITE_COMPARE)) ||
	    (flags >> 8 && (!w->mirror || source >= w->s->copies))) {
		ret = ss_fail(err, -EINVAL,
			      "space %s: --source-copy needs --compare-copies and a copy below %u",
			      w->s->name, w->s->copies);
		goto bad;
	}
	ret = ss_resync(set, pool, space, &w->v, devs,
			flags & SSPACES_WRITE_COMPARE, source, NULL, NULL,
			&w->rep, err);
	if (ret)
		goto bad;
	ret = sspaces_space_open(set, pool, space,
				 w->mirror ? SSPACES_OPEN_INTERNAL : 0, &w->r,
				 err);
	if (!ret)
		ret = sspaces_read(w->r, 0, w->slot, 0, err);
	if (ret)
		goto bad;
	w->sp = ss_reader_core(w->r);
	if (!w->sp) {
		ret = ss_fail(err, -EINVAL, "space %s: no layout", w->s->name);
		goto bad;
	}
	if (w->mirror) {
		ret = ssc_drt_init(&w->drt, w->sp);
		if (ret) {
			ss_fail(err, ret, "space %s: table state", w->s->name);
			goto bad;
		}
	}
	*out = w;
	return 0;
bad:
	w->dev = NULL;
	if (w->r)
		sspaces_space_close(w->r);
	sspaces_rw_verdict_free(&w->v);
	free(w->used);
	free(w->slot);
	pthread_mutex_destroy(&w->lock);
	free(w);
	return ret;
}

/**
 * sspaces_writer_open() - open a space for writing (spec 005)
 * @set: the scan result
 * @pool: index of the pool
 * @space: index of the space
 * @flags: SSPACES_WRITE_COMPARE for the comparison (FR-044), with
 *	SSPACES_WRITE_SOURCE(n) for its source copy
 * @out: the writer; release it with sspaces_writer_close()
 * @err: error; for a refusal "read-write refused: ..." (FR-005 to FR-018)
 *
 * The members are opened read-write and exclusively (FR-003), the copies
 * brought in step (FR-040, FR-040a), and only then are writes accepted.
 *
 * Return: 0; -EROFS for a refusal; -EBUSY when a member is in use; or
 * another negative errno.
 */
int sspaces_writer_open(const struct sspaces_set *set, unsigned int pool,
			unsigned int space, unsigned int flags,
			struct sspaces_writer **out, struct sspaces_err *err)
{
	const struct sspaces_pool *p;
	struct ss_dev *devs;
	unsigned int i;
	int ret;

	*out = NULL;
	if (pool >= set->n_pools)
		return ss_fail(err, -EINVAL, "no such pool");
	p = &set->pools[pool];
	devs = calloc(p->n_members + 1, sizeof(*devs));
	if (!devs)
		return ss_fail(err, -ENOMEM, "out of memory");
	for (i = 0; i < p->n_members; i++)
		devs[i].fd = -1;
	for (i = 0; i < p->n_members; i++) {
		ret = ss_dev_open_rw(&devs[i], p->members[i].path, err);
		if (ret)
			goto bad;
	}
	ret = ss_writer_open_devs(set, pool, space, flags, devs, out, err);
	if (!ret) {
		(*out)->own_devs = true;
		return 0;
	}
bad:
	for (i = 0; i < p->n_members; i++)
		ss_dev_close(&devs[i]);
	free(devs);
	return ret;
}

/**
 * sspaces_write() - write a range of the space
 * @w: the writer
 * @off: byte offset, a multiple of the logical block size
 * @buf: the bytes
 * @len: their number, a multiple of the logical block size
 * @flags: SSPACES_WRITE_FUA: durable on every member when it returns
 * @err: error
 *
 * Return: 0 when every piece is on every copy; -EINVAL for a range
 * outside the space or not aligned; -ENOSPC for a range in a group a thin
 * space has not allocated (nothing written, FR-023); -EIO after any
 * write error, now and for every later write (FR-037).
 */
static int write_locked(struct sspaces_writer *w, uint64_t off,
			const void *buf, size_t len, unsigned int flags,
			struct sspaces_err *err)
{
	struct ssc_wpiece *pc;
	char msg[SSPACES_MSG_LEN];
	u64 max;
	u32 n = 0, i, j;
	int ret, g;

	if (w->failed)
		return ss_fail(err, -EIO, "space %s: writing failed earlier",
			       w->s->name);
	if (off % w->block || len % w->block)
		return ss_fail(err, -EINVAL,
			       "write at %llu of %zu bytes not aligned to %u",
			       (unsigned long long)off, len, w->block);
	max = ssc_write_plan_max(w->sp, len);
	pc = calloc(max ? max : 1, sizeof(*pc));
	if (!pc)
		return ss_fail(err, -ENOMEM, "out of memory");
	ret = ssc_write_plan(w->sp, off, len, pc, (u32)max, &n, msg,
			     sizeof(msg));
	if (ret) {
		ss_fail(err, ret, "space %s: %s", w->s->name, msg);
		goto out;
	}
	/* FR-030: every group of the write durable in the table first */
	if (w->mirror) {
		bool need = false;

		for (i = 0; i < n; i++) {
			g = ssc_drt_find(&w->drt, pc[i].vunit);
			if (g < 0) {
				ret = ss_fail(err, -EIO, "group not in the table state");
				goto out;
			}
			need |= ssc_drt_want(&w->drt, (u32)g) == 1;
		}
		if (need) {
			ret = ssc_drt_select(&w->drt, SSC_DRT_MARK);
			if (ret == -ENOSPC) {
				/* FR-032: a safety net only (FR-017) */
				ret = remove_candidates(w, err);
				if (!ret)
					ret = ssc_drt_select(&w->drt,
							     SSC_DRT_MARK);
			}
			if (!ret)
				ret = table_write(w, err);
			if (ret) {
				ret = fail_dev(w, err, ret);
				goto out;
			}
		}
		for (i = 0; i < n; i++)
			if (!i || pc[i].vunit != pc[i - 1].vunit) {
				g = ssc_drt_find(&w->drt, pc[i].vunit);
				ret = ssc_drt_write_begin(&w->drt, (u32)g);
				if (ret) {
					ret = fail_dev(w, err, ret);
					goto out;
				}
			}
	}
	/* FR-021, FR-022: every piece to its member, FUA when asked */
	for (i = 0; !ret && i < n; i++)
		ret = ss_dev_write(&w->dev[pc[i].member], pc[i].off,
				   (const u8 *)buf + pc[i].boff, pc[i].len,
				   flags & SSPACES_WRITE_FUA ? SS_DEV_FUA : 0,
				   err);
	if (w->mirror)
		for (j = 0; j < n; j++)
			if (!j || pc[j].vunit != pc[j - 1].vunit)
				ssc_drt_write_end(&w->drt,
						  (u32)ssc_drt_find(&w->drt,
								    pc[j].vunit),
						  ret);
	if (ret)
		ret = fail_dev(w, err, ret);
out:
	/* FR-084: every group of a failed request is suspect for good */
	for (i = 0; w->failed && w->mirror && i < n; i++) {
		g = ssc_drt_find(&w->drt, pc[i].vunit);
		if (g >= 0)
			ssc_drt_set_suspect(&w->drt, (u32)g);
	}
	free(pc);
	return ret;
}

int sspaces_write(struct sspaces_writer *w, uint64_t off, const void *buf,
		  size_t len, unsigned int flags, struct sspaces_err *err)
{
	int ret;

	pthread_mutex_lock(&w->lock);
	ret = write_locked(w, off, buf, len, flags, err);
	pthread_mutex_unlock(&w->lock);
	return ret;
}

/**
 * sspaces_writer_read() - read a range through the writer (FR-050, FR-052)
 * @w: the writer
 * @off: byte offset
 * @buf: destination
 * @len: length
 * @err: error
 *
 * Return: as sspaces_read().
 */
int sspaces_writer_read(struct sspaces_writer *w, uint64_t off, void *buf,
			size_t len, struct sspaces_err *err)
{
	int ret;

	pthread_mutex_lock(&w->lock);
	ret = sspaces_read(w->r, off, buf, len, err);
	pthread_mutex_unlock(&w->lock);
	return ret;
}

/* a view reads its copy past the page cache (review m5; FR-080) */
static int view_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	struct sspaces_writer *w = ctx;
	struct sspaces_err e;

	return ss_dev_read_direct(&w->dev[member], off, buf, len, &e);
}

/**
 * sspaces_writer_read_copy() - read a range of one copy, a per-copy view
 *	(FR-080, FR-082, FR-084, FR-086)
 * @w: the writer of a mirror
 * @copy: the copy number, below the space's copies
 * @off: byte offset
 * @buf: destination
 * @len: length
 * @err: error
 *
 * Served under the writer's lock, so never during a write, a table write,
 * a flush or the release; the copy's bytes as the members hold them, read
 * past the page cache, without comparing copies; zeros for a thin space's
 * unallocated groups. Nothing is written, nothing in the writer changes.
 *
 * Return: 0; -EINVAL for a simple space, a copy out of range or a range
 * outside the space; -EIO for a range that overlaps a suspect group, or
 * when the copy cannot be read.
 */
int sspaces_writer_read_copy(struct sspaces_writer *w, unsigned int copy,
			     uint64_t off, void *buf, size_t len,
			     struct sspaces_err *err)
{
	struct ssc_io io = { view_read, w };
	char msg[SSPACES_MSG_LEN];
	int ret;

	if (!w->mirror || copy >= w->s->copies)
		return ss_fail(err, -EINVAL, "space %s has no copy %u to view",
			       w->s->name, copy);
	pthread_mutex_lock(&w->lock);
	if (ssc_drt_suspect(&w->drt, w->sp, off, len)) {
		ret = ss_fail(err, -EIO,
			      "space %s: the range at %llu is in a group whose write failed",
			      w->s->name, (unsigned long long)off);
	} else {
		ret = ssc_read_copy(w->sp, &io, copy, off, buf, len, msg,
				    sizeof(msg));
		if (ret)
			ss_fail(err, ret, "space %s: %s", w->s->name, msg);
	}
	pthread_mutex_unlock(&w->lock);
	return ret;
}

/**
 * sspaces_writer_copies() - the copies of the writer's space (1 simple)
 * @w: the writer
 *
 * Return: the number.
 */
unsigned int sspaces_writer_copies(const struct sspaces_writer *w)
{
	return w->s->copies;
}

/**
 * sspaces_writer_report() - what the setup's resync did (FR-040a: "the
 *	setup reports that a full resync ran and why"; FR-044 per copy)
 * @w: the writer
 * @buf: the text, one line
 * @len: its size
 *
 * Return: the length of the text, 0 when nothing ran.
 */
int sspaces_writer_report(const struct sspaces_writer *w, char *buf,
			  size_t len)
{
	const struct ss_resync_report *r = &w->rep;
	int n = 0;
	u32 c;

	buf[0] = 0;
	if (!r->why && !r->compared)
		return 0;
	n = snprintf(buf, len, "%s%s from copy %u: %u groups, %u ranges",
		     r->why == SS_RESYNC_FULL ? "full resync" :
		     r->why == SS_RESYNC_MARKS ? "resync of the marks" : "",
		     r->compared ? (r->why ? " and comparison" : "comparison") :
		     "", r->source, r->groups, r->ranges);
	for (c = 0; c < w->s->copies && c < SSPACES_MAX_COPIES; c++)
		if (c != r->source && n > 0 && (size_t)n < len)
			n += snprintf(buf + n, len - (size_t)n,
				      "; copy %u: %u ranges, %llu bytes", c,
				      r->ranges_copy[c],
				      (unsigned long long)r->bytes_copy[c]);
	return n;
}

/**
 * sspaces_flush() - make every completed write durable on every member
 * @w: the writer
 * @err: error
 *
 * Return: 0, or -EIO (the writer then fails every further write).
 */
int sspaces_flush(struct sspaces_writer *w, struct sspaces_err *err)
{
	int ret;

	pthread_mutex_lock(&w->lock);
	if (w->failed)
		ret = ss_fail(err, -EIO, "space %s: writing failed earlier",
			      w->s->name);
	else
		ret = flush_all(w, err) ? -EIO : 0;
	if (ret && !w->failed)
		ret = fail_dev(w, err, ret);
	pthread_mutex_unlock(&w->lock);
	return ret;
}

/**
 * sspaces_writer_idle() - the device had no write for SSC_DRT_IDLE_MS:
 *	flush and remove the candidates from the table (plan decision 5)
 * @w: the writer
 * @err: error
 *
 * Return: 0, or -EIO.
 */
int sspaces_writer_idle(struct sspaces_writer *w, struct sspaces_err *err)
{
	int ret = 0;

	pthread_mutex_lock(&w->lock);
	if (w->failed)
		ret = ss_fail(err, -EIO, "space %s: writing failed earlier",
			      w->s->name);
	else if (w->mirror && remove_candidates(w, err))
		ret = fail_dev(w, err, -EIO);
	pthread_mutex_unlock(&w->lock);
	return ret;
}

/**
 * sspaces_writer_close() - the clean release (FR-034)
 * @w: the writer
 * @err: error
 *
 * Every member flushed, then the clean table (count 0, sequence 0) in
 * both slots of every copy, durable. After a failure the table is left
 * as it is (FR-037).
 *
 * Return: 0, or the error of the release.
 */
int sspaces_writer_close(struct sspaces_writer *w, struct sspaces_err *err)
{
	unsigned int i;
	int ret = 0;

	if (!w)
		return 0;
	/* the caller has ended every other user of @w (the export's threads) */
	pthread_mutex_lock(&w->lock);
	if (!w->failed) {
		ret = flush_all(w, err);
		if (!ret && w->mirror) {
			ret = ssc_drt_select(&w->drt, SSC_DRT_CLEAR);
			if (!ret)
				ret = table_write(w, err);
		}
	} else {
		ret = ss_fail(err, -EIO, "space %s: writing failed: the table keeps its marks",
			      w->s->name);
	}
	if (w->mirror)
		ssc_drt_free(&w->drt);
	sspaces_space_close(w->r);
	sspaces_rw_verdict_free(&w->v);
	if (w->own_devs) {
		for (i = 0; i < w->p->n_members; i++)
			ss_dev_close(&w->dev[i]);
		free(w->dev);
	}
	free(w->used);
	free(w->slot);
	pthread_mutex_unlock(&w->lock);
	pthread_mutex_destroy(&w->lock);
	free(w);
	return ret;
}

uint64_t sspaces_writer_size(const struct sspaces_writer *w)
{
	return w->s->size;
}

unsigned int sspaces_writer_block(const struct sspaces_writer *w)
{
	return w->block;
}

const struct sspaces_rw_verdict *
sspaces_writer_verdict(const struct sspaces_writer *w)
{
	return &w->v;
}

/**
 * sspaces_writer_table() - the version 2 dm table of an open writer, after
 *	its resync (spec 005 FR-060, for sspaces-setup --read-write)
 * @w: the writer
 * @id: the instance id, 128 random bits (FR-062)
 * @out: the table line (free it)
 * @err: error
 *
 * Return: 0, or a negative errno.
 */
int sspaces_writer_table(const struct sspaces_writer *w,
			 const u8 id[SSPACES_ID_LEN], char **out,
			 struct sspaces_err *err)
{
	return ss_table_v2(w->r, &w->v, id, out, err);
}

/**
 * sspaces_rw_table() - the version 2 table of a space as it stands, a dry
 *	view: the read-write check, nothing opened for writing, no resync
 * @set: the scan result
 * @pool: index of the pool
 * @space: index of the space
 * @id: the instance id to print
 * @out: the table line (free it)
 * @err: error; a refusal as sspaces_rw_check() gives it (-EROFS)
 *
 * The kernel target takes a version 2 table to describe a clean dirty
 * region table (FR-060: it never reads a slot); a table with marks or a
 * torn slot needs the resync of a read-write setup first, so the view
 * refuses then (review M3).
 *
 * Return: 0; -EROFS for a refusal or a table that is not clean; or
 * another negative errno.
 */
int sspaces_rw_table(const struct sspaces_set *set, unsigned int pool,
		     unsigned int space, const u8 id[SSPACES_ID_LEN], char **out,
		     struct sspaces_err *err)
{
	struct sspaces_rw_verdict v;
	struct sspaces_reader *r = NULL;
	int ret;

	*out = NULL;
	ret = sspaces_rw_check(set, pool, space, &v);
	if (ret) {
		ss_fail(err, ret, "%s", v.msg);
		goto out;
	}
	if (v.table_state == SSPACES_TABLE_MARKS ||
	    v.table_state == SSPACES_TABLE_TORN) {
		ret = ss_fail(err, -EROFS,
			      "the dirty region table has %s: no table is printed before a read-write setup has brought the copies in step",
			      v.table_state == SSPACES_TABLE_TORN ?
			      "a torn or invalid slot" : "marks");
		goto out;
	}
	ret = sspaces_space_open(set, pool, space,
				 set->pools[pool].spaces[space].resiliency ==
				 SSPACES_MIRROR ? SSPACES_OPEN_INTERNAL : 0, &r,
				 err);
	if (!ret)
		ret = sspaces_read(r, 0, NULL, 0, err);
	if (!ret)
		ret = ss_table_v2(r, &v, id, out, err);
out:
	if (r)
		sspaces_space_close(r);
	sspaces_rw_verdict_free(&v);
	return ret;
}
