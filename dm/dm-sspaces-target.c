// SPDX-License-Identifier: GPL-2.0-only
/*
 * dm-sspaces - a device-mapper target for Microsoft Storage Spaces virtual
 * disks (spec 003; writes: spec 005).
 *
 * The pool metadata is parsed and checked in userspace (sspaces-setup,
 * with the fuzzed library); this target only receives the resulting table
 * and checks every value of it again (sspaces_core.c). Reads go through
 * the same read engine as the userspace tools: every present mirror copy
 * is compared, every parity row is checked against its parity, missing
 * pieces are rebuilt where the layout allows, and the newer writes of a
 * parity space's write-back cache or journal are laid over the result.
 * Data that cannot be read with certainty fails with an I/O error.
 *
 * A version 1 table is read-only: writes are killed, and it must be loaded
 * read-only. A version 2 table (spec 005, FR-060 to FR-062), set up by
 * sspaces-setup --read-write after its userspace check and resync, may be
 * loaded writable: writes are split by the shared core's write plan and
 * go to every copy (FR-021, FR-022), a mirror's new groups are marked in
 * its dirty region table first (FR-030, FR-031), removal follows a flush
 * (FR-033), and the clean table is written at suspend (FR-034). Every
 * request, read or write, is served by one ordered worker under one
 * lock, so a read never overlaps a write (FR-051). The target never reads
 * a table slot (FR-060).
 *
 * Table: see sspaces_core.h and the manual page of sspaces-setup.
 */
#include <linux/atomic.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/device-mapper.h>
#include <linux/dm-io.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include "sspaces_core.h"

#define DM_MSG_PREFIX	"sspaces"
#define MEMBER_ARG0	10	/* the member paths follow 10 layout fields */
#define MEMBER_ARG0_RW	12	/* version 2: and the sector size and id */
#define WRITE_MAX	BIT(20)		/* the largest write a bio carries */

/**
 * struct sspaces_c - one mapped space
 * @sp: the validated table
 * @dev: its members (NULL where the table names none)
 * @client: dm_io client
 * @wq: the reads are served here
 * @lock: one read at a time uses @scr and @bounce
 * @scr: the read engine's buffers
 * @bounce: sector-aligned reads of the members
 * @bounce_len: its size
 * @err: the last error message
 * @rw: the table is version 2 and loaded writable
 * @failed: a write, flush or table write failed: every later write fails
 *	and the table is never cleared by this instance (FR-037)
 * @released: the clean table was written (FR-034); a write sets it back
 * @lbs: the largest logical block size of the members
 * @drt: a writable mirror's table state (marked, in flight, candidates)
 * @pc: the pieces of one write (WRITE_MAX)
 * @n_pc: room in @pc
 * @wbuf: one write's data, linear
 * @slot: one table slot being built
 * @idle: clears the candidates after SSC_DRT_IDLE_MS without a write
 * @ref: the instance's references: its read-write target and every
 *	per-copy view bound to it (FR-085)
 * @list: in the module's list of version 2 instances, by @sp.id
 * @live: the read-write target exists; cleared under @lock by its
 *	destructor, after which the members are gone and views fail (FR-085)
 * @n_views: views bound (FR-088)
 */
struct sspaces_c {
	struct ssc_space sp;
	struct dm_dev *dev[SSC_MAX_MEMBERS];
	struct dm_io_client *client;
	struct workqueue_struct *wq;
	struct mutex lock;	/* one request at a time: every buffer here */
	struct ssc_scratch scr;
	u8 *bounce;
	size_t bounce_len;
	char err[128];
	bool rw;
	bool failed;
	bool released;
	unsigned int lbs;
	struct ssc_drt drt;
	struct ssc_wpiece *pc;
	u32 n_pc;
	u8 *wbuf;
	u8 *slot;
	struct delayed_work idle;
	struct kref ref;
	struct list_head list;
	bool live;
	atomic_t n_views;
};

/*
 * the version 2 instances of the module, by instance id (FR-062): a view
 * (target sspaces-copy) finds its read-write instance here
 */
static LIST_HEAD(instances);
static DEFINE_MUTEX(instances_lock);

/**
 * struct sspaces_view - a per-copy view (target sspaces-copy, FR-080)
 * @sc: its instance (a reference)
 * @copy: the copy it reads
 * @refused: reads refused for suspect groups or a gone instance (FR-088)
 * @gone_logged: the instance's end was logged once (FR-085)
 */
struct sspaces_view {
	struct sspaces_c *sc;
	u32 copy;
	atomic_t refused;
	atomic_t gone_logged;
};

/**
 * struct sspaces_work - one request on the instance's ordered worker
 * @work: the work item
 * @sc: the instance
 * @view: the view the request came to, or NULL for the space itself
 * @bio: the request
 */
