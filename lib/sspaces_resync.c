// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_resync.c - bring a mirror's copies in step before writes are
 * accepted (spec 005, FR-034, FR-040, FR-040a, clarification 12): copy 0
 * over every other copy of the marked groups (the union of the valid
 * slots), or of every existing group when a slot is torn or invalid, or,
 * on request, of every group after a table marking them all; then a
 * flush of every member that holds the space or its table, and only then
 * the clean table, slot A on every copy durable, then slot B durable.
 */
#include <stdlib.h>
#include "sspaces_int.h"
#include "sspaces_core.h"

#define CHUNK	BIT(20)

struct rs {
	const struct sspaces_pool *p;
	const struct sspaces_space *s;
	const struct sspaces_rw_verdict *v;
	struct ss_dev *dev;		/* read-write, by member index */
	u8 *used;			/* members holding the space or table */
	u8 *a, *b;
	struct ss_resync_report *rep;
	void (*progress)(void *ctx, u64 done, u64 total);
	void *ctx;
	u64 done, total;
	u32 source;			/* the copy the others take (FR-044) */
};

static u64 ext_off(const struct sspaces_pool *p, const struct sspaces_extent *e)
{
	const struct sspaces_member *m = &p->members[p->drives[e->drive].member];

	return m->part_start + SS_DATA_AREA + e->dunit * SSPACES_UNIT;
}

/* the source copy of group @vunit over its other copies, chunk by chunk */
static int sync_group(struct rs *r, u64 vunit, struct sspaces_err *err)
{
	const struct sspaces_space *s = r->s;
	const struct sspaces_extent *e0 = NULL;
	unsigned int i;
	u64 off;
	int ret;

	for (i = 0; i < s->n_extents; i++)
		if (s->extents[i].vunit == vunit &&
		    s->extents[i].copy == r->source) {
			e0 = &s->extents[i];
			break;
		}
	if (!e0)
		return ss_fail(err, -EIO, "space %s: group unit %llu has no copy %u",
			       s->name, (unsigned long long)vunit, r->source);
	for (off = 0; off < s->col_extent; off += CHUNK) {
		size_t n = s->col_extent - off < CHUNK ?
			   (size_t)(s->col_extent - off) : CHUNK;
		int m0 = r->p->drives[e0->drive].member;

		ret = ss_dev_read(&r->dev[m0], ext_off(r->p, e0) + off, r->a, n,
				  err);
		if (ret)
			return ret;
		for (i = 0; i < s->n_extents; i++) {
			const struct sspaces_extent *e = &s->extents[i];
			int m = r->p->drives[e->drive].member;

			if (e->vunit != vunit || e->copy == r->source)
				continue;
			ret = ss_dev_read(&r->dev[m], ext_off(r->p, e) + off,
					  r->b, n, err);
			if (ret)
				return ret;
			if (!memcmp(r->a, r->b, n))
				continue;
			ret = ss_dev_write(&r->dev[m], ext_off(r->p, e) + off,
					   r->a, n, 0, err);
			if (ret)
				return ret;
			r->rep->ranges++;
			r->rep->bytes += n;
			if (e->copy < SSPACES_MAX_COPIES) {
				r->rep->ranges_copy[e->copy]++;
				r->rep->bytes_copy[e->copy] += n;
			}
		}
		r->done += n;
		if (r->progress)
			r->progress(r->ctx, r->done, r->total);
	}
	r->rep->groups++;
	return 0;
}

/*
 * a flush to every member that holds an extent of the space or a copy of
 * its table (FR-033, FR-040): also the members this resync did not write,
 * as the copies may be equal only in volatile caches (a crash of an
 * earlier writer); the clean table may follow only then
 */
