// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_rwcheck.c - the read-write decision (spec 005, FR-005 to
 * FR-018, FR-041): every condition in one function, sspaces_rw_check(),
 * which the writer, the export, the setup and the checker call; none of
 * them repeats a condition. Pure: no I/O except reading the table slots
 * and, through the 1.x read path, the pool's stores.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "sspaces_int.h"
#include "sspaces_core.h"

#define TABLE_SIZE	(256ULL << 20)

/* refuse: the message "read-write refused: <reason> (<id>)" */
__printf(4, 5)
static int refuse(struct sspaces_rw_verdict *v, const char *req,
		  const char *fact, const char *fmt, ...)
{
	char why[200];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(why, sizeof(why), fmt, ap);
	va_end(ap);
	v->granted = 0;
	v->req = req;
	v->fact = fact;
	snprintf(v->msg, sizeof(v->msg), "read-write refused: %s (%s, %s)",
		 why, req, fact);
	return -EROFS;
}

/* FR-005: the pool versions of F-DB-003 */
static int rw_pool_version(const struct sspaces_pool *p,
			   struct sspaces_rw_verdict *v)
{
	switch (p->version) {
	case 19: case 22: case 25: case 27: case 28: case 29:
		return 0;
	}
	return refuse(v, "FR-005", "F-DB-003", "pool version %u",
		      p->version);
}

/* FR-010, FR-010a, FR-017, FR-041 */
static int rw_layout(const struct sspaces_space *s,
		     struct sspaces_rw_verdict *v)
{
	if (s->resiliency == SSPACES_PARITY)
		return refuse(v, "FR-041", "F-WR-005", "space %s is parity",
			      s->name);
	if (!(s->resiliency == SSPACES_SIMPLE && s->copies == 1 &&
	      s->redundancy == 0) &&
	    !(s->resiliency == SSPACES_MIRROR &&
	      (s->copies == 2 || s->copies == 3) &&
	      s->redundancy == s->copies - 1))
		return refuse(v, "FR-010", "F-DB-006",
			      "space %s: resiliency %u with %u copies",
			      s->name, s->resiliency, s->copies);
	if (s->resiliency == SSPACES_MIRROR && s->columns != 1)
		return refuse(v, "FR-010a", "F-WR-001",
			      "mirror %s has %u columns", s->name, s->columns);
	if (s->resiliency == SSPACES_MIRROR && s->n_groups > SSC_DRT_MAX)
		return refuse(v, "FR-017", "F-WR-007",
			      "mirror %s has %u extent groups, more than 1021",
			      s->name, s->n_groups);
	return 0;
}

/* FR-012: every copy on a present member current, committed, equal */
static int rw_database(const struct sspaces_pool *p,
		       struct sspaces_rw_verdict *v)
{
	unsigned int i;

	for (i = 0; i < p->n_members; i++) {
		const struct sspaces_member *m = &p->members[i];

		if (!m->has_db)
			continue;
		if (m->db_err.code)
			return refuse(v, "FR-012", "F-DB-009",
				      "the database copy on %s fails its checks",
				      m->path);
		if (m->db_state != 1 || m->db_seq != m->db_seq_next)
			return refuse(v, "FR-012", "F-WR-004",
				      "the database copy on %s is in state %u (sequences %llu, %llu): a commit did not finish",
				      m->path, m->db_state,
				      (unsigned long long)m->db_seq,
				      (unsigned long long)m->db_seq_next);
		if (m->db_old || m->db_seq != p->seq)
			return refuse(v, "FR-012", "F-DB-009",
				      "the database copy on %s has sequence %llu, not %llu",
				      m->path, (unsigned long long)m->db_seq,
				      (unsigned long long)p->seq);
	}
	return 0;
}

/* FR-013: every member holding an extent of @s is present */
static int rw_members(const struct sspaces_pool *p,
		      const struct sspaces_space *s,
		      struct sspaces_rw_verdict *v)
{
	unsigned int i;

