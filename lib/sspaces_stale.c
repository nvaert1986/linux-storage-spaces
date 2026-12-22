// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_stale.c - which extents of a space are not in step (F-DB-012,
 * F-MAP-014): the space's metadata store in the kind 1 internal space,
 * whose column records name every extent written while its member was
 * away. A reader reads those extents as missing.
 *
 * The stores are taken only from current copies: of the kind 1 space's
 * copies that hold the store, the one with the highest store sequence,
 * which must be on a member its own type 7 list names. Facts for Server
 * 2025 only (pool version 29); other pools are not looked up here.
 */
#include <stdlib.h>
#include "sspaces_int.h"

#define STORE_SPAN	(4ULL << 20)	/* one store per space, F-DB-012 */
#define POOL_V2025	29

/* the single kind 1 space: its index, -1 none, -2 more than one */
int ss_find_kind1(const struct sspaces_pool *p)
{
	unsigned int i;
	int found = -1;

	for (i = 0; i < p->n_spaces; i++)
		if (p->spaces[i].kind == 1) {
			if (found >= 0)
				return -2;
			found = (int)i;
		}
	return found;
}

/* the store of one copy of the kind 1 space, at @at in its extent */
static int load_copy(const struct sspaces_set *set,
		     const struct sspaces_pool *p,
		     const struct sspaces_space *s,
		     const struct sspaces_extent *e, u64 at, struct ss_db *db,
		     struct sspaces_err *err)
{
	const struct sspaces_member *m =
		&p->members[p->drives[e->drive].member];
	const struct ss_dev *d = &((const struct ss_dev *)set->devs)[m->dev];
	struct ss_part part;
	u8 sig[8];
	int ret;

	u64 base = m->part_start + SS_DATA_AREA + e->dunit * SSPACES_UNIT;
	u64 pend = m->part_start + m->part_size;

	/*
	 * review L15: the store (it starts SS_STORE_OFF before @at) inside
	 * the member's partition; @at is bounded by the caller, so nothing
	 * here wraps
	 */
	if (base < m->part_start + SS_STORE_OFF || base > pend ||
	    at > pend - base || STORE_SPAN > pend - base - at)
		return ss_fail(err, -EINVAL,
			       "space %s: its store lies outside the member's partition",
			       s->name);
	part.start = base + at - SS_STORE_OFF;
	part.size = SS_STORE_OFF + STORE_SPAN;
	ret = ss_dev_read(d, part.start + SS_STORE_OFF, sig, sizeof(sig), err);
	if (ret)
		return ret;
	if (memcmp(sig, "SDBC    ", 8))
		return -ENOENT;	/* zero, or not a store: not a holder */
	/* its header carries the GUID of the space it belongs to (F-DB-012) */
	return ss_db_read(d, &part, s->guid, db, err);
}

static bool listed(const struct ss_db *db, const u8 *guid, int *bad)
{
	unsigned int i, n7 = 0;
	bool found = false;

	for (i = 0; i < db->n_records; i++) {
		const struct sspaces_record *r = &db->records[i];
		struct sspaces_err e;
		struct ss_fields f;
		u64 j;

		if (r->type != SS_REC_METADATA)
			continue;
		n7++;
		if (ss_rec_decode(r, &f, &e)) {
			*bad = 1;
			return false;
		}
		/* the GUIDs follow the count, at the end of the body */
		for (j = 0; j < f.k[SS_K_GUID_COUNT].v; j++) {
			const u8 *g = r->body + r->body_len -
				      (f.k[SS_K_GUID_COUNT].v - j) * 16;

			if (!memcmp(g, guid, 16))
				found = true;
		}
	}
	if (n7 != 1)
		*bad = 1;
	return found;
}

/* order of the stale extents: group, then column, then copy */
static int stale_cmp(const void *a, const void *b)
{
	const struct ss_stale_ext *x = a, *y = b;

	if (x->vunit != y->vunit)
		return x->vunit < y->vunit ? -1 : 1;
	if (x->column != y->column)
		return x->column < y->column ? -1 : 1;
	if (x->copy != y->copy)
		return x->copy < y->copy ? -1 : 1;
	return 0;
}

