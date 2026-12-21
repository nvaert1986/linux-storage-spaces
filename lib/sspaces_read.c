// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_read.c - read a space of a scanned pool as Windows presents it
 * (spec 002): everything that reads metadata (the space's store, a
 * mirror's dirty region table, a parity space's cache or journal) is done
 * here when a space is opened; the reads themselves go through the read
 * engine shared with the kernel target (dm/sspaces_core.c, spec 003),
 * given the space as a validated table: placement, every present mirror
 * copy compared, parity rows checked against P and Q and rebuilt, and the
 * overlay of newer writes, flattened here into non-overlapping segments
 * with their physical source copies.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sspaces_int.h"
#include "sspaces_core.h"

/**
 * struct sspaces_reader - an open space
 * @set: the scan result it belongs to
 * @p: its pool
 * @s: the space
 * @aux: parity: a reader of its journal or cache space
 * @ov: parity: the newer bytes from @aux, as loaded
 * @stale: extents of the space that are not in step (read as missing)
 * @core: the space as a table for the read engine
 * @scr: the engine's buffers
 * @core_ok: @core and @scr are set up
 * @copy: -1, or the one mirror copy this reader reads
 * @mem: a buffer read as the space instead (fuzzing: ss_reader_mem())
 * @memlen: its length
 */
struct sspaces_reader {
	const struct sspaces_set *set;
	const struct sspaces_pool *p;
	const struct sspaces_space *s;
	struct sspaces_reader *aux;
	struct ss_overlay ov;
	struct ss_stale stale;
	struct ssc_space core;
	struct ssc_scratch scr;
	bool core_ok;
	int copy;
	const u8 *mem;
	u64 memlen;
};

/**
 * ss_reader_mem() - a reader that reads a buffer as a space (fuzzing the
 *	journal and cache parsers)
 * @buf: the bytes
 * @len: their length
 *
 * Return: the reader (close it with sspaces_space_close()), or NULL.
 */
struct sspaces_reader *ss_reader_mem(const u8 *buf, u64 len)
{
	struct sspaces_reader *r = calloc(1, sizeof(*r));

	if (r) {
		r->mem = buf;
		r->memlen = len;
	}
	return r;
}

/* is a drive there to be read: present and not stale (spec 001) */
static bool drive_ok(const struct sspaces_pool *p, unsigned int drive)
{
	int m = p->drives[drive].member;

	return m >= 0 && !p->members[m].db_old;
}

/* can this extent be read: its drive is there and it is in step */
static bool ext_ok(const struct sspaces_pool *p, const struct ss_stale *st,
		   const struct sspaces_extent *e)
{
	return drive_ok(p, e->drive) && !(st && ss_stale_has(st, e));
}

static int check_open(const struct sspaces_set *set,
		      const struct sspaces_pool *p,
		      const struct sspaces_space *s,
		      const struct ss_stale *st, struct sspaces_err *err)
{
	bool degraded = false;
	unsigned int i;

	if (s->health == SSPACES_FAILED)
		return ss_fail(err, -EIO, "space %s: %s", s->name,
			       ss_copies_ok_tree(p, s) ?
			       "more drives missing than it tolerates" :
			       "an extent group has fewer copies than the space, more than twice as many, or one twice (G1)");
	if (s->resiliency == SSPACES_PARITY &&
	    (s->interleave % 512 || s->columns - s->redundancy > 15))
		return ss_fail(err, -EOPNOTSUPP,
			       "space %s: parity layout outside the facts",
			       s->name);
	for (i = 0; i < s->n_extents; i++) {
		const struct sspaces_extent *e = &s->extents[i];
		const struct sspaces_member *m;
		const struct ss_dev *d;

		if (!ext_ok(p, st, e))
			degraded = true;
		if (!drive_ok(p, e->drive))
			continue;
		m = &p->members[p->drives[e->drive].member];
		d = &((const struct ss_dev *)set->devs)[m->dev];
		/* the whole extent inside the partition and the device */
		if (m->part_size < SS_DATA_AREA ||
		    e->dunit > (m->part_size - SS_DATA_AREA) / SSPACES_UNIT ||
		    m->part_size - SS_DATA_AREA - e->dunit * SSPACES_UNIT <
		    s->col_extent || m->part_start > d->size ||
		    d->size - m->part_start < m->part_size)
			return ss_fail(err, -EINVAL,
				       "space %s: an extent lies past the end of %s",
				       s->name, m->path);
	}
	/*
	 * With the space's store read (F-MAP-014), extents not in step are
	 * known and read as missing. Without it (pools before Server 2025):
	 * a degraded space is read only when every member it reads from holds
	 * a database copy, whose sequence shows it is current.
	 */
	for (i = 0; degraded && !st->used && i < s->n_extents; i++) {
		const struct sspaces_extent *e = &s->extents[i];

		if (drive_ok(p, e->drive) &&
		    !p->members[p->drives[e->drive].member].has_db)
			return ss_fail(err, -EOPNOTSUPP,
				       "space %s: degraded, and %s holds no database copy to show it is current (Q-006)",
				       s->name,
				       p->members[p->drives[e->drive].member].path);
	}
	return 0;
}

