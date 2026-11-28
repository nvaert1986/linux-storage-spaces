// SPDX-License-Identifier: GPL-2.0-only
/*
 * dm-sspaces - a read-only device-mapper target for Microsoft Storage
 * Spaces virtual disks (spec 003).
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
 * There is no write path: writes are killed, and the table must be
 * loaded read-only.
 *
 * Table: see sspaces_core.h and the manual page of sspaces-setup.
 */
#include <linux/atomic.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/device-mapper.h>
#include <linux/dm-io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include "sspaces_core.h"

#define DM_MSG_PREFIX	"sspaces"
#define MEMBER_ARG0	10	/* the member paths follow 10 layout fields */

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
 */
struct sspaces_c {
	struct ssc_space sp;
	struct dm_dev *dev[SSC_MAX_MEMBERS];
	struct dm_io_client *client;
	struct workqueue_struct *wq;
	struct mutex lock;	/* one read at a time: @scr and @bounce */
	struct ssc_scratch scr;
	u8 *bounce;
	size_t bounce_len;
	char err[128];
};

struct sspaces_work {
	struct work_struct work;
	struct sspaces_c *sc;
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
	bio_endio(bio);
	kfree(w);
}

static int sspaces_map(struct dm_target *ti, struct bio *bio)
{
	struct sspaces_c *sc = ti->private;
	struct sspaces_work *w;

	/* read-only: no write path at all (spec 003 SC-002) */
	if (bio_op(bio) != REQ_OP_READ)
		return DM_MAPIO_KILL;
	bio->bi_iter.bi_sector = dm_target_offset(ti, bio->bi_iter.bi_sector);
	w = kmalloc(sizeof(*w), GFP_NOIO);
	if (!w)
		return DM_MAPIO_REQUEUE;
	INIT_WORK(&w->work, sspaces_work_fn);
	w->sc = sc;
	w->bio = bio;
	queue_work(sc->wq, &w->work);
	return DM_MAPIO_SUBMITTED;
}

static void sspaces_free_c(struct dm_target *ti, struct sspaces_c *sc)
{
	unsigned int i;

	if (sc->wq)
		destroy_workqueue(sc->wq);
	if (sc->client)
		dm_io_client_destroy(sc->client);
	for (i = 0; i < SSC_MAX_MEMBERS; i++)
		if (sc->dev[i])
			dm_put_device(ti, sc->dev[i]);
	ssc_scratch_free(&sc->scr);
	vfree(sc->bounce);
	ssc_free(&sc->sp);
	kfree(sc);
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

static int sspaces_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
	struct sspaces_c *sc;
	unsigned int i, lbs_max = SECTOR_SIZE;
	int ret;

	if (dm_table_get_mode(ti->table) & BLK_OPEN_WRITE) {
		ti->error = "the table must be loaded read-only";
		return -EINVAL;
	}
	sc = kzalloc(sizeof(*sc), GFP_KERNEL_ACCOUNT);
	if (!sc) {
		ti->error = "out of memory";
		return -ENOMEM;
	}
	mutex_init(&sc->lock);
	ret = ssc_parse(&sc->sp, argc, argv, sc->err, sizeof(sc->err));
	if (ret) {
		ti->error = keep_error(sc->err);	/* sc is freed now */
		kfree(sc);
		return ret;
	}
	if (ti->len != sc->sp.size >> SECTOR_SHIFT) {
		ti->error = "the target length is not the space's size";
		ret = -EINVAL;
		goto bad;
	}
	/* the members, read-only; "-" is a missing member */
	for (i = 0; i < sc->sp.n_members; i++) {
		const char *path = argv[MEMBER_ARG0 + i];

		if (!strcmp(path, "-"))
			continue;
		ret = dm_get_device(ti, path, BLK_OPEN_READ, &sc->dev[i]);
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
	ti->private = sc;
	ti->num_flush_bios = 0;
	ti->num_discard_bios = 0;
	ti->num_write_zeroes_bios = 0;
	return 0;
bad:
	sspaces_free_c(ti, sc);
	return ret;
}

static void sspaces_dtr(struct dm_target *ti)
{
	sspaces_free_c(ti, ti->private);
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
		break;
	case STATUSTYPE_TABLE:
		/* the layout and the members; the extents follow in the table */
		DMEMIT("%u %u %u %u %u %llu %llu %llu %u %u",
		       SSC_TABLE_VERSION, sc->sp.res, sc->sp.columns,
		       sc->sp.redundancy, sc->sp.copies,
		       (unsigned long long)sc->sp.interleave,
		       (unsigned long long)sc->sp.group_bytes,
		       (unsigned long long)sc->sp.size, sc->sp.thin,
		       sc->sp.n_members);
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
	.version = {1, 0, 0},
	.module = THIS_MODULE,
	.ctr = sspaces_ctr,
	.dtr = sspaces_dtr,
	.map = sspaces_map,
	.status = sspaces_status,
	.iterate_devices = sspaces_iterate_devices,
};

static int __init dm_sspaces_init(void)
{
	return dm_register_target(&sspaces_target);
}

static void __exit dm_sspaces_exit(void)
{
	dm_unregister_target(&sspaces_target);
}

module_init(dm_sspaces_init);
module_exit(dm_sspaces_exit);

MODULE_DESCRIPTION(DM_NAME " read-only target for Storage Spaces virtual disks");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0.0");