/**
 * ss_stale_load() - the extents of a space that are not in step
 * @set: the scan result (its devices)
 * @p: the pool
 * @s: the space
 * @st: the result; @st->used is false when the pool has no stores the
 *	facts cover (then nothing is known here)
 * @err: error
 *
 * Return: 0 or a negative errno (the space is then not read).
 */
int ss_stale_load(const struct sspaces_set *set,
		  const struct sspaces_pool *p, const struct sspaces_space *s,
		  struct ss_stale *st, struct sspaces_err *err)
{
	return ss_stale_load2(set, p, s, st, NULL, ss_find_kind1(p), err);
}

/**
 * ss_stale_load2() - ss_stale_load(), and which members hold an old store
 * @set: the scan result
 * @p: the pool
 * @s: the space
 * @st: the result
 * @old: when not NULL, entry m is set for each member m whose copy of the
 *	store is older than the current one (F-MAP-014: it was away)
 * @k1_ix: ss_find_kind1() of @p, looked up once by a caller that loads
 *	every space (review S12)
 * @err: error
 *
 * Return: 0 or a negative errno.
 */
int ss_stale_load2(const struct sspaces_set *set,
		   const struct sspaces_pool *p, const struct sspaces_space *s,
		   struct ss_stale *st, u8 *old, int k1_ix,
		   struct sspaces_err *err)
{
	const struct sspaces_space *k1;
	struct ss_db *dbs = NULL;
	u64 at, newest = 0;
	unsigned int i, n_hdr = 0, n_ok = 0, best = 0;
	bool any_new_ok = false;
	int k, ret = 0;

	memset(st, 0, sizeof(*st));
	if (p->version != POOL_V2025)
		return 0;
	k = k1_ix;
	if (k < 0)
		return ss_fail(err, -EOPNOTSUPP,
			       "space %s: no single kind 1 space for its store",
			       s->name);
	k1 = &p->spaces[k];
	/* a store index from the database: bounded before it is multiplied */
	if (s->store_index > (1ULL << 40))
		return ss_fail(err, -EINVAL, "space %s: store index %llu",
			       s->name, (unsigned long long)s->store_index);
	at = s->store_index * STORE_SPAN;
	if (k1->columns != 1 || s->store_index >= k1->col_extent / STORE_SPAN)
		return ss_fail(err, -EOPNOTSUPP,
			       "space %s: store %llu outside the kind 1 space",
			       s->name, (unsigned long long)s->store_index);
	dbs = calloc(k1->n_extents ? k1->n_extents : 1, sizeof(*dbs));
	if (!dbs)
		return ss_fail(err, -ENOMEM, "out of memory");
	/* every present copy that holds the store */
	for (i = 0; i < k1->n_extents; i++) {
		const struct sspaces_extent *e = &k1->extents[i];
		struct sspaces_err e2;

		if (p->drives[e->drive].member < 0)
			continue;
		ret = load_copy(set, p, s, e, at, &dbs[i], &e2);
		if (ret == -ENOMEM)
			goto out;
		/*
		 * a store whose header fails its checks may be the newest one:
		 * never fall back to an older copy (a returning member's old
		 * store lacks the column records that matter)
		 */
		if (ret && ret != -ENOENT && !dbs[i].hdr_ok) {
			ret = ss_fail(err, ret == -EOPNOTSUPP ? ret : -EINVAL,
				      "space %s: a copy of its store has a header outside the facts (Q-010): %s",
				      s->name, e2.msg);
			goto out;
		}
		if (dbs[i].hdr_ok) {
			n_hdr++;
			if (dbs[i].seq > newest)
				newest = dbs[i].seq;
		}
		if (!ret)
			n_ok++;
		ret = 0;
	}
	if (!n_hdr) {
		ret = ss_fail(err, -EINVAL, "space %s: no copy of its store",
			      s->name);
		goto out;
	}
	/* the newest store must load, on a member its own list names */
	for (i = 0; i < k1->n_extents; i++) {
		const struct sspaces_drive *d = &p->drives[k1->extents[i].drive];
		int bad = 0;

		if (!dbs[i].records || dbs[i].seq != newest)
			continue;
		if (!listed(&dbs[i], d->guid, &bad) || bad)
			continue;
		if (any_new_ok && !ss_db_equal(&dbs[i], &dbs[best])) {
			ret = ss_fail(err, -EINVAL,
				      "space %s: store copies with sequence %llu differ",
				      s->name, (unsigned long long)newest);
			goto out;
		}
		if (!any_new_ok)
			best = i;
		any_new_ok = true;
	}
	if (!any_new_ok) {
		ret = ss_fail(err, -EINVAL,
			      "space %s: no current copy of its store passes its checks",
			      s->name);
		goto out;
	}