/**
 * sspaces_space_open() - open a space for reading
 * @set: a scan result (its devices stay open until sspaces_free())
 * @pool: index of the pool in @set
 * @space: index of the space in the pool
 * @flags: 0, SSPACES_OPEN_INTERNAL, SSPACES_OPEN_CHECK
 * @out: the reader; close it with sspaces_space_close()
 * @err: error
 *
 * Return: 0; -EIO for a space that cannot be read with its drives;
 * -EOPNOTSUPP for one outside the facts; -EINVAL; -ENOMEM.
 */
static int open_space(const struct sspaces_set *set, unsigned int pool,
		      unsigned int space, unsigned int flags, bool internal,
		      int copy, struct sspaces_reader **out,
		      struct sspaces_err *err);

int sspaces_space_open(const struct sspaces_set *set, unsigned int pool,
		       unsigned int space, unsigned int flags,
		       struct sspaces_reader **out, struct sspaces_err *err)
{
	return open_space(set, pool, space, flags,
			  flags & SSPACES_OPEN_INTERNAL, -1, out, err);
}

/**
 * sspaces_space_open2() - open a space with options (a per-copy view)
 * @set: a scan result
 * @pool: index of the pool
 * @space: index of the space
 * @o: options
 * @out: the reader
 * @err: error
 *
 * Return: as sspaces_space_open(); -EINVAL for a copy of a space that is
 * not a mirror, or a copy number no extent has.
 */
int sspaces_space_open2(const struct sspaces_set *set, unsigned int pool,
			unsigned int space, const struct sspaces_open_opts *o,
			struct sspaces_reader **out, struct sspaces_err *err)
{
	unsigned int flags = o->flags;

	/* a per-copy view compares nothing: dirty regions do not refuse it */
	if (o->copy >= 0)
		flags |= SSPACES_OPEN_CHECK;
	return open_space(set, pool, space, flags,
			  flags & SSPACES_OPEN_INTERNAL, o->copy, out, err);
}

/* the journal (kind 3) or cache (kind 11) of parity space @space */
static int open_overlay(struct sspaces_reader *r, unsigned int pool,
			unsigned int space, unsigned int flags,
			struct sspaces_err *err)
{
	const struct sspaces_pool *p = r->p;
	int found = -1, kind = 0, ret;
	unsigned int i;

	for (i = 0; i < p->n_spaces; i++) {
		const struct sspaces_space *c = &p->spaces[i];

		if (c->parent != (int)space || (c->kind != 3 && c->kind != 11))
			continue;
		if (found >= 0)
			return ss_fail(err, -EOPNOTSUPP,
				       "space %s: more than one journal or cache",
				       r->s->name);
		found = (int)i;
		kind = (int)c->kind;
	}
	/* F-MAP-006: the columns alone do not hold the newest writes */
	if (found < 0)
		return ss_fail(err, -EOPNOTSUPP,
			       "space %s: parity space without a journal or cache",
			       r->s->name);
	/*
	 * review S9: the overlay is read with the simple and mirror placement;
	 * a journal or cache with parity is outside the facts (F-DB-006)
	 */
	if (p->spaces[found].resiliency == SSPACES_PARITY)
		return ss_fail(err, -EOPNOTSUPP,
			       "space %s: its journal or cache has parity resiliency (not supported)",
			       r->s->name);
	ret = open_space(r->set, pool, (unsigned int)found, flags, true, -1,
			 &r->aux, err);
	if (ret)
		return ret;
	if (kind == 3)
		return ss_journal_load(r->aux, r->s, &r->ov, err);
	return ss_cache_load(r->aux, r->s, &r->ov, err);
}