struct sspaces_work {
	struct work_struct work;
	struct sspaces_c *sc;
	struct sspaces_view *view;
	struct bio *bio;
};

/* the engine reads @len bytes at byte @off of member @member */
static int member_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	struct sspaces_c *sc = ctx;
	u64 lbs, start, end, first, last;
	size_t span;
	struct dm_io_region where;
	struct dm_io_request req = {
		.bi_opf = REQ_OP_READ | REQ_SYNC,
		.client = sc->client,
	};
	unsigned long error_bits = 0;
	int ret;

	if (member >= sc->sp.n_members || !sc->dev[member])
		return -EIO;
	/*
	 * Whole logical blocks of the member: the block layer refuses a bio
	 * that is not (bio_unaligned()), so a 4Kn member failed every read
	 * that was not 4 KiB aligned (review S10)
	 */
	lbs = bdev_logical_block_size(sc->dev[member]->bdev);
	start = round_down(off, lbs);
	end = round_up(off + len, lbs);
	first = start >> SECTOR_SHIFT;
	last = end >> SECTOR_SHIFT;
	span = (size_t)(end - start);
	if (span > sc->bounce_len)
		return -EIO;
	where.bdev = sc->dev[member]->bdev;
	where.sector = first;
	where.count = last - first;
	req.mem.type = DM_IO_VMA;
	req.mem.ptr.vma = sc->bounce;
	ret = dm_io(&req, 1, &where, &error_bits, NULL, IOPRIO_DEFAULT);
	if (ret || error_bits)
		return -EIO;
	memcpy(buf, sc->bounce + (off - start), len);
	return 0;
}

/* write @len bytes at byte @off of member @member, FUA when asked */
static int member_write(struct sspaces_c *sc, u32 member, u64 off,
			void *buf, size_t len, bool fua)
{
	struct dm_io_region where;
	struct dm_io_request req = {
		.bi_opf = REQ_OP_WRITE | REQ_SYNC | (fua ? REQ_FUA : 0),
		.client = sc->client,
		.mem.type = DM_IO_VMA,
		.mem.ptr.vma = buf,
	};
	unsigned long error_bits = 0;

	/* pieces and slots are whole logical blocks (checked at load) */
	if (member >= sc->sp.n_members || !sc->dev[member] ||
	    (off | len) & (sc->lbs - 1))
		return -EIO;
	where.bdev = sc->dev[member]->bdev;
	where.sector = off >> SECTOR_SHIFT;
	where.count = len >> SECTOR_SHIFT;
	if (dm_io(&req, 1, &where, &error_bits, NULL, IOPRIO_DEFAULT) ||
	    error_bits)
		return -EIO;
	return 0;
}

/* a flush to every member (decision 6: they all hold the space or table) */
static int flush_all(struct sspaces_c *sc)
{
	u64 id = sc->sp.n_drt ? ssc_drt_flush_begin(&sc->drt) : 0;
	unsigned int i;
	int ret = 0;

	for (i = 0; !ret && i < sc->sp.n_members; i++)
		if (sc->dev[i])
			ret = blkdev_issue_flush(sc->dev[i]->bdev);
	if (sc->sp.n_drt)
		ssc_drt_flush_end(&sc->drt, id, ret);
	return ret ? -EIO : 0;
}

/*
 * the table write of ssc_drt_select(): slot A on every copy with FUA,
 * then slot B on every copy (FR-030, FR-035), the kept bytes per slot
 */
static int table_write(struct sspaces_c *sc)
{
	unsigned int s, i;
	int ret = 0;

	for (s = 0; !ret && s < 2; s++)
		for (i = 0; !ret && i < sc->sp.n_drt; i++) {
			const struct ssc_drt_copy *d = &sc->sp.drt[i];

			ret = ssc_drt_build(sc->slot, sc->drt.next,
					    sc->drt.n_next, d->kept[s]);
			if (!ret)
				ret = member_write(sc, d->member, d->slot[s],
						   sc->slot, SSC_DRT_SLOT, true);
		}
	ssc_drt_done(&sc->drt, ret);
	if (ret)
		sc->failed = true;
	return ret;
}

/* flush, then remove the candidates from the table (FR-032, FR-033) */
static int remove_candidates(struct sspaces_c *sc)
{
	int ret = flush_all(sc);

	if (!ret)
		ret = ssc_drt_select(&sc->drt, SSC_DRT_REMOVE);
	if (ret == -EAGAIN)
		return 0;
	if (!ret)
		ret = table_write(sc);
	if (ret)
		sc->failed = true;
	return ret;
}