static int flush_used(struct rs *r, struct sspaces_err *err)
{
	unsigned int i;
	int ret;

	for (i = 0; i < r->p->n_members; i++) {
		if (!r->used[i])
			continue;
		ret = ss_dev_flush(&r->dev[i], err);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * one table, slot A on every copy with FUA, then slot B on every copy
 * (FR-030, FR-034, FR-035): the bytes after the entries as found in a
 * valid slot, zeros in a torn or invalid one
 */
static int write_table(struct rs *r, const u64 *e, u32 n,
		       struct sspaces_err *err)
{
	const struct sspaces_drt *d = &r->v->drt;
	unsigned int slot, i;
	int ret;

	for (slot = 0; slot < 2; slot++)
		for (i = slot; i < d->n_slots; i += 2) {
			const struct sspaces_drt_slot *t = &d->slots[i];

			if (t->member < 0)
				return ss_fail(err, -EIO, "a table copy is missing");
			ret = ssc_drt_build(r->a, e, n,
					    t->why == SSPACES_DRT_VALID ?
					    t->kept : NULL);
			if (!ret)
				ret = ss_dev_write(&r->dev[t->member], t->off,
						   r->a, SSC_DRT_SLOT,
						   SS_DEV_FUA, err);
			if (ret)
				return ret;
		}
	return 0;
}

/**
 * ss_resync() - bring the copies of a granted mirror in step
 * @set: the scan result
 * @pool: index of the pool
 * @space: index of the mirror
 * @v: its verdict from sspaces_rw_check() (granted)
 * @dev: the members opened read-write, by member index
 * @compare: also compare every group with the source copy (FR-044)
 * @source: the source copy of the resync and the comparison: 0 unless
 *	the administrator named another with --source-copy (FR-044)
 * @progress: called after every chunk, or NULL
 * @ctx: passed to @progress
 * @rep: what ran and why
 * @err: error
 *
 * Nothing is written when the table is clean and @compare is false.
 *
 * Return: 0, or a negative errno: the table is then left as it is (marks
 * or the torn slot cover what may differ, NFR-001).
 */
int ss_resync(const struct sspaces_set *set, unsigned int pool,
	      unsigned int space, const struct sspaces_rw_verdict *v,
	      struct ss_dev *dev, bool compare, u32 source,
	      void (*progress)(void *ctx, u64 done, u64 total), void *ctx,
	      struct ss_resync_report *rep, struct sspaces_err *err)
{
	struct rs r = { 0 };
	u64 *all = NULL;
	unsigned int i, n_all = 0;
	int ret = 0;

	memset(rep, 0, sizeof(*rep));
	if (pool >= set->n_pools || !v->granted)
		return ss_fail(err, -EINVAL, "resync without a read-write grant");
	r.p = &set->pools[pool];
	r.s = &r.p->spaces[space];
	if (r.s->resiliency != SSPACES_MIRROR || v->table < 0)
		return 0;	/* a simple space has nothing to bring in step */
	if (source >= r.s->copies)
		return ss_fail(err, -EINVAL, "space %s has no copy %u",
			       r.s->name, source);
	r.source = source;
	rep->source = source;
	r.v = v;
	r.dev = dev;
	r.rep = rep;
	r.progress = progress;
	r.ctx = ctx;
	r.used = calloc(r.p->n_members + 1, 1);
	r.a = malloc(CHUNK);
	r.b = malloc(CHUNK);
	all = calloc(r.s->n_groups + 2, sizeof(*all));
	if (!r.used || !r.a || !r.b || !all) {
		ret = ss_fail(err, -ENOMEM, "out of memory");
		goto out;
	}
	for (i = 0; i < r.s->n_extents; i++)
		r.used[r.p->drives[r.s->extents[i].drive].member] = 1;
	for (i = 0; i < v->drt.n_slots; i++)
		if (v->drt.slots[i].member >= 0)
			r.used[v->drt.slots[i].member] = 1;
	for (i = 0; i < r.s->n_extents; i++)
		if (!n_all || all[n_all - 1] != r.s->extents[i].vunit)
			all[n_all++] = r.s->extents[i].vunit;
	if (v->table_state == SSPACES_TABLE_TORN) {
		rep->why = SS_RESYNC_FULL;
		r.total = (u64)n_all * r.s->col_extent;
		for (i = 0; !ret && i < n_all; i++)
			ret = sync_group(&r, all[i], err);
	} else if (v->table_state == SSPACES_TABLE_MARKS) {
		rep->why = SS_RESYNC_MARKS;
		r.total = (u64)v->drt.n_union * r.s->col_extent;
		for (i = 0; !ret && i < v->drt.n_union; i++)
			ret = sync_group(&r, v->drt.uni[i], err);
	}
	if (!ret && rep->why)
		ret = flush_used(&r, err);
	if (!ret && rep->why)
		ret = write_table(&r, NULL, 0, err);
	if (ret || !compare)
		goto out;
	/* OQ-10: every group marked first, then compared and repaired */
	rep->compared = 1;
	if (n_all == 1)
		all[n_all++] = all[0];	/* FR-031: one group repeated */
	ret = write_table(&r, all, n_all, err);
	if (n_all == 2 && all[0] == all[1])
		n_all = 1;
	r.done = 0;
	r.total = (u64)n_all * r.s->col_extent;
	for (i = 0; !ret && i < n_all; i++)
		ret = sync_group(&r, all[i], err);
	if (!ret)
		ret = flush_used(&r, err);
	if (!ret)
		ret = write_table(&r, NULL, 0, err);
out:
	free(r.used);
	free(r.a);
	free(r.b);
	free(all);
	return ret;
}