#define DRT_MAX		0x3FD
#define DRT_TAIL	(8 * 1024)

/* one slot of the table at @off of reader @d: 0 when it was read */
static int drt_slot(struct sspaces_reader *d, u64 off, struct ss_drt_slot *o,
		    struct sspaces_err *err)
{
	u8 *t = malloc(0x18 + 8 * DRT_MAX);
	u32 crc, i;
	int ret;

	memset(o, 0, sizeof(*o));
	if (!t)
		return ss_fail(err, -ENOMEM, "out of memory");
	ret = sspaces_read(d, off, t, 0x18, err);
	if (ret)
		goto out;
	o->count = get_le32(t + 0x10);
	if (memcmp(t, "SPACEDRT", 8) || o->count > DRT_MAX)
		goto out;	/* read, not valid */
	ret = sspaces_read(d, off + 0x18, t + 0x18, 8 * o->count, err);
	if (ret)
		goto out;
	crc = get_le32(t + 0x14);
	memset(t + 0x14, 0, 4);
	o->valid = sspaces_crc32(0, t, 0x18 + 8 * o->count) == crc;
	for (i = 0; i < o->count && i < SS_DRT_SHOWN; i++)
		o->groups[i] = get_le64(t + 0x18 + 8 * i);
out:
	free(t);
	return ret;
}

/**
 * ss_drt_read_copy() - both slots of one copy of a dirty region table
 * @set: the scanned set
 * @pool: the pool
 * @table: the table space (kind 6, or kind 3 of a mirror)
 * @copy: the copy of the table space, read alone (F-MAP-004: after a
 *	power cut the copies may differ)
 * @slot: slot A (at the start) and slot B (8 KiB before the end)
 * @err: why it could not be read
 *
 * Return: 0 when both slots were read (valid or not); else an error (a
 * missing member: that copy cannot be read).
 */
int ss_drt_read_copy(const struct sspaces_set *set, unsigned int pool,
		     unsigned int table, int copy, struct ss_drt_slot slot[2],
		     struct sspaces_err *err)
{
	struct sspaces_reader *d = NULL;
	int ret;

	ret = open_space(set, pool, table, 0, true, copy, &d, err);
	if (ret)
		return ret;
	if (sspaces_reader_size(d) < 2 * DRT_TAIL)
		ret = ss_fail(err, -EINVAL, "dirty region table space too small");
	if (!ret)
		ret = drt_slot(d, 0, &slot[0], err);
	if (!ret)
		ret = drt_slot(d, sspaces_reader_size(d) - DRT_TAIL, &slot[1],
			       err);
	sspaces_space_close(d);
	return ret;
}

/*
 * a mirror's internal space (kind 6, or kind 3 on Server 2016 and 2022)
 * is its dirty region table (F-MAP-004): every slot of every copy of the
 * table must say the mirror's copies are in step. The copies of the
 * table are read one by one: after a power cut they may differ (1.0.3),
 * which the compared read took for damage. A copy that cannot be read (a
 * missing member) is left out, as the compared read did.
 */
static int check_drt(struct sspaces_reader *r, unsigned int pool,
		     unsigned int space, unsigned int flags,
		     struct sspaces_err *err)
{
	const struct sspaces_pool *p = r->p;
	struct ss_drt_slot slot[2];
	int found = -1, ret = 0, read = 0;
	unsigned int i, c, k;
	u32 dirty = 0;