/* one write bio: FR-021 to FR-023, FR-030, FR-037; @lock held */
static int do_write(struct sspaces_c *sc, struct bio *bio)
{
	u64 off = bio->bi_iter.bi_sector << SECTOR_SHIFT;
	size_t len = bio->bi_iter.bi_size, at = 0;
	bool fua = bio->bi_opf & REQ_FUA, need = false;
	struct bvec_iter iter;
	struct bio_vec bv;
	u32 n = 0, i;
	int ret, g;

	if (sc->failed)
		return -EIO;
	/*
	 * FR-019: whole logical sectors of the pool, refused before anything
	 * is written, and not a failure of the device (review m2)
	 */
	if ((off | len) & (sc->lbs - 1))
		return -EINVAL;
	if (bio->bi_opf & REQ_PREFLUSH) {
		ret = flush_all(sc);
		if (ret)
			goto fail;
	}
	if (!len)
		return 0;
	if (len > WRITE_MAX)
		return -EIO;
	bio_for_each_segment(bv, bio, iter) {
		memcpy_from_bvec(sc->wbuf + at, &bv);
		at += bv.bv_len;
	}
	ret = ssc_write_plan(&sc->sp, off, len, sc->pc, sc->n_pc, &n, sc->err,
			     sizeof(sc->err));
	if (ret)
		return ret;	/* -ENOSPC on a thin space: nothing written */
	if (sc->sp.n_drt) {
		for (i = 0; i < n; i++) {
			g = ssc_drt_find(&sc->drt, sc->pc[i].vunit);
			if (g < 0) {
				ret = -EIO;
				goto fail;
			}
			need |= ssc_drt_want(&sc->drt, (u32)g) == 1;
		}
		if (need) {
			ret = ssc_drt_select(&sc->drt, SSC_DRT_MARK);
			if (ret == -ENOSPC) {
				ret = remove_candidates(sc);
				if (!ret)
					ret = ssc_drt_select(&sc->drt,
							     SSC_DRT_MARK);
			}
			if (!ret)
				ret = table_write(sc);
			if (ret)
				goto fail;
		}
		for (i = 0; i < n; i++)
			if (!i || sc->pc[i].vunit != sc->pc[i - 1].vunit) {
				g = ssc_drt_find(&sc->drt, sc->pc[i].vunit);
				ret = ssc_drt_write_begin(&sc->drt, (u32)g);
				if (ret)
					goto fail;
			}
	}
	sc->released = false;
	for (i = 0, ret = 0; !ret && i < n; i++)
		ret = member_write(sc, sc->pc[i].member, sc->pc[i].off,
				   sc->wbuf + sc->pc[i].boff, sc->pc[i].len, fua);
	for (i = 0; sc->sp.n_drt && i < n; i++)
		if (!i || sc->pc[i].vunit != sc->pc[i - 1].vunit)
			ssc_drt_write_end(&sc->drt,
					  (u32)ssc_drt_find(&sc->drt,
							    sc->pc[i].vunit),
					  ret);
	if (!ret) {
		if (sc->sp.n_drt)
			mod_delayed_work(sc->wq, &sc->idle,
					 msecs_to_jiffies(SSC_DRT_IDLE_MS));
		return 0;
	}
fail:
	sc->failed = true;
	/* FR-084: every group of a failed request is suspect for good */
	for (i = 0; sc->sp.n_drt && i < n; i++) {
		g = ssc_drt_find(&sc->drt, sc->pc[i].vunit);
		if (g >= 0)
			ssc_drt_set_suspect(&sc->drt, (u32)g);
	}
	DMERR_LIMIT("write at %llu failed: every further write fails, the table keeps its marks",
		    (unsigned long long)off);
	return -EIO;
}

/* the idle clear (plan decision 5), on the ordered worker */
static void sspaces_idle_fn(struct work_struct *work)
{
	struct sspaces_c *sc = container_of(to_delayed_work(work),
					    struct sspaces_c, idle);

	mutex_lock(&sc->lock);
	/* nothing after the release: a suspended device writes nothing */
	if (!sc->failed && !sc->released && remove_candidates(sc))
		DMERR_LIMIT("the idle clear failed: every further write fails");
	mutex_unlock(&sc->lock);
}

/*
 * the clean release (FR-034): every member flushed, then count 0 in both
 * slots of every copy; never after a failure (FR-037)
 */
static void clean_release(struct sspaces_c *sc)
{
	int ret;

	mutex_lock(&sc->lock);
	if (sc->rw && !sc->failed && !sc->released) {
		ret = flush_all(sc);
		if (!ret && sc->sp.n_drt) {
			ret = ssc_drt_select(&sc->drt, SSC_DRT_CLEAR);
			if (!ret)
				ret = table_write(sc);
		}
		if (ret) {
			sc->failed = true;
			DMERR("the clean release failed: the table keeps its marks");
		} else {
			sc->released = true;
		}
	}
	mutex_unlock(&sc->lock);
}

