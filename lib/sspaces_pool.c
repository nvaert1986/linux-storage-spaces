// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_pool.c - from the records of the chosen database copy to the
 * pool model (spec 001 phase 3): the pool, its drives matched to the
 * members given, its spaces with their layout, their extents grouped as
 * F-MAP-002 describes, and each space's health.
 *
 * Every value is checked against the facts before it is used; a pool
 * whose records do not fit them is refused as a whole (Principles II and
 * III).
 */
#include <stdio.h>
#include <stdlib.h>
#include "sspaces_int.h"

#define MAX_COLUMNS	64
#define MIN_INTERLEAVE	512

struct tier {
	u64 id;
	u64 parent;
	unsigned int ord;	/* record order: the first of an ID wins */
};

/*
 * IDs sorted once, looked up by binary search (review S12: a database of
 * up to 2^20 slots made the linear lookups per record quadratic)
 */
struct id_ix {
	u64 id;
	unsigned int i;
};

static int id_ix_cmp(const void *a, const void *b)
{
	const struct id_ix *x = a, *y = b;

	if (x->id != y->id)
		return x->id < y->id ? -1 : 1;
	return x->i < y->i ? -1 : x->i > y->i;
}

/* the first entry with @id, or -1 */
static int id_ix_find(const struct id_ix *ix, unsigned int n, u64 id)
{
	unsigned int lo = 0, hi = n;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (ix[mid].id < id)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < n && ix[lo].id == id ? (int)ix[lo].i : -1;
}

static int tier_cmp(const void *a, const void *b)
{
	const struct tier *x = a, *y = b;

	if (x->id != y->id)
		return x->id < y->id ? -1 : 1;
	return x->ord < y->ord ? -1 : x->ord > y->ord;
}

static int drive_guid_cmp(const void *a, const void *b)
{
	const struct sspaces_drive *const *x = a, *const *y = b;

	return memcmp((*x)->guid, (*y)->guid, SSPACES_GUID_LEN);
}

static int refuse(struct sspaces_pool *p, int code, const char *what,
		  unsigned long long id)
{
	char g[SSPACES_GUID_STRLEN];

	sspaces_guid_str(p->guid, g);
	return ss_fail(&p->error, code, "pool %s: %s (record %llu)", g, what,
		       id);
}