	for (i = 0; i < s->n_extents; i++) {
		const struct sspaces_drive *d = &p->drives[s->extents[i].drive];
		char g[SSPACES_GUID_STRLEN];

		/* a drive record may have no name: its GUID then */
		if (d->member < 0) {
			sspaces_guid_str(d->guid, g);
			return refuse(v, "FR-013", "F-WR-008",
				      "drive %s holding an extent of %s is missing",
				      d->name && d->name[0] ? d->name : g,
				      s->name);
		}
		if (p->members[d->member].stale)
			return refuse(v, "FR-013", "F-MAP-014",
				      "member %s holding an extent of %s is stale",
				      p->members[d->member].path, s->name);
	}
	return 0;
}

/* FR-014, FR-014a: the space's store (pool version 29, F-DB-012) */
static int rw_store(const struct sspaces_set *set,
		    const struct sspaces_pool *p,
		    const struct sspaces_space *s,
		    struct sspaces_rw_verdict *v)
{
	struct ss_stale st;
	struct sspaces_err e;
	unsigned int i;
	u8 *old;
	int ret;

	old = calloc(p->n_members + 1, 1);
	if (!old)
		return -ENOMEM;
	ret = ss_stale_load2(set, p, s, &st, old, ss_find_kind1(p), &e);
	if (ret == -ENOMEM) {
		free(old);
		return ret;
	}
	if (ret)
		ret = refuse(v, "FR-014", "F-DB-012", "%s", e.msg);
	else if (st.used && st.n)
		ret = refuse(v, "FR-014", "F-MAP-014",
			     "space %s: its store holds %u column records (a stale copy)",
			     s->name, st.n);
	else if (st.used && st.store_state != 1)
		ret = refuse(v, "FR-014", "F-DB-012",
			     "space %s: its store is in state %u", s->name,
			     st.store_state);
	for (i = 0; !ret && st.used && i < p->n_members; i++)
		if (old[i])
			ret = refuse(v, "FR-014a", "F-DB-012",
				     "space %s: the store on %s is older (the member was away)",
				     s->name, p->members[i].path);
	ss_stale_free(&st);
	free(old);
	return ret;
}

/*
 * FR-015, FR-015a, FR-015b: every group has exactly one extent per
 * column and per copy number 0 to copies - 1
 */
static int rw_copies(const struct sspaces_space *s, const char *req,
		     struct sspaces_rw_verdict *v)
{
	unsigned int i = 0, col, c;

	while (i < s->n_extents) {
		u64 g = s->extents[i].vunit;

		for (col = 0; col < s->columns; col++)
			for (c = 0; c < s->copies; c++, i++)
				if (i >= s->n_extents ||
				    s->extents[i].vunit != g ||
				    s->extents[i].column != col ||
				    s->extents[i].copy != c)
					return refuse(v, req,
						      s->resiliency == SSPACES_SIMPLE ?
						      "F-MAP-003" : "F-MAP-011",
						      "space %s: group unit %llu column %u has not exactly one extent per copy 0 to %u",
						      s->name,
						      (unsigned long long)g, col,
						      s->copies - 1);
		if (i < s->n_extents && s->extents[i].vunit == g)
			return refuse(v, req, "F-MAP-011",
				      "space %s: group unit %llu has extra copy records",
				      s->name, (unsigned long long)g);
	}
	return 0;
}

static bool slot_sig(const struct sspaces_drt *d, const char *sig)
{
	unsigned int i;

	for (i = 0; i < d->n_slots; i++)
		if (d->slots[i].kept && d->slots[i].why != SSPACES_DRT_UNREAD &&
		    !memcmp(d->slots[i].sig, sig, 8))
			return true;
	return false;
}

/*
 * FR-011, FR-016: the children of @space; for a mirror exactly one, its
 * dirty region table, of the kind the pool version has
 */