/*
 * a view's read, under the instance's lock (FR-082): one copy's bytes
 * (FR-080), EIO when the instance is gone (FR-085) or the range is in a
 * suspect group (FR-084); nothing written (FR-086); sets bi_status
 */
static void view_read(struct sspaces_c *sc, struct sspaces_view *v,
		      struct bio *bio)
{
	struct ssc_io io = { member_read, sc };
	u64 off = bio->bi_iter.bi_sector << SECTOR_SHIFT;
	struct bvec_iter iter;
	struct bio_vec bv;
	int ret = 0;

	if (!sc->live) {
		if (!atomic_xchg(&v->gone_logged, 1))
			DMERR("copy view %u: its read-write instance is gone",
			      v->copy);
		atomic_inc(&v->refused);
		bio->bi_status = BLK_STS_IOERR;
		return;
	}
	if (ssc_drt_suspect(&sc->drt, &sc->sp, off, bio->bi_iter.bi_size)) {
		atomic_inc(&v->refused);
		bio->bi_status = BLK_STS_IOERR;
		return;
	}
	bio_for_each_segment(bv, bio, iter) {
		void *p = bvec_kmap_local(&bv);

		ret = ssc_read_copy(&sc->sp, &io, v->copy, off, p, bv.bv_len,
				    sc->err, sizeof(sc->err));
		kunmap_local(p);
		if (ret)
			break;
		off += bv.bv_len;
	}
	bio->bi_status = ret ? BLK_STS_IOERR : BLK_STS_OK;
}

static void sspaces_work_fn(struct work_struct *work)
{
	struct sspaces_work *w = container_of(work, struct sspaces_work, work);
	struct sspaces_c *sc = w->sc;
	struct ssc_io io = { member_read, sc };
	struct bio *bio = w->bio;
	struct bvec_iter iter;
	struct bio_vec bv;
	u64 off = bio->bi_iter.bi_sector << SECTOR_SHIFT;
	int ret = 0;

	mutex_lock(&sc->lock);
	if (w->view) {
		view_read(sc, w->view, bio);
		mutex_unlock(&sc->lock);
		bio_endio(bio);	/* @w is per-bio data: gone after this */
		return;
	}
	if (bio_op(bio) == REQ_OP_WRITE) {
		ret = do_write(sc, bio);
		mutex_unlock(&sc->lock);
		bio->bi_status = !ret ? BLK_STS_OK : ret == -ENOSPC ?
				 BLK_STS_NOSPC : BLK_STS_IOERR;
		bio_endio(bio);	/* @w is per-bio data: gone after this */
		return;
	}
	bio_for_each_segment(bv, bio, iter) {
		void *p = bvec_kmap_local(&bv);

		ret = ssc_read(&sc->sp, &io, &sc->scr, off, p, bv.bv_len,
			       sc->err, sizeof(sc->err));
		kunmap_local(p);
		if (ret)
			break;
		off += bv.bv_len;
	}
	if (ret)
		DMERR_LIMIT("read at %llu: %s", (unsigned long long)off,
			    sc->err);
	mutex_unlock(&sc->lock);
	bio->bi_status = ret ? BLK_STS_IOERR : BLK_STS_OK;
	bio_endio(bio);	/* @w is per-bio data: gone after this */
}

static int sspaces_map(struct dm_target *ti, struct bio *bio)
{
	struct sspaces_c *sc = ti->private;
	struct sspaces_work *w;

	/*
	 * a version 1 or read-only table: no write path at all (spec 003
	 * SC-002); writable: writes and flushes go to the worker, discard and
	 * write zeroes are not offered (FR-024)
	 */
	if (bio_op(bio) != REQ_OP_READ &&
	    (!sc->rw || bio_op(bio) != REQ_OP_WRITE))
		return DM_MAPIO_KILL;
	bio->bi_iter.bi_sector = dm_target_offset(ti, bio->bi_iter.bi_sector);
	/* per-bio data: no allocation that could fail here (review m1) */
	w = dm_per_bio_data(bio, sizeof(*w));
	INIT_WORK(&w->work, sspaces_work_fn);
	w->sc = sc;
	w->view = NULL;
	w->bio = bio;
	queue_work(sc->wq, &w->work);
	return DM_MAPIO_SUBMITTED;
}