	/*
	 * every present member the newest store's list names holds a valid
	 * store (F-DB-012, Q-012); a listed copy without one (no signature, a
	 * bad CRC) is damage, not "not a holder" (review L5: a wiped newest
	 * copy would otherwise let an older store make stale extents read as
	 * in step). An older sequence on a listed member is a member that was
	 * away (POOL-012, 013 with their returned member): F-MAP-014, below.
	 */
	for (i = 0; i < k1->n_extents; i++) {
		const struct sspaces_drive *d = &p->drives[k1->extents[i].drive];
		int bad = 0;

		if (d->member < 0 || !listed(&dbs[best], d->guid, &bad) || bad)
			continue;
		if (!dbs[i].hdr_ok) {
			ret = ss_fail(err, -EINVAL,
				      "space %s: a listed copy of its store is missing or damaged",
				      s->name);
			goto out;
		}
	}
	/* every column record names an extent that is not in step */
	for (i = 0; i < dbs[best].n_records; i++) {
		const struct sspaces_record *r = &dbs[best].records[i];
		struct sspaces_err e2;
		struct ss_fields f;
		u64 g;
		void *ne;

		if (r->type == SS_REC_METADATA)
			continue;
		if (r->type != SS_REC_COLUMN) {
			ret = ss_fail(err, -EOPNOTSUPP,
				      "space %s: store record type %u", s->name,
				      r->type);
			goto out;
		}
		ret = ss_rec_decode(r, &f, &e2);
		g = f.k[SS_K_GROUP].v;
		/* a group start, as a whole group (review L6) */
		if (!ret && (g % SSPACES_UNIT || g >= s->size ||
			     (g / SSPACES_UNIT) % s->group_units ||
			     f.k[SS_K_COLUMN].v >= s->columns ||
			     f.k[SS_K_COPY].v > UINT32_MAX ||
			     f.k[SS_K_STATE].v > 8))
			ret = -EINVAL;
		if (ret) {
			ret = ss_fail(err, ret,
				      "space %s: damaged column record",
				      s->name);
			goto out;
		}
		if (st->n == st->alloc) {
			u32 na = st->alloc ? st->alloc * 2 : 16;

			ne = realloc(st->e, (size_t)na * sizeof(*st->e));
			if (!ne) {
				ret = ss_fail(err, -ENOMEM, "out of memory");
				goto out;
			}
			st->e = ne;
			st->alloc = na;
		}
		st->e[st->n].vunit = g / SSPACES_UNIT;
		st->e[st->n].column = (u32)f.k[SS_K_COLUMN].v;
		st->e[st->n].copy = (u32)f.k[SS_K_COPY].v;
		st->n++;
	}
	/* sorted, for the binary search of ss_stale_has() */
	if (st->n)
		qsort(st->e, st->n, sizeof(*st->e), stale_cmp);
	st->used = true;
	st->store_state = dbs[best].state;
	for (i = 0; old && i < k1->n_extents; i++)
		if (dbs[i].hdr_ok && dbs[i].seq < newest)
			old[p->drives[k1->extents[i].drive].member] = 1;
	(void)n_ok;
out:
	for (i = 0; i < k1->n_extents; i++)
		ss_db_free(&dbs[i]);
	free(dbs);
	if (ret)
		ss_stale_free(st);
	return ret;
}

/**
 * ss_stale_has() - is an extent named by a column record
 * @st: the stale extents
 * @e: the extent
 *
 * Return: true if it is not in step.
 */
bool ss_stale_has(const struct ss_stale *st, const struct sspaces_extent *e)
{
	u32 lo = 0, hi = st->n;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;
		struct ss_stale_ext k = { e->vunit, e->column, e->copy };
		int c = stale_cmp(&st->e[mid], &k);

		if (!c)
			return true;
		if (c < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return false;
}

/**
 * ss_stale_free() - free the stale extents
 * @st: them
 */
void ss_stale_free(struct ss_stale *st)
{
	free(st->e);
	memset(st, 0, sizeof(*st));
}