	for (i = 0; i < p->n_spaces; i++) {
		const struct sspaces_space *t = &p->spaces[i];

		if (t->parent != (int)space || (t->kind != 6 && t->kind != 3))
			continue;
		if (found >= 0)
			return ss_fail(err, -EOPNOTSUPP,
				       "space %s: more than one dirty region table",
				       r->s->name);
		found = (int)i;
	}
	if (found < 0)
		return ss_fail(err, -EOPNOTSUPP,
			       "space %s: mirror without a dirty region table",
			       r->s->name);
	for (c = 0; c < p->spaces[found].copies; c++) {
		ret = ss_drt_read_copy(r->set, pool, (unsigned int)found,
				       (int)c, slot, err);
		if (ret)
			continue;
		read++;
		for (k = 0; k < 2; k++) {
			if (!slot[k].valid) {
				ret = ss_fail(err, -EINVAL,
					      "space %s: damaged dirty region table",
					      r->s->name);
				goto out;
			}
			if (slot[k].count > dirty)
				dirty = slot[k].count;
		}
	}
	ret = read ? 0 : ret;
	/* entries: regions whose copies may differ */
	if (!ret && dirty)
		ret = ss_fail(err, -EOPNOTSUPP,
			      "space %s: the mirror has %u dirty regions; its copies may differ",
			      r->s->name, dirty);
out:
	/*
	 * checking: the copies are compared on every read anyway; the
	 * table itself is checked copy by copy (sspaces-check)
	 */
	if ((ret == -EOPNOTSUPP && strstr(err->msg, "dirty regions")) ||
	    (ret == -EINVAL && strstr(err->msg, "damaged dirty region")))
		if (flags & SSPACES_OPEN_CHECK)
			ret = 0;
	return ret;
}

static int build_core(struct sspaces_reader *r, struct sspaces_err *err);

static int open_space(const struct sspaces_set *set, unsigned int pool,
		      unsigned int space, unsigned int flags, bool internal,
		      int copy, struct sspaces_reader **out,
		      struct sspaces_err *err)
{
	const struct sspaces_pool *p;
	const struct sspaces_space *s;
	struct sspaces_reader *r;
	int ret;

	*out = NULL;
	if (pool >= set->n_pools || set->pools[pool].error.code ||
	    space >= set->pools[pool].n_spaces)
		return ss_fail(err, -EINVAL, "no such pool or space");
	p = &set->pools[pool];
	s = &p->spaces[space];
	r = calloc(1, sizeof(*r));
	if (!r)
		return ss_fail(err, -ENOMEM, "out of memory");
	ret = ss_stale_load(set, p, s, &r->stale, err);
	if (!ret)
		ret = check_open(set, p, s, &r->stale, err);
	if (ret) {
		ss_stale_free(&r->stale);
		free(r);
		return ret;
	}
	r->set = set;
	r->p = p;
	r->s = s;
	r->copy = copy;
	if (copy >= 0) {
		unsigned int i, has = 0;

		for (i = 0; i < s->n_extents; i++)
			has += s->extents[i].copy == (u32)copy;
		if (s->resiliency != SSPACES_MIRROR || !has) {
			sspaces_space_close(r);
			return ss_fail(err, -EINVAL,
				       "space %s: %s", s->name,
				       s->resiliency != SSPACES_MIRROR ?
				       "a per-copy view is for mirror spaces only" :
				       "no extent has that copy number");
		}
	}
	if (s->resiliency == SSPACES_MIRROR && !internal) {
		ret = check_drt(r, pool, space, flags, err);
		if (ret) {
			sspaces_space_close(r);
			return ret;
		}
	}
	if (s->resiliency == SSPACES_PARITY && !internal) {
		ret = open_overlay(r, pool, space, flags, err);
		if (ret) {
			sspaces_space_close(r);
			return ret;
		}
	}
	ret = build_core(r, err);
	if (ret) {
		sspaces_space_close(r);
		return ret;
	}
	*out = r;
	return 0;
}

/**
 * sspaces_space_close() - close a reader
 * @r: the reader (may be NULL)
 */