/* the members, put by the read-write target that got them */
static void put_members(struct dm_target *ti, struct sspaces_c *sc)
{
	unsigned int i;

	for (i = 0; i < SSC_MAX_MEMBERS; i++)
		if (sc->dev[i]) {
			dm_put_device(ti, sc->dev[i]);
			sc->dev[i] = NULL;
		}
}

/* everything but the members; the worker is idle (no request, no view) */
static void free_inst(struct sspaces_c *sc)
{
	if (sc->wq) {
		cancel_delayed_work_sync(&sc->idle);
		destroy_workqueue(sc->wq);
	}
	if (sc->client)
		dm_io_client_destroy(sc->client);
	ssc_scratch_free(&sc->scr);
	vfree(sc->bounce);
	vfree(sc->wbuf);
	kvfree(sc->pc);
	vfree(sc->slot);
	if (sc->drt.grp)
		ssc_drt_free(&sc->drt);
	ssc_free(&sc->sp);
	kfree(sc);
}

/* the last reference: the read-write target and every view are gone */
static void inst_release(struct kref *ref)
{
	free_inst(container_of(ref, struct sspaces_c, ref));
}

/* a constructor that failed before the instance was listed */
static void sspaces_free_c(struct dm_target *ti, struct sspaces_c *sc)
{
	put_members(ti, sc);
	free_inst(sc);
}

/*
 * Device-mapper prints ti->error after a failed constructor returns
 * (dm_table_add_target()), when the target's context is freed already: the
 * parser's message is copied into one of a few static buffers first (review
 * S1). The last byte of each is never written, so a read stays inside even
 * when concurrent failures reuse a buffer (the text may then be garbled).
 */
#define CTR_ERR_SLOTS	8
#define CTR_ERR_LEN	128

static char ctr_err[CTR_ERR_SLOTS][CTR_ERR_LEN + 1];
static atomic_t ctr_err_next = ATOMIC_INIT(0);

static char *keep_error(const char *msg)
{
	char *b = ctr_err[(unsigned int)atomic_inc_return(&ctr_err_next) %
			  CTR_ERR_SLOTS];

	strscpy(b, msg, CTR_ERR_LEN);
	return b;
}

/*
 * the checks a version 2 table leaves to the devices (plan, "The
 * read-write dm table"), and the preallocated write state
 */
static int rw_setup(struct dm_target *ti, struct sspaces_c *sc)
{
	unsigned int i, s;
	int ret;

	if (sc->sp.interleave < sc->lbs) {
		ti->error = "the interleave is smaller than a member's logical block";
		return -EINVAL;
	}
	for (i = 0; i < sc->sp.n_drt; i++) {
		const struct ssc_drt_copy *d = &sc->sp.drt[i];

		for (s = 0; s < 2; s++)
			if (!sc->dev[d->member] || d->slot[s] % sc->lbs ||
			    d->slot[s] + SSC_DRT_SLOT >
			    bdev_nr_bytes(sc->dev[d->member]->bdev)) {
				ti->error = "a table slot is not aligned or not inside its member";
				return -EINVAL;
			}
	}
	ti->error = "out of memory";
	sc->n_pc = (u32)ssc_write_plan_max(&sc->sp, WRITE_MAX);
	sc->pc = kvcalloc(sc->n_pc, sizeof(*sc->pc), GFP_KERNEL_ACCOUNT);
	sc->wbuf = __vmalloc(WRITE_MAX, GFP_KERNEL_ACCOUNT);
	/* written as DM_IO_VMA, as @wbuf: vmalloc'ed like it (review M2) */
	sc->slot = __vmalloc(SSC_DRT_SLOT, GFP_KERNEL_ACCOUNT);
	if (!sc->pc || !sc->wbuf || !sc->slot)
		return -ENOMEM;
	if (sc->sp.n_drt) {
		ret = ssc_drt_init(&sc->drt, &sc->sp);
		if (ret) {
			ti->error = "the dirty region table state";
			return ret;
		}
	}
	ret = dm_set_target_max_io_len(ti, WRITE_MAX >> SECTOR_SHIFT);
	if (ret) {
		ti->error = "the largest request";
		return ret;
	}
	/* the setup wrote the clean table; nothing is marked (FR-040) */
	sc->released = true;
	return 0;
}