static int rw_children(const struct sspaces_set *set, unsigned int pool,
		       unsigned int space, struct sspaces_rw_verdict *v)
{
	const struct sspaces_pool *p = &set->pools[pool];
	const struct sspaces_space *s = &p->spaces[space], *t;
	bool mirror = s->resiliency == SSPACES_MIRROR;
	unsigned int ch[4], n, i, kind, n_tier = 0;
	const struct sspaces_tier *tier = NULL;
	struct sspaces_err e;
	int ret;

	for (i = 0; i < p->n_tiers; i++)
		if (p->tiers[i].parent == (int)space)
			return refuse(v, "FR-011", "F-WR-010",
				      "space %s has tier records", s->name);
	n = sspaces_space_children(p, space, ch, ARRAY_SIZE(ch));
	for (i = 0; i < n && i < ARRAY_SIZE(ch); i++) {
		kind = p->spaces[ch[i]].kind;
		if (kind == 10 || kind == 11)
			return refuse(v, "FR-011", "F-MAP-009",
				      "space %s has an internal space of kind %u",
				      s->name, kind);
	}
	if (!mirror && n)
		return refuse(v, "FR-011", "F-MAP-009",
			      "simple space %s has internal spaces", s->name);
	if (!mirror)
		return 0;
	if (n != 1)
		return refuse(v, "FR-016", "F-MAP-015",
			      "mirror %s has %u internal spaces, not one table space",
			      s->name, n);
	t = &p->spaces[ch[0]];
	v->table = (int)ch[0];
	kind = p->version >= 28 ? 6 : 3;
	if (t->kind != kind)
		return refuse(v, "FR-016", "F-MAP-015",
			      "the table space of %s is of kind %u, not %u for pool version %u",
			      s->name, t->kind, kind, p->version);
	for (i = 0; i < p->n_tiers; i++)
		if (p->tiers[i].parent == (int)ch[0]) {
			tier = &p->tiers[i];
			n_tier++;
		}
	if (kind == 3 && n_tier)
		return refuse(v, "FR-016", "F-MAP-015",
			      "the kind 3 table space of %s is owned through a tier",
			      s->name);
	if (kind == 6 &&
	    (n_tier != 1 || tier->version != (p->version == 28 ? 4 : 5) ||
	     tier->n_pairs != 1 || tier->pairs[0].start != 0 ||
	     tier->pairs[0].len != TABLE_SIZE))
		return refuse(v, "FR-016", "F-MAP-015",
			      "the kind 6 table space of %s has not exactly one tier with the pair (0, 256 MiB)",
			      s->name);
	/* geometry: one column, the mirror's copies, one group, its size */
	if (t->columns != 1 || t->copies != s->copies ||
	    t->resiliency != SSPACES_MIRROR || !t->n_extents ||
	    t->extents[t->n_extents - 1].vunit != t->extents[0].vunit)
		return refuse(v, "FR-016", "F-MAP-015",
			      "the table space of %s is not one column and one group with %u copies",
			      s->name, s->copies);
	if (!(t->size == TABLE_SIZE ||
	      (t->size == 4 * TABLE_SIZE && p->version == 22)) ||
	    t->col_extent != t->size)
		return refuse(v, "FR-016", "F-MAP-015",
			      "the table space of %s has size %llu",
			      s->name, (unsigned long long)t->size);
	for (i = 0; i < t->n_extents; i++)
		if (t->extents[i].units * SSPACES_UNIT != t->size)
			return refuse(v, "FR-016", "F-DB-007",
				      "a copy of the table space of %s is %llu units long",
				      s->name,
				      (unsigned long long)t->extents[i].units);
	ret = rw_copies(t, "FR-015a", v);
	if (!ret)
		ret = rw_members(p, t, v);
	if (ret)
		return ret;
	ret = sspaces_drt_read(set, pool, space, ch[0], &v->drt, &e);
	if (ret == -ENOMEM)
		return ret;
	if (ret)
		return refuse(v, "FR-016", "F-MAP-015", "%s", e.msg);
	if (slot_sig(&v->drt, "SPACELOG"))
		return refuse(v, "FR-011", "F-MAP-010",
			      "the internal space of %s is a journal", s->name);
	if (!slot_sig(&v->drt, "SPACEDRT"))
		return refuse(v, "FR-016", "F-MAP-015",
			      "no slot of the internal space of %s starts with SPACEDRT",
			      s->name);
	if (v->drt.n_unknown)
		return refuse(v, "FR-016", "F-MAP-015",
			      "the table of %s has %u entries naming no extent group",
			      s->name, v->drt.n_unknown);
	v->table_state = v->drt.n_invalid ? SSPACES_TABLE_TORN :
			 v->drt.n_union ? SSPACES_TABLE_MARKS :
			 SSPACES_TABLE_CLEAN;
	/* a valid slot with count above 0 is marks, also with union 0 */
	for (i = 0; v->table_state == SSPACES_TABLE_CLEAN &&
	     i < v->drt.n_slots; i++)
		if (v->drt.slots[i].count)
			v->table_state = SSPACES_TABLE_MARKS;
	return 0;
}