void sspaces_space_close(struct sspaces_reader *r)
{
	if (!r)
		return;
	sspaces_space_close(r->aux);
	ss_overlay_free(&r->ov);
	ss_stale_free(&r->stale);
	if (r->core_ok)
		ssc_scratch_free(&r->scr);
	ssc_free(&r->core);
	free(r);
}

/**
 * sspaces_reader_size() - the size of the space
 * @r: the reader
 *
 * Return: its size in bytes.
 */
uint64_t sspaces_reader_size(const struct sspaces_reader *r)
{
	return r->mem ? r->memlen : r->s->size;
}

/* the engine reads member @member: through its device (read-only) */
static int dev_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	const struct sspaces_reader *r = ctx;
	const struct sspaces_member *m = &r->p->members[member];

	return ss_dev_read(&((const struct ss_dev *)r->set->devs)[m->dev],
			   off, buf, len, NULL);
}

static int bound_cmp(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

struct seq_ix {
	u64 seq;
	u32 i;
};

static int seq_cmp(const void *a, const void *b)
{
	const struct seq_ix *x = a, *y = b;

	if (x->seq != y->seq)
		return x->seq < y->seq ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

/* append one flattened segment [@voff, +@len) of entry @e */
static int add_segment(struct sspaces_reader *r, const struct ss_ov_entry *e,
		       u64 voff, u64 len, u8 **jbuf, u64 *jbuf_off,
		       u32 *cap_ov, u32 *cap_t, struct sspaces_err *err)
{
	const struct ssc_space *aux = &r->aux->core;
	struct ssc_space *sp = &r->core;
	u64 src = e->src + (voff - e->voff);
	int ret;

	while (len) {
		/*
		 * the journal or cache space is a simple or mirror layout
		 * (F-MAP-003, 004): a segment stays inside one interleave
		 * piece, which lies in one column of one group
		 */
		u64 agb = aux->group_bytes, in = src % agb;
		u64 ail = aux->interleave, pk = in / ail, pin = in % ail;
		u64 n = len < ail - pin ? len : ail - pin;
		u64 vunit = src / agb * (agb / SSPACES_UNIT);
		u32 col = (u32)(pk % aux->columns);
		u64 eoff = (pk / aux->columns) * ail + pin;
		struct ssc_ov *o;
		u32 i;

		if (sp->n_ov == *cap_ov) {
			void *nov = realloc(sp->ov, (*cap_ov * 2 + 64) *
					    sizeof(*sp->ov));

			if (!nov)
				return ss_fail(err, -ENOMEM, "out of memory");
			sp->ov = nov;
			*cap_ov = *cap_ov * 2 + 64;
		}
		o = &sp->ov[sp->n_ov];
		memset(o, 0, sizeof(*o));
		o->voff = voff;
		o->len = (u32)n;
		/* every copy of the journal or cache space (one column) */
		for (i = 0; i < aux->n_ext; i++) {
			const struct ssc_extent *x = &aux->ext[i];

			if (x->vunit != vunit || x->column != col)
				continue;
			if (o->nsrc == SSC_MAX_COPIES)
				return ss_fail(err, -EOPNOTSUPP,
					       "space %s: too many cache copies",
					       r->s->name);
			o->member[o->nsrc] = x->state == SSC_IN_STEP ?
					     x->member : SSC_NO_MEMBER;
			o->off[o->nsrc++] = x->off + eoff;
		}
		if (!o->nsrc)
			return ss_fail(err, -EIO,
				       "space %s: newer data outside its cache or journal",
				       r->s->name);
		o->tail = SSC_NO_TAILS;
		if (r->ov.journal) {
			/* the restored tails of every journal sector it spans */
			u32 need, s;

			if (*jbuf_off != e->jentry) {
				*jbuf_off = ~0ULL;
				ret = sspaces_read(r->aux, e->jentry, *jbuf,
						   (size_t)e->jsect * 512, err);
				if (ret)
					return ret;
				for (s = 0; s < e->jsect; s++) {
					u8 *t = *jbuf + (u64)(s + 1) * 512 - 2;
					const u8 *v = *jbuf + 0x60 + 2 * s;

					t[0] = v[0];
					t[1] = v[1];
				}
				*jbuf_off = e->jentry;
			}
			o->phase = (u32)(src % 512);
			need = (o->phase + o->len - 1) / 512 + 1;
			if ((src - e->jentry) / 512 + need > e->jsect)
				return ss_fail(err, -EINVAL,
					       "space %s: journal data past its entry",
					       r->s->name);
			if (sp->n_tails + need > *cap_t) {
				void *nt = realloc(sp->tails, (size_t)
						   (*cap_t * 2 + need + 256) * 2);

				if (!nt)
					return ss_fail(err, -ENOMEM,
						       "out of memory");
				sp->tails = nt;
				*cap_t = *cap_t * 2 + need + 256;
			}
			o->tail = sp->n_tails;
			for (s = 0; s < need; s++) {
				u64 es = (src - e->jentry) / 512 + s;

				sp->tails[2 * sp->n_tails] =
					(*jbuf)[(es + 1) * 512 - 2];
				sp->tails[2 * sp->n_tails + 1] =
					(*jbuf)[(es + 1) * 512 - 1];
				sp->n_tails++;
			}
		}
		sp->n_ov++;
		voff += n;
		src += n;
		len -= n;
	}
	return 0;
}

/*
 * the overlay as the engine wants it: the writes in the order they were
 * made, later ones replacing earlier ones, flattened into segments that do
 * not overlap, each with the physical copies of its bytes
 */
static int flatten_overlay(struct sspaces_reader *r, struct sspaces_err *err)
{
	const struct ss_overlay *o = &r->ov;
	struct seq_ix *ord = NULL;
	u64 *bd = NULL, jbuf_off = ~0ULL;
	u32 nb = 0, i, t, cap_ov = 0, cap_t = 0;
	int32_t *owner = NULL;
	u8 *jbuf = NULL;
	int ret = 0;

	if (!o->n)
		return 0;
	bd = malloc((size_t)o->n * 2 * sizeof(*bd));
	ord = malloc((size_t)o->n * sizeof(*ord));
	owner = malloc((size_t)o->n * 2 * sizeof(*owner));
	jbuf = o->journal ? malloc((size_t)8192 * 512) : NULL;
	if (!bd || !ord || !owner || (o->journal && !jbuf)) {
		ret = ss_fail(err, -ENOMEM, "out of memory");
		goto out;
	}
	for (i = 0; i < o->n; i++) {
		bd[nb++] = o->e[i].voff;
		bd[nb++] = o->e[i].voff + o->e[i].len;
		ord[i].seq = o->e[i].seq;
		ord[i].i = i;
	}
	qsort(bd, nb, sizeof(*bd), bound_cmp);
	for (i = 1, t = 1; i < nb; i++)
		if (bd[i] != bd[t - 1])
			bd[t++] = bd[i];
	nb = t;
	for (t = 0; t < nb; t++)
		owner[t] = -1;
	qsort(ord, o->n, sizeof(*ord), seq_cmp);
	for (i = 0; i < o->n; i++) {
		const struct ss_ov_entry *e = &o->e[ord[i].i];
		u32 lo = 0, hi = nb;

		while (lo < hi) {
			u32 mid = lo + (hi - lo) / 2;

			if (bd[mid] < e->voff)
				lo = mid + 1;
			else
				hi = mid;
		}
		for (t = lo; t + 1 < nb && bd[t] < e->voff + e->len; t++)
			owner[t] = (int32_t)ord[i].i;
	}
	for (t = 0; t + 1 < nb && !ret; ) {
		u32 u = t + 1;

		if (owner[t] < 0) {
			t++;
			continue;
		}
		while (u + 1 < nb && owner[u] == owner[t])
			u++;
		ret = add_segment(r, &o->e[owner[t]], bd[t], bd[u] - bd[t],
				  &jbuf, &jbuf_off, &cap_ov, &cap_t, err);
		t = u;
	}
out:
	free(bd);
	free(ord);
	free(owner);
	free(jbuf);
	return ret;
}

/* the space as a table for the read engine (dm/sspaces_core.c) */
static int build_core(struct sspaces_reader *r, struct sspaces_err *err)
{
	const struct sspaces_pool *p = r->p;
	const struct sspaces_space *s = r->s;
	struct ssc_space *sp = &r->core;
	char msg[SSPACES_MSG_LEN];
	unsigned int i;
	int ret;

	memset(sp, 0, sizeof(*sp));
	sp->res = s->resiliency;
	sp->columns = s->columns;
	sp->redundancy = s->redundancy;
	sp->copies = s->resiliency == SSPACES_MIRROR ? s->copies : 1;
	sp->interleave = s->interleave;
	sp->group_bytes = s->group_units * SSPACES_UNIT;
	sp->size = s->size;
	sp->thin = !!s->thin;
	sp->n_members = p->n_members;
	sp->n_ext = s->n_extents;
	sp->ext = calloc(s->n_extents ? s->n_extents : 1, sizeof(*sp->ext));
	if (!sp->ext)
		return ss_fail(err, -ENOMEM, "out of memory");
	for (i = 0; i < s->n_extents; i++) {
		const struct sspaces_extent *e = &s->extents[i];
		struct ssc_extent *x = &sp->ext[i];
		int m = p->drives[e->drive].member;

		x->vunit = e->vunit;
		x->column = e->column;
		x->copy = e->copy;
		/*
		 * a missing member, or one whose database copy is older; in a
		 * per-copy view, every other copy
		 */
		x->member = drive_ok(p, e->drive) &&
			    (r->copy < 0 || e->copy == (u32)r->copy) ?
			    (u32)m : SSC_NO_MEMBER;
		x->off = m >= 0 ? p->members[m].part_start + SS_DATA_AREA +
			 e->dunit * SSPACES_UNIT : 0;
		x->state = ss_stale_has(&r->stale, e) ? SSC_NOT_IN_STEP :
			   SSC_IN_STEP;
	}
	if (r->aux) {
		ret = flatten_overlay(r, err);
		if (ret)
			return ret;
	}
	if (ssc_validate(sp, msg, sizeof(msg)))
		return ss_fail(err, -EOPNOTSUPP, "space %s: %s", s->name, msg);
	if (ssc_scratch_init(&r->scr, sp))
		return ss_fail(err, -ENOMEM, "out of memory");
	r->core_ok = true;
	return 0;
}

/**
 * sspaces_read() - read a range of a space
 * @r: the reader
 * @off: byte offset in the space
 * @buf: destination
 * @len: number of bytes
 * @err: error
 *
 * Return: 0; -EINVAL for a range outside the space; -EIO when the data
 * cannot be read with certainty (copies differ, a parity row does not
 * match, too many pieces missing, a read error).
 */
int sspaces_read(struct sspaces_reader *r, uint64_t off, void *buf,
		 size_t len, struct sspaces_err *err)
{
	struct ssc_io io = { dev_read, r };
	char msg[SSPACES_MSG_LEN];
	int ret;

	if (r->mem) {
		if (off > r->memlen || len > r->memlen - off)
			return ss_fail(err, -EINVAL, "read past the end");
		memcpy(buf, r->mem + off, len);
		return 0;
	}
	ret = ssc_read(&r->core, &io, &r->scr, off, buf, len, msg,
		       sizeof(msg));
	if (ret)
		return ss_fail(err, ret, "space %s: %s",
			       r->s->name[0] ? r->s->name : "(internal)", msg);
	return 0;
}

struct sbuf {
	char *s;
	size_t len;
	size_t cap;
	bool oom;
};

static void __printf(2, 3) put(struct sbuf *b, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (b->oom)
		return;
	for (;;) {
		va_start(ap, fmt);
		n = vsnprintf(b->s ? b->s + b->len : NULL,
			      b->s ? b->cap - b->len : 0, fmt, ap);
		va_end(ap);
		if (n < 0) {
			b->oom = true;
			return;
		}
		if (b->s && b->len + (size_t)n < b->cap) {
			b->len += (size_t)n;
			return;
		}
		{
			size_t ncap = (b->cap + (size_t)n + 1) * 2;
			char *ns = realloc(b->s, ncap);

			if (!ns) {
				b->oom = true;
				return;
			}
			b->s = ns;
			b->cap = ncap;
		}
	}
}

/**
 * sspaces_table() - the device-mapper table of an open space (spec 003)
 * @r: the reader (its space's checks were done when it was opened)
 * @out: the table line, "0 <sectors> sspaces <arguments>" (free() it);
 *	the members are named by the paths they were given as
 * @err: error
 *
 * Return: 0, -E2BIG (more arguments than one table line can hold), or
 * -ENOMEM.
 */
int sspaces_table(const struct sspaces_reader *r, char **out,
		  struct sspaces_err *err)
{
	const struct ssc_space *sp = &r->core;
	struct sbuf b = { 0 };
	u64 args;
	u32 i, j;

	*out = NULL;
	/*
	 * the kernel splits the table at white space and takes a backslash
	 * as an escape: a member path with either gives a table it rejects
	 * or reads differently (review L27). Its isspace() is Latin-1 and
	 * also takes byte 0xA0 as white space, which is inside UTF-8
	 * characters such as U+00E0 (C3 A0): refused as well (1.0.2 review)
	 */
	for (i = 0; i < sp->n_members; i++)
		if (strpbrk(r->p->members[i].path, " \t\n\r\v\f\\\xA0"))
			return ss_fail(err, -EINVAL,
				       "member path \"%s\" has white space or a backslash: the device-mapper table cannot name it",
				       r->p->members[i].path);
	/*
	 * Device-mapper splits the table line into an argv grown by doubling
	 * kmalloc_array() (dm_split_args()), which stops at KMALLOC_MAX_SIZE:
	 * 524,288 arguments, about 87,000 extents. A larger space gets a clear
	 * refusal here instead of the kernel's ENOMEM (review S11); the nbd
	 * export has no such limit.
	 */
	args = ssc_table_args(sp);
	if (args > SSC_TABLE_MAX_ARGS)
		return ss_fail(err, -E2BIG,
			       "the space needs %llu table arguments (%u extents); the kernel takes at most %u in one table: read it with sspaces-export instead",
			       (unsigned long long)args, sp->n_ext,
			       SSC_TABLE_MAX_ARGS);
	put(&b, "0 %llu sspaces %u %u %u %u %u %llu %llu %llu %u %u",
	    (unsigned long long)(sp->size / 512), SSC_TABLE_VERSION, sp->res,
	    sp->columns, sp->redundancy, sp->copies,
	    (unsigned long long)sp->interleave,
	    (unsigned long long)sp->group_bytes,
	    (unsigned long long)sp->size, sp->thin, sp->n_members);
	for (i = 0; i < sp->n_members; i++)
		put(&b, " %s", r->p->members[i].path);
	put(&b, " %u", sp->n_ext);
	for (i = 0; i < sp->n_ext; i++) {
		const struct ssc_extent *e = &sp->ext[i];

		put(&b, " %llu %u %u %u %llu %u",
		    (unsigned long long)e->vunit, e->column, e->copy,
		    e->member, (unsigned long long)e->off, e->state);
	}
	put(&b, " %u", sp->n_ov);
	for (i = 0; i < sp->n_ov; i++) {
		const struct ssc_ov *o = &sp->ov[i];

		put(&b, " %llu %u %u", (unsigned long long)o->voff, o->len,
		    o->nsrc);
		for (j = 0; j < o->nsrc; j++)
			put(&b, " %u %llu", o->member[j],
			    (unsigned long long)o->off[j]);
		put(&b, " %u %u", o->phase, o->tail);
	}
	put(&b, " %u ", sp->n_tails);
	if (!sp->n_tails)
		put(&b, "-");
	for (i = 0; i < sp->n_tails * 2; i++)
		put(&b, "%02x", sp->tails[i]);
	if (b.oom) {
		free(b.s);
		return ss_fail(err, -ENOMEM, "out of memory");
	}
	*out = b.s;
	return 0;
}