static int sspaces_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
	struct sspaces_c *sc;
	unsigned int i, lbs_max = SECTOR_SIZE;
	int ret;

	sc = kzalloc(sizeof(*sc), GFP_KERNEL_ACCOUNT);
	if (!sc) {
		ti->error = "out of memory";
		return -ENOMEM;
	}
	mutex_init(&sc->lock);
	INIT_DELAYED_WORK(&sc->idle, sspaces_idle_fn);
	kref_init(&sc->ref);
	INIT_LIST_HEAD(&sc->list);
	atomic_set(&sc->n_views, 0);
	ret = ssc_parse(&sc->sp, argc, argv, sc->err, sizeof(sc->err));
	if (ret) {
		ti->error = keep_error(sc->err);	/* sc is freed now */
		kfree(sc);
		return ret;
	}
	/* a writable table must be version 2 (FR-062) */
	sc->rw = dm_table_get_mode(ti->table) & BLK_OPEN_WRITE;
	if (sc->rw && sc->sp.version != SSC_TABLE_VERSION_RW) {
		ti->error = "a version 1 table must be loaded read-only";
		ret = -EINVAL;
		goto bad;
	}
	if (ti->len != sc->sp.size >> SECTOR_SHIFT) {
		ti->error = "the target length is not the space's size";
		ret = -EINVAL;
		goto bad;
	}
	/* the members, read-only; "-" is a missing member */
	for (i = 0; i < sc->sp.n_members; i++) {
		const char *path = argv[(sc->sp.version == SSC_TABLE_VERSION_RW ?
					 MEMBER_ARG0_RW : MEMBER_ARG0) + i];

		if (!strcmp(path, "-"))
			continue;
		ret = dm_get_device(ti, path, sc->rw ?
				    BLK_OPEN_READ | BLK_OPEN_WRITE :
				    BLK_OPEN_READ, &sc->dev[i]);
		if (ret) {
			ti->error = "cannot open a member device";
			goto bad;
		}
		lbs_max = max(lbs_max,
			      bdev_logical_block_size(sc->dev[i]->bdev));
	}
	ret = -ENOMEM;
	ti->error = "out of memory";
	if (ssc_scratch_init(&sc->scr, &sc->sp))
		goto bad;
	/* the longest member read: a row of pieces, plus alignment */
	sc->bounce_len = (size_t)sc->sp.columns * sc->sp.interleave +
			 2 * (size_t)lbs_max;
	sc->bounce = __vmalloc(sc->bounce_len, GFP_KERNEL_ACCOUNT);
	sc->client = dm_io_client_create();
	/* unbound: no CPU affinity needed; newer kernels require the choice */
	sc->wq = alloc_workqueue("kdmsspacesd", WQ_MEM_RECLAIM | WQ_UNBOUND, 1);
	if (!sc->bounce || IS_ERR(sc->client) || !sc->wq) {
		if (IS_ERR(sc->client))
			sc->client = NULL;
		goto bad;
	}
	/*
	 * version 2: writes are whole sectors of the pool's logical sector
	 * size (FR-019), which no member's logical block may exceed
	 */
	if (sc->sp.version == SSC_TABLE_VERSION_RW && sc->sp.lss < lbs_max) {
		ti->error = "the pool's logical sector is smaller than a member's logical block";
		ret = -EINVAL;
		goto bad;
	}
	sc->lbs = sc->sp.version == SSC_TABLE_VERSION_RW ? sc->sp.lss : lbs_max;
	if (sc->rw) {
		ret = rw_setup(ti, sc);
		if (ret)
			goto bad;
	}
	/* version 2: listed by its instance id, which must be unique */
	if (sc->sp.version == SSC_TABLE_VERSION_RW) {
		struct sspaces_c *o;

		mutex_lock(&instances_lock);
		list_for_each_entry(o, &instances, list)
			if (!memcmp(o->sp.id, sc->sp.id, SSC_ID_LEN)) {
				mutex_unlock(&instances_lock);
				ti->error = "an instance with this id is loaded already";
				ret = -EEXIST;
				goto bad;
			}
		sc->live = true;
		list_add(&sc->list, &instances);
		mutex_unlock(&instances_lock);
	}
	ti->private = sc;
	ti->per_io_data_size = sizeof(struct sspaces_work);
	ti->num_flush_bios = sc->rw ? 1 : 0;
	ti->num_discard_bios = 0;
	ti->num_write_zeroes_bios = 0;
	return 0;
bad:
	sspaces_free_c(ti, sc);
	return ret;
}

static void sspaces_dtr(struct dm_target *ti)
{
	struct sspaces_c *sc = ti->private;

	if (sc->rw) {
		cancel_delayed_work_sync(&sc->idle);
		flush_workqueue(sc->wq);
		clean_release(sc);
	}
	/* views now fail every read and touch no member (FR-085) */
	mutex_lock(&instances_lock);
	if (!list_empty(&sc->list))
		list_del_init(&sc->list);
	mutex_unlock(&instances_lock);
	mutex_lock(&sc->lock);
	sc->live = false;
	mutex_unlock(&sc->lock);
	put_members(ti, sc);
	kref_put(&sc->ref, inst_release);
}