/* a big-endian UTF-16 string field as UTF-8; invalid units become U+FFFD */
static char *utf8(const struct ss_field *f)
{
	size_t n = f->len / 2, i, o = 0;
	char *s = malloc(n * 3 + 1);

	if (!s)
		return NULL;
	for (i = 0; i < n; i++) {
		u32 c = get_be16(f->p + 2 * i);

		if (c == 0)
			break;
		if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n) {
			u32 d = get_be16(f->p + 2 * i + 2);

			if (d >= 0xDC00 && d <= 0xDFFF) {
				c = 0x10000 + ((c - 0xD800) << 10) +
				    (d - 0xDC00);
				i++;
			} else {
				c = 0xFFFD;
			}
		} else if (c >= 0xD800 && c <= 0xDFFF) {
			c = 0xFFFD;
		}
		if (c < 0x80) {
			s[o++] = (char)c;
		} else if (c < 0x800) {
			s[o++] = (char)(0xC0 | c >> 6);
			s[o++] = (char)(0x80 | (c & 0x3F));
		} else if (c < 0x10000) {
			s[o++] = (char)(0xE0 | c >> 12);
			s[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
			s[o++] = (char)(0x80 | (c & 0x3F));
		} else {
			/* four bytes: needs n * 3 + 1 >= o + 4, as 2 units */
			s[o++] = (char)(0xF0 | c >> 18);
			s[o++] = (char)(0x80 | ((c >> 12) & 0x3F));
			s[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
			s[o++] = (char)(0x80 | (c & 0x3F));
		}
	}
	s[o] = 0;
	return s;
}

static int pool_record(struct sspaces_pool *p, const struct ss_fields *f)
{
	if (memcmp(f->k[SS_K_GUID].p, p->guid, SSPACES_GUID_LEN))
		return refuse(p, -EINVAL,
			      "pool record names another pool", f->id);
	/* F-MAP-001: the unit is 256 MiB; the field (H) must agree */
	if ((f->set & BIT(SS_K_UNIT)) && f->k[SS_K_UNIT].v != SSPACES_UNIT)
		return refuse(p, -EOPNOTSUPP, "unit size is not 256 MiB",
			      f->id);
	p->name = utf8(&f->k[SS_K_NAME]);
	if (!p->name)
		return -ENOMEM;
	p->version = (u32)f->k[SS_K_POOL_VERSION].v;
	p->logical_sector = f->k[SS_K_LSS].v;
	p->physical_sector = f->k[SS_K_PSS].v;
	return 0;
}

static int drive_record(struct sspaces_pool *p, const struct ss_fields *f)
{
	struct sspaces_drive *d = &p->drives[p->n_drives];

	/* the same ID or GUID twice: refused in ss_pool_build() */
	memset(d, 0, sizeof(*d));
	d->id = f->id;
	memcpy(d->guid, f->k[SS_K_GUID].p, SSPACES_GUID_LEN);
	d->name = utf8(&f->k[SS_K_NAME]);
	d->model = (f->set & BIT(SS_K_MODEL)) ? utf8(&f->k[SS_K_MODEL]) :
		   strdup("");
	d->serial = (f->set & BIT(SS_K_SERIAL)) ? utf8(&f->k[SS_K_SERIAL]) :
		    strdup("");
	d->size = f->k[SS_K_SIZE].v;
	d->data_size = f->k[SS_K_DATA_SIZE].v;
	d->flags = (u32)f->k[SS_K_DRIVE_FLAGS].v;
	d->member = -1;
	p->n_drives++;
	if (!d->name || !d->model || !d->serial)
		return -ENOMEM;
	if (d->data_size > d->size)
		return refuse(p, -EINVAL, "drive data area larger than the disk",
			      f->id);
	return 0;
}

static bool kind_known(u64 kind)
{
	/* F-MAP-009 */
	return kind == 1 || kind == 2 || kind == 3 || kind == 6 ||
	       kind == 10 || kind == 11;
}

/* the kinds whose data a reader reads: user space, journal, cache */
static bool read_kind(u64 kind)
{
	return kind == 2 || kind == 3 || kind == 11;
}

static int space_record(struct sspaces_pool *p, const struct ss_fields *f,
			u64 *parent_id)
{
	struct sspaces_space *s = &p->spaces[p->n_spaces];
	u64 res = f->k[SS_K_RESILIENCY].v, red = f->k[SS_K_REDUNDANCY].v;
	u64 cop = f->k[SS_K_COPIES].v, col = f->k[SS_K_COLUMNS].v;
	u64 il = f->k[SS_K_INTERLEAVE].v, ce = f->k[SS_K_COL_EXTENT].v;
	u64 prov = f->k[SS_K_PROVISIONING].v, data_cols, max_cop;

	/* the same ID twice: refused in ss_pool_build() */
	memset(s, 0, sizeof(*s));
	s->id = f->id;
	memcpy(s->guid, f->k[SS_K_GUID].p, SSPACES_GUID_LEN);
	s->name = utf8(&f->k[SS_K_NAME]);
	s->parent = -1;
	p->n_spaces++;
	if (!s->name)
		return -ENOMEM;
	if (!kind_known(f->k[SS_K_KIND].v))
		return refuse(p, -EOPNOTSUPP, "space of an unknown kind",
			      f->id);
	if (prov != 1 && prov != 2)
		return refuse(p, -EOPNOTSUPP, "space provisioning unknown",
			      f->id);
	if (f->k[SS_K_PARITY_GROUPS].v != 1)
		return refuse(p, -EOPNOTSUPP,
			      "space with more than one parity group", f->id);
	/*
	 * F-DB-006: resiliency, redundancy and copies go together. The
	 * spaces whose data is read (the user's space, the journal and the
	 * cache: kinds 2, 3, 11) have 2 or 3 mirror copies; the other
	 * internal spaces are mirrors on up to every member (kind 1: one copy
	 * per member, F-MAP-009) and are only listed.
	 */
	max_cop = read_kind(f->k[SS_K_KIND].v) ? 3 : SSPACES_MAX_MEMBERS;
	if (!((res == SSPACES_SIMPLE && red == 0 && cop == 1) ||
	      (res == SSPACES_MIRROR && cop >= 2 && cop <= max_cop &&
	       red == cop - 1) ||
	      (res == SSPACES_PARITY && (red == 1 || red == 2) && cop == 1))) {
		char m[96];

		snprintf(m, sizeof(m),
			 "space layout outside the facts (resiliency %llu, redundancy %llu, copies %llu)",
			 (unsigned long long)res, (unsigned long long)red,
			 (unsigned long long)cop);
		return refuse(p, -EOPNOTSUPP, m, f->id);
	}
	if (col == 0 || col > MAX_COLUMNS ||
	    (res == SSPACES_PARITY && col <= red))
		return refuse(p, -EOPNOTSUPP, "space column count", f->id);
	if (il < MIN_INTERLEAVE || ce == 0 || ce % SSPACES_UNIT ||
	    ce % il || ce > (1ULL << 50))
		return refuse(p, -EOPNOTSUPP,
			      "space interleave or column extent size", f->id);
	data_cols = res == SSPACES_PARITY ? col - red : col;
	s->kind = (u32)f->k[SS_K_KIND].v;
	s->size = f->k[SS_K_SIZE].v;
	s->thin = prov == 1;
	s->col_extent = ce;
	s->resiliency = (u32)res;
	s->redundancy = (u32)red;
	s->copies = (u32)cop;
	s->columns = (u32)col;
	s->interleave = il;
	s->store_index = f->k[SS_K_STORE_INDEX].v;
	s->group_units = data_cols * (ce / SSPACES_UNIT);
	s->health = SSPACES_HEALTHY;
	*parent_id = f->k[SS_K_PARENT].v;
	return 0;
}

/* the indexes built by ss_pool_build() for extent_record() */
struct pool_ix {
	const struct id_ix *spaces, *drives;
	const struct tier *tiers;	/* sorted by ID, then record order */
	unsigned int n_tiers;
};

static int tier_find(const struct pool_ix *x, u64 id)
{
	unsigned int lo = 0, hi = x->n_tiers;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (x->tiers[mid].id < id)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < x->n_tiers && x->tiers[lo].id == id ? (int)lo : -1;
}

static int ext_cmp(const void *a, const void *b)
{
	const struct sspaces_extent *x = a, *y = b;

	if (x->vunit != y->vunit)
		return x->vunit < y->vunit ? -1 : 1;
	if (x->column != y->column)
		return x->column < y->column ? -1 : 1;
	if (x->copy != y->copy)
		return x->copy < y->copy ? -1 : 1;
	return 0;
}

struct used {
	unsigned int drive;
	u64 start;
	u64 units;
};

static int used_cmp(const void *a, const void *b)
{
	const struct used *x = a, *y = b;

	if (x->drive != y->drive)
		return x->drive < y->drive ? -1 : 1;
	if (x->start != y->start)
		return x->start < y->start ? -1 : 1;
	return 0;
}

/* an extent record into its space (directly or through a tier) */
static int extent_record(struct sspaces_pool *p, const struct ss_fields *f,
			 const struct pool_ix *x, struct used *used,
			 unsigned int *n_used)
{
	u64 owner = f->k[SS_K_OWNER].v, dunit = f->k[SS_K_DUNIT].v;
	u64 vunit = f->k[SS_K_VUNIT].v;
	struct sspaces_extent *e;
	struct sspaces_space *s;
	struct sspaces_drive *d = NULL;
	int si, ti, di;

	if (f->id != 0)
		return refuse(p, -EINVAL, "extent with a record ID", f->id);
	si = id_ix_find(x->spaces, p->n_spaces, owner);
	if (si < 0) {
		ti = tier_find(x, owner);
		if (ti >= 0)
			si = id_ix_find(x->spaces, p->n_spaces,
					x->tiers[ti].parent);
	}
	if (si < 0)
		return refuse(p, -EINVAL, "extent of an unknown owner", owner);
	s = &p->spaces[si];
	di = id_ix_find(x->drives, p->n_drives, f->k[SS_K_DRIVE].v);
	if (di >= 0)
		d = &p->drives[di];
	if (!d)
		return refuse(p, -EINVAL, "extent on an unknown drive",
			      f->k[SS_K_DRIVE].v);
	if (f->k[SS_K_COLUMN].v >= s->columns ||
	    f->k[SS_K_COPY].v > UINT32_MAX)
		return refuse(p, -EINVAL, "extent column or copy", s->id);
	/* F-MAP-001: inside the drive's data area */
	if (dunit > d->data_size / SSPACES_UNIT ||
	    d->data_size - dunit * SSPACES_UNIT < s->col_extent)
		return refuse(p, -EINVAL, "extent past the drive's data area",
			      d->id);
	/* F-MAP-002: a group starts at a multiple of its size, in the space */
	if (vunit % s->group_units || vunit > s->size / SSPACES_UNIT ||
	    vunit * SSPACES_UNIT >= s->size)
		return refuse(p, -EINVAL, "extent group outside its space",
			      s->id);
	/* the array doubles when its count reaches a power of two */
	if (!(s->n_extents & (s->n_extents - 1))) {
		e = realloc(s->extents, (s->n_extents ? 2 * (size_t)s->n_extents
					 : 1) * sizeof(*e));
		if (!e)
			return -ENOMEM;
		s->extents = e;
	}
	e = &s->extents[s->n_extents++];
	e->vunit = vunit;
	e->column = (u32)f->k[SS_K_COLUMN].v;
	e->copy = (u32)f->k[SS_K_COPY].v;
	e->drive = (unsigned int)(d - p->drives);
	e->dunit = dunit;
	e->units = f->k[SS_K_LENGTH].v;
	used[*n_used].drive = e->drive;
	used[*n_used].start = dunit;
	used[*n_used].units = s->col_extent / SSPACES_UNIT;
	(*n_used)++;
	d->allocated += s->col_extent;
	return 0;
}

/*
 * can an extent be read: its drive present, its database current, and no
 * column record names it
 */
static bool readable(const struct sspaces_pool *p,
		     const struct sspaces_extent *e, const struct ss_stale *st)
{
	int m = p->drives[e->drive].member;

	return m >= 0 && !p->members[m].db_old && !(st && ss_stale_has(st, e));
}

/**
 * ss_copies_ok() - every group of a space that is read lists, per column,
 *	at least the space's copies and at most twice as many (a repair
 *	caught halfway: F-MAP-011, POOL-030), no copy number twice (review
 *	L2, S4; gaps in the numbers allowed, F-MAP-012); internal spaces are
 *	only listed
 * @s: the space (extents sorted)
 *
 * Return: true when the extents fit the copies (always for other kinds).
 */
bool ss_copies_ok(const struct sspaces_space *s)
{
	unsigned int i, j, k, n, a, b;
	u32 col, cp[6];

	if (!read_kind(s->kind))
		return true;
	for (i = 0; i < s->n_extents; i = j) {
		for (j = i; j < s->n_extents &&
		     s->extents[j].vunit == s->extents[i].vunit; j++)
			;
		for (col = 0; col < s->columns; col++) {
			for (k = i, n = 0; k < j; k++) {
				if (s->extents[k].column != col)
					continue;
				if (n < 6)
					cp[n] = s->extents[k].copy;
				n++;
			}
			if (n < s->copies || n > 2 * s->copies)
				return false;
			for (a = 0; a < n; a++)
				for (b = a + 1; b < n; b++)
					if (cp[a] == cp[b])
						return false;
		}
	}
	return true;
}

/**
 * ss_copies_ok_tree() - ss_copies_ok() for @s and the internal spaces
 *	needed to read it (its journal, cache or dirty region table, kinds
 *	3, 6, 11), whose health ss_needed_health() folds into @s (review T5)
 * @p: the pool
 * @s: one of its spaces
 *
 * Return: true when all of them fit their copies.
 */
bool ss_copies_ok_tree(const struct sspaces_pool *p,
		       const struct sspaces_space *s)
{
	unsigned int i;

	if (!ss_copies_ok(s))
		return false;
	for (i = 0; i < p->n_spaces; i++) {
		const struct sspaces_space *c = &p->spaces[i];

		if (c->parent == (int)(s - p->spaces) &&
		    (c->kind == 3 || c->kind == 6 || c->kind == 11) &&
		    !ss_copies_ok(c))
			return false;
	}
	return true;
}

/**
 * ss_space_health() - a space's health from its extents
 * @p: the pool
 * @s: the space (extents sorted)
 * @st: its extents not in step (F-MAP-014), or NULL
 *
 * Unhealthy when a group cannot be read from its readable extents, or
 * when a column of a space that is read has more or fewer extents than
 * the space's copies, or one copy number twice (the reader refuses such a
 * table, review L2; the numbers may have gaps, F-MAP-012);
 * Warning when an extent is not readable or lies on a stale member (one
 * that was away: its extents in step still read, but it is behind);
 * Healthy otherwise.
 */
void ss_space_health(const struct sspaces_pool *p, struct sspaces_space *s,
		     const struct ss_stale *st)
{
	unsigned int i, j, k;
	bool bad = !ss_copies_ok(s);

	s->health = SSPACES_HEALTHY;
	for (i = 0; i < s->n_extents; i = j) {
		u64 v = s->extents[i].vunit;
		unsigned int missing = 0, lost = 0;
		u32 col;

		for (j = i; j < s->n_extents && s->extents[j].vunit == v; j++)
			;
		for (col = 0; col < s->columns; col++) {
			bool one = false, gone = false;

			for (k = i; k < j; k++) {
				const struct sspaces_extent *e = &s->extents[k];
				int m = p->drives[e->drive].member;

				if (e->column != col)
					continue;
				if (readable(p, e, st))
					one = true;
				if (!readable(p, e, st) ||
				    p->members[m].stale)
					gone = true;
			}
			if (!one)
				missing++;
			if (gone)
				lost++;
		}
		if (bad ||
		    (s->resiliency == SSPACES_PARITY && missing > s->redundancy) ||
		    (s->resiliency != SSPACES_PARITY && missing))
			s->health = SSPACES_FAILED;
		else if (lost && s->health == SSPACES_HEALTHY)
			s->health = SSPACES_DEGRADED;
	}
}

/**
 * ss_pool_health() - the pool's health as Windows reports it (F-DB-005):
 *	Warning when a drive whose flags say it holds a database copy has
 *	no present, current member; Healthy otherwise
 * @p: the pool
 */
void ss_pool_health(struct sspaces_pool *p)
{
	unsigned int i;

	p->health = SSPACES_HEALTHY;
	for (i = 0; i < p->n_drives; i++) {
		const struct sspaces_drive *d = &p->drives[i];

		if ((d->flags & SSPACES_DRIVE_HAS_DB) &&
		    (d->member < 0 || p->members[d->member].stale))
			p->health = SSPACES_DEGRADED;
	}
}

/**
 * ss_needed_health() - fold into each space the health of the internal
 *	spaces needed to read it (its cache or journal, its dirty region
 *	table: kinds 3, 6, 11)
 * @p: the pool
 */
void ss_needed_health(struct sspaces_pool *p)
{
	unsigned int i;

	for (i = 0; i < p->n_spaces; i++) {
		const struct sspaces_space *c = &p->spaces[i];
		struct sspaces_space *s;

		if (c->parent < 0 ||
		    (c->kind != 3 && c->kind != 6 && c->kind != 11))
			continue;
		s = &p->spaces[c->parent];
		if (c->health > s->health)
			s->health = c->health;
	}
}

/*
 * group the extents (F-MAP-002), check that a fixed space has every group
 * and every group every column, and set the health
 */
static int finish_space(struct sspaces_pool *p, struct sspaces_space *s)
{
	u64 gbytes = s->group_units * SSPACES_UNIT;
	/* rounded up without s->size + gbytes - 1, which can wrap (L1) */
	u64 groups = s->size / gbytes + !!(s->size % gbytes);
	unsigned int i, j, k;

	if (s->n_extents)
		qsort(s->extents, s->n_extents, sizeof(*s->extents), ext_cmp);
	for (i = 0; i < s->n_extents; i = j) {
		u64 v = s->extents[i].vunit;
		u32 col;

		for (j = i; j < s->n_extents && s->extents[j].vunit == v; j++)
			;
		for (col = 0; col < s->columns; col++) {
			bool any = false;

			for (k = i; k < j; k++)
				if (s->extents[k].column == col)
					any = true;
			if (!any)
				return refuse(p, -EINVAL,
					      "extent group without a column",
					      s->id);
		}
		s->n_groups++;
		s->allocated += gbytes;
	}
	if (s->allocated > s->size)
		s->allocated = s->size;
	if (!s->thin && s->n_groups != groups)
		return refuse(p, -EINVAL, "fixed space with missing extent groups",
			      s->id);
	ss_space_health(p, s, NULL);
	return 0;
}

/* a tier record (F-DB-008): its ID, parent and the pairs of its tail */
static int tier_record(struct sspaces_pool *p, const struct sspaces_record *r,
		       const struct ss_fields *f)
{
	struct sspaces_tier *t = &p->tiers[p->n_tiers];
	unsigned int i;

	t->id = f->id;
	t->version = r->version;
	t->parent_id = f->k[SS_K_PARENT].v;
	t->parent = -1;
	t->pairs = calloc(f->n_pairs + 1, sizeof(*t->pairs));
	if (!t->pairs)
		return -ENOMEM;
	for (i = 0; i < f->n_pairs; i++) {
		t->pairs[i].start = get_be64(f->pairs + 16 * i);
		t->pairs[i].len = get_be64(f->pairs + 16 * i + 8);
	}
	t->n_pairs = f->n_pairs;
	p->n_tiers++;
	return 0;
}

/**
 * ss_pool_build() - the pool model from the chosen copy's records
 * @p: the pool; on a refusal its @error is set
 *
 * The helpers return the refusal code after setting @p->error; only
 * -ENOMEM is passed on.
 *
 * Return: 0 (also when the pool is refused) or -ENOMEM.
 */
int ss_pool_build(struct sspaces_pool *p)
{
	unsigned int i, n[8] = { 0 }, n_tiers = 0, n_used = 0;
	struct id_ix *six = NULL, *dix = NULL;
	struct sspaces_drive **dg = NULL;
	struct pool_ix x;
	struct tier *tiers = NULL;
	struct used *used = NULL;
	u64 *parents = NULL;
	struct ss_fields f;
	struct sspaces_err e;
	int ret = 0;

	for (i = 0; i < p->n_records; i++)
		n[p->records[i].type & 7]++;
	if (n[SS_REC_POOL] != 1) {
		refuse(p, -EINVAL, "not exactly one pool record",
		       n[SS_REC_POOL]);
		goto out;
	}
	if (n[SS_REC_COLUMN] || n[SS_REC_METADATA]) {
		refuse(p, -EOPNOTSUPP, "column or metadata records (never seen)",
		       0);
		goto out;
	}
	p->tiers = calloc(n[SS_REC_TIER] + 1, sizeof(*p->tiers));
	p->drives = calloc(n[SS_REC_DRIVE] + 1, sizeof(*p->drives));
	p->spaces = calloc(n[SS_REC_SPACE] + 1, sizeof(*p->spaces));
	parents = calloc(n[SS_REC_SPACE] + 1, sizeof(*parents));
	tiers = calloc(n[SS_REC_TIER] + 1, sizeof(*tiers));
	used = calloc(n[SS_REC_EXTENT] + 1, sizeof(*used));
	six = calloc(n[SS_REC_SPACE] + 1, sizeof(*six));
	dix = calloc(n[SS_REC_DRIVE] + 1, sizeof(*dix));
	dg = calloc(n[SS_REC_DRIVE] + 1, sizeof(*dg));
	if (!p->tiers || !p->drives || !p->spaces || !parents || !tiers ||
	    !used || !six ||
	    !dix || !dg) {
		ret = -ENOMEM;
		goto out;
	}
	/* pool, drives, spaces and tiers first; extents refer to them */
	for (i = 0; !ret && !p->error.code && i < p->n_records; i++) {
		const struct sspaces_record *r = &p->records[i];

		if (r->type == SS_REC_EXTENT)
			continue;
		if (ss_rec_decode(r, &f, &e)) {
			p->error = e;
			break;
		}
		switch (r->type) {
		case SS_REC_POOL:
			ret = pool_record(p, &f);
			break;
		case SS_REC_DRIVE:
			ret = drive_record(p, &f);
			break;
		case SS_REC_SPACE:
			ret = space_record(p, &f, &parents[p->n_spaces]);
			break;
		case SS_REC_TIER:
			/*
			 * F-DB-008: "a tier record whose parent is 0 belongs
			 * to no space and is ignored; it is not damage" (the
			 * pool-wide templates of New-StorageTier)
			 */
			if (!f.k[SS_K_PARENT].v)
				break;
			tiers[n_tiers].id = f.id;
			tiers[n_tiers].ord = n_tiers;
			tiers[n_tiers++].parent = f.k[SS_K_PARENT].v;
			ret = tier_record(p, r, &f);
			break;
		}
	}
	if (ret || p->error.code)
		goto out;
	/* sorted once: duplicates are neighbours, lookups binary searches */
	for (i = 0; i < p->n_spaces; i++) {
		six[i].id = p->spaces[i].id;
		six[i].i = i;
	}
	qsort(six, p->n_spaces, sizeof(*six), id_ix_cmp);
	for (i = 1; i < p->n_spaces; i++)
		if (six[i].id == six[i - 1].id) {
			refuse(p, -EINVAL, "space record twice", six[i].id);
			goto out;
		}
	for (i = 0; i < p->n_drives; i++) {
		dix[i].id = p->drives[i].id;
		dix[i].i = i;
		dg[i] = &p->drives[i];
	}
	qsort(dix, p->n_drives, sizeof(*dix), id_ix_cmp);
	qsort(dg, p->n_drives, sizeof(*dg), drive_guid_cmp);
	for (i = 1; i < p->n_drives; i++)
		if (dix[i].id == dix[i - 1].id ||
		    !drive_guid_cmp(&dg[i], &dg[i - 1])) {
			refuse(p, -EINVAL, "drive record twice",
			       dix[i].id == dix[i - 1].id ? dix[i].id :
			       dg[i]->id);
			goto out;
		}
	qsort(tiers, n_tiers, sizeof(*tiers), tier_cmp);
	x.spaces = six;
	x.drives = dix;
	x.tiers = tiers;
	x.n_tiers = n_tiers;
	/* parents of internal spaces (F-DB-006 field "parent") */
	for (i = 0; i < p->n_spaces; i++) {
		if (!parents[i])
			continue;
		p->spaces[i].parent = id_ix_find(six, p->n_spaces, parents[i]);
		if (p->spaces[i].parent < 0) {
			refuse(p, -EINVAL, "space with an unknown parent",
			       p->spaces[i].id);
			goto out;
		}
	}
	for (i = 0; i < n_tiers; i++)
		if (id_ix_find(six, p->n_spaces, tiers[i].parent) < 0) {
			refuse(p, -EINVAL, "tier of an unknown space",
			       tiers[i].id);
			goto out;
		}
	for (i = 0; i < p->n_tiers; i++)
		p->tiers[i].parent = id_ix_find(six, p->n_spaces,
						p->tiers[i].parent_id);
	/*
	 * a space owned through more than one tier is a tiered space whose
	 * read path is open (F-DB-008, Q-016): refused as before, by name
	 */
	for (i = 0; i < p->n_tiers; i++) {
		unsigned int j;

		for (j = i + 1; j < p->n_tiers; j++)
			if (p->tiers[j].parent == p->tiers[i].parent) {
				refuse(p, -EOPNOTSUPP,
				       "space with storage tiers (Q-016, its read path is open)",
				       p->tiers[i].parent_id);
				goto out;
			}
	}
	/* members to drives: by the drive GUID only (FR-001) */
	for (i = 0; i < p->n_members; i++) {
		unsigned int j;

		p->members[i].drive = -1;
		for (j = 0; j < p->n_drives; j++) {
			if (memcmp(p->drives[j].guid, p->members[i].drive_guid,
				   SSPACES_GUID_LEN))
				continue;
			p->members[i].drive = (int)j;
			p->drives[j].member = (int)i;
		}
	}
	for (i = 0; !ret && !p->error.code && i < p->n_records; i++) {
		if (p->records[i].type != SS_REC_EXTENT)
			continue;
		if (ss_rec_decode(&p->records[i], &f, &e)) {
			p->error = e;
			break;
		}
		ret = extent_record(p, &f, &x, used, &n_used);
	}
	if (ret || p->error.code)
		goto out;
	/* no two extents share a drive unit */
	if (n_used)
		qsort(used, n_used, sizeof(*used), used_cmp);
	for (i = 1; i < n_used; i++) {
		if (used[i].drive == used[i - 1].drive &&
		    used[i].start < used[i - 1].start + used[i - 1].units) {
			refuse(p, -EINVAL, "extents overlap on a drive",
			       p->drives[used[i].drive].id);
			goto out;
		}
	}
	for (i = 0; i < p->n_members; i++)
		/*
		 * a member whose database copy could not be read may be
		 * behind as well: still read, but Warning (review L4,
		 * owner 2026-11-27)
		 */
		p->members[i].stale = p->members[i].db_old ||
				      p->members[i].db_err.code;
	for (i = 0; !ret && !p->error.code && i < p->n_spaces; i++)
		ret = finish_space(p, &p->spaces[i]);
	if (!ret && !p->error.code) {
		ss_needed_health(p);
		ss_pool_health(p);
	}
out:
	free(six);
	free(dix);
	free(dg);
	free(parents);
	free(tiers);
	free(used);
	if (p->error.code) {
		/* a refused pool hands out nothing (sspaces.h) */
		ss_pool_clear(p);
		for (i = 0; i < p->n_members; i++)
			p->members[i].drive = -1;
		free(p->records);
		free(p->rec_data);
		p->records = NULL;
		p->rec_data = NULL;
		p->n_records = 0;
	}
	/* a refusal is in p->error; only running out of memory is returned */
	return ret == -ENOMEM ? ret : 0;
}

/**
 * ss_pool_clear() - free the model of a pool (on a refusal or at the end)
 * @p: the pool
 */
void ss_pool_clear(struct sspaces_pool *p)
{
	unsigned int i;

	for (i = 0; p->drives && i < p->n_drives; i++) {
		free(p->drives[i].name);
		free(p->drives[i].model);
		free(p->drives[i].serial);
	}
	for (i = 0; p->spaces && i < p->n_spaces; i++) {
		free(p->spaces[i].name);
		free(p->spaces[i].extents);
	}
	for (i = 0; p->tiers && i < p->n_tiers; i++)
		free(p->tiers[i].pairs);
	free(p->drives);
	free(p->spaces);
	free(p->tiers);
	free(p->name);
	p->drives = NULL;
	p->spaces = NULL;
	p->tiers = NULL;
	p->name = NULL;
	p->n_drives = 0;
	p->n_spaces = 0;
	p->n_tiers = 0;
}

/**
 * sspaces_space_children() - the internal spaces that serve a space
 * @p: the pool
 * @space: index of the space in @p->spaces
 * @out: indices of its child spaces (the spaces whose parent field names
 *	it, F-DB-006), in record order; each child's kind is its @kind
 *	(F-MAP-009, F-MAP-015)
 * @max: room in @out
 *
 * Return: the number of child spaces (more than @max when @out is short;
 * then only the first @max are stored).
 */
unsigned int sspaces_space_children(const struct sspaces_pool *p,
				    unsigned int space, unsigned int *out,
				    unsigned int max)
{
	unsigned int i, n = 0;

	for (i = 0; i < p->n_spaces; i++) {
		if (p->spaces[i].parent < 0 ||
		    (unsigned int)p->spaces[i].parent != space)
			continue;
		if (n < max)
			out[n] = i;
		n++;
	}
	return n;
}