/**
 * sspaces_rw_check() - may a space be written (FR-005 to FR-018, FR-041)
 * @set: the scan result
 * @pool: index of the pool in @set
 * @space: index of the space in the pool's @spaces
 * @v: the verdict; for a mirror also its table space, the slots as read
 *	and their state; free with sspaces_rw_verdict_free()
 *
 * The 1.x read path decides first: a space it refuses to read is refused
 * for writing with its message (FR-018).
 *
 * Return: 0 when granted; -EROFS with @v->msg naming the requirement and
 * the fact when refused; -ENOMEM.
 */
int sspaces_rw_check(const struct sspaces_set *set, unsigned int pool,
		     unsigned int space, struct sspaces_rw_verdict *v)
{
	const struct sspaces_pool *p;
	const struct sspaces_space *s;
	struct sspaces_reader *r;
	struct sspaces_err e;
	int ret;

	memset(v, 0, sizeof(*v));
	v->table = -1;
	if (pool >= set->n_pools || set->pools[pool].error.code ||
	    space >= set->pools[pool].n_spaces)
		return refuse(v, "FR-018", "F-DB-003",
			      "no such pool or space, or the pool is refused for reading");
	p = &set->pools[pool];
	s = &p->spaces[space];
	if (s->kind != 2)
		return refuse(v, "FR-010", "F-MAP-009",
			      "space %s is internal (kind %u)", s->name,
			      s->kind);
	ret = rw_pool_version(p, v);
	/* FR-019: the unit of every write and of the version 2 table */
	if (!ret && p->logical_sector != 512 && p->logical_sector != 4096)
		ret = refuse(v, "FR-019", "F-DB-004",
			     "logical sector size %llu",
			     (unsigned long long)p->logical_sector);
	if (!ret)
		ret = rw_layout(s, v);
	if (ret)
		return ret;
	/*
	 * FR-018: what 1.x refuses for reading. For a mirror the 1.x check
	 * of its dirty region table (marks, a torn slot, the table's copies
	 * differing) is left out: those states are what the read-write setup
	 * resolves (FR-040, FR-040a), and the table is checked slot by slot
	 * below (FR-016). Every other 1.x check stays.
	 */
	ret = sspaces_space_open(set, pool, space,
				 s->resiliency == SSPACES_MIRROR ?
				 SSPACES_OPEN_INTERNAL : 0, &r, &e);
	if (ret == -ENOMEM)
		return ret;
	if (ret)
		return refuse(v, "FR-018", "Principle II", "%s", e.msg);
	sspaces_space_close(r);
	ret = rw_database(p, v);
	if (!ret)
		ret = rw_members(p, s, v);
	if (!ret)
		ret = rw_store(set, p, s, v);
	if (!ret)
		ret = rw_copies(s, s->resiliency == SSPACES_SIMPLE ? "FR-015b" :
				"FR-015", v);
	if (!ret)
		ret = rw_children(set, pool, space, v);
	if (ret)
		return ret;
	v->granted = 1;
	snprintf(v->msg, sizeof(v->msg), "read-write granted for %s",
		 s->name);
	return 0;
}

/**
 * sspaces_rw_verdict_free() - free what sspaces_rw_check() filled in
 * @v: the verdict
 */
void sspaces_rw_verdict_free(struct sspaces_rw_verdict *v)
{
	sspaces_drt_free(&v->drt);
}