/* no idle clear while suspended */
static void sspaces_presuspend(struct dm_target *ti)
{
	struct sspaces_c *sc = ti->private;

	if (sc->rw)
		cancel_delayed_work_sync(&sc->idle);
}

/*
 * suspended, every request done: the clean release (FR-034), so a table
 * swap or the removal leaves a clean table and nothing is marked after a
 * resume
 */
static void sspaces_postsuspend(struct dm_target *ti)
{
	struct sspaces_c *sc = ti->private;

	if (sc->rw) {
		flush_workqueue(sc->wq);
		cancel_delayed_work_sync(&sc->idle);
		clean_release(sc);
	}
}

/* writes in whole logical sectors of the pool (FR-019) */
static void sspaces_io_hints(struct dm_target *ti, struct queue_limits *limits)
{
	struct sspaces_c *sc = ti->private;

	limits->logical_block_size = max(limits->logical_block_size, sc->lbs);
	limits->physical_block_size = max(limits->physical_block_size,
					  limits->logical_block_size);
	limits->io_min = max(limits->io_min, limits->logical_block_size);
}

static void sspaces_status(struct dm_target *ti, status_type_t type,
			   unsigned int status_flags, char *result,
			   unsigned int maxlen)
{
	struct sspaces_c *sc = ti->private;
	unsigned int sz = 0, i;

	switch (type) {
	case STATUSTYPE_INFO:
		DMEMIT("%u %u %u", sc->sp.n_members, sc->sp.n_ext,
		       sc->sp.n_ov);
		/* spec 005: the mode, the marked groups, a failure (FR-037) */
		if (sc->rw) {
			unsigned int marked = 0;

			for (i = 0; sc->drt.grp && i < sc->drt.n_groups; i++)
				marked += sc->drt.grp[i].marked;
			DMEMIT(" rw %u %s views %d suspect %u", marked,
			       sc->failed ? "failed" : "ok",
			       atomic_read(&sc->n_views),
			       ssc_drt_n_suspect(&sc->drt));
		}
		break;
	case STATUSTYPE_TABLE:
		/* the layout and the members; the extents follow in the table */
		DMEMIT("%u %u %u %u %u %llu %llu %llu %u",
		       sc->sp.version, sc->sp.res, sc->sp.columns,
		       sc->sp.redundancy, sc->sp.copies,
		       (unsigned long long)sc->sp.interleave,
		       (unsigned long long)sc->sp.group_bytes,
		       (unsigned long long)sc->sp.size, sc->sp.thin);
		if (sc->sp.version == SSC_TABLE_VERSION_RW)
			DMEMIT(" %u %*phN", sc->sp.lss, SSC_ID_LEN, sc->sp.id);
		DMEMIT(" %u", sc->sp.n_members);
		for (i = 0; i < sc->sp.n_members; i++)
			DMEMIT(" %s", sc->dev[i] ? sc->dev[i]->name : "-");
		DMEMIT(" ...");
		break;
	case STATUSTYPE_IMA:
		*result = '\0';
		break;
	}
}

static int sspaces_iterate_devices(struct dm_target *ti,
				   iterate_devices_callout_fn fn, void *data)
{
	struct sspaces_c *sc = ti->private;
	unsigned int i;
	int ret;

	for (i = 0; i < sc->sp.n_members; i++) {
		if (!sc->dev[i])
			continue;
		ret = fn(ti, sc->dev[i], 0,
			 bdev_nr_sectors(sc->dev[i]->bdev), data);
		if (ret)
			return ret;
	}
	return 0;
}

static struct target_type sspaces_target = {
	.name = "sspaces",
	.version = {2, 0, 0},
	.module = THIS_MODULE,
	.ctr = sspaces_ctr,
	.dtr = sspaces_dtr,
	.map = sspaces_map,
	.presuspend = sspaces_presuspend,
	.postsuspend = sspaces_postsuspend,
	.status = sspaces_status,
	.iterate_devices = sspaces_iterate_devices,
	.io_hints = sspaces_io_hints,
};

/* --- the per-copy views: target sspaces-copy (FR-080 to FR-088) --- */

static int copy_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
	struct sspaces_c *sc = NULL, *o;
	struct sspaces_view *v;
	u8 id[SSC_ID_LEN];
	char err[128];
	u32 copy;

	if (ssc_parse_copy(argc, argv, id, &copy, err, sizeof(err))) {
		ti->error = keep_error(err);
		return -EINVAL;
	}
	/* FR-081: a view is never writable */
	if (dm_table_get_mode(ti->table) & BLK_OPEN_WRITE) {
		ti->error = "a copy view must be loaded read-only";
		return -EINVAL;
	}
	mutex_lock(&instances_lock);
	/* FR-081: a live read-write instance (a writable table) only */
	list_for_each_entry(o, &instances, list)
		if (o->live && o->rw && !memcmp(o->sp.id, id, SSC_ID_LEN)) {
			sc = o;
			break;
		}
	if (!sc) {
		mutex_unlock(&instances_lock);
		ti->error = "no live read-write instance has this id";
		return -ENODEV;
	}
	if (sc->sp.res != SSC_MIRROR || copy >= sc->sp.copies ||
	    ti->len != sc->sp.size >> SECTOR_SHIFT) {
		mutex_unlock(&instances_lock);
		ti->error = "not a mirror, no such copy, or not the space's size";
		return -EINVAL;
	}
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v) {
		mutex_unlock(&instances_lock);
		ti->error = "out of memory";
		return -ENOMEM;
	}
	kref_get(&sc->ref);
	atomic_inc(&sc->n_views);
	mutex_unlock(&instances_lock);
	v->sc = sc;
	v->copy = copy;
	ti->private = v;
	ti->per_io_data_size = sizeof(struct sspaces_work);
	ti->num_flush_bios = 0;
	ti->num_discard_bios = 0;
	ti->num_write_zeroes_bios = 0;
	return 0;
}

static void copy_dtr(struct dm_target *ti)
{
	struct sspaces_view *v = ti->private;

	atomic_dec(&v->sc->n_views);
	kref_put(&v->sc->ref, inst_release);
	kfree(v);
}

/* reads only, on the instance's worker (FR-081, FR-082) */
static int copy_map(struct dm_target *ti, struct bio *bio)
{
	struct sspaces_view *v = ti->private;
	struct sspaces_work *w;

	if (bio_op(bio) != REQ_OP_READ)
		return DM_MAPIO_KILL;
	bio->bi_iter.bi_sector = dm_target_offset(ti, bio->bi_iter.bi_sector);
	w = dm_per_bio_data(bio, sizeof(*w));
	INIT_WORK(&w->work, sspaces_work_fn);
	w->sc = v->sc;
	w->view = v;
	w->bio = bio;
	queue_work(v->sc->wq, &w->work);
	return DM_MAPIO_SUBMITTED;
}

/* the instance's logical block size (FR-080) */
static void copy_io_hints(struct dm_target *ti, struct queue_limits *limits)
{
	struct sspaces_view *v = ti->private;

	limits->logical_block_size = max(limits->logical_block_size,
					 v->sc->lbs);
	limits->physical_block_size = max(limits->physical_block_size,
					  limits->logical_block_size);
	limits->io_min = max(limits->io_min, limits->logical_block_size);
}

/* FR-088: the instance id, the copy, live or not, the reads refused */
static void copy_status(struct dm_target *ti, status_type_t type,
			unsigned int status_flags, char *result,
			unsigned int maxlen)
{
	struct sspaces_view *v = ti->private;
	unsigned int sz = 0;

	switch (type) {
	case STATUSTYPE_INFO:
		DMEMIT("%*phN %u %s %d", SSC_ID_LEN, v->sc->sp.id, v->copy,
		       READ_ONCE(v->sc->live) ? "live" : "gone",
		       atomic_read(&v->refused));
		break;
	case STATUSTYPE_TABLE:
		DMEMIT("1 %*phN %u", SSC_ID_LEN, v->sc->sp.id, v->copy);
		break;
	case STATUSTYPE_IMA:
		*result = '\0';
		break;
	}
}

/* a view has no members of its own: it reads through its instance */
static int copy_iterate_devices(struct dm_target *ti,
				iterate_devices_callout_fn fn, void *data)
{
	return 0;
}

static struct target_type sspaces_copy_target = {
	.name = "sspaces-copy",
	.version = {2, 0, 0},
	.module = THIS_MODULE,
	.ctr = copy_ctr,
	.dtr = copy_dtr,
	.map = copy_map,
	.status = copy_status,
	.iterate_devices = copy_iterate_devices,
	.io_hints = copy_io_hints,
};

static int __init dm_sspaces_init(void)
{
	int ret = dm_register_target(&sspaces_target);

	if (ret)
		return ret;
	ret = dm_register_target(&sspaces_copy_target);
	if (ret)
		dm_unregister_target(&sspaces_target);
	return ret;
}

static void __exit dm_sspaces_exit(void)
{
	dm_unregister_target(&sspaces_copy_target);
	dm_unregister_target(&sspaces_target);
}

module_init(dm_sspaces_init);
module_exit(dm_sspaces_exit);

MODULE_DESCRIPTION(DM_NAME " target for Storage Spaces virtual disks");
MODULE_LICENSE("GPL");
MODULE_VERSION("2.0.0-beta1");
