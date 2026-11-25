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
};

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
	unsigned int i;

	for (i = 0; i < p->n_drives; i++)
		if (p->drives[i].id == f->id ||
		    !memcmp(p->drives[i].guid, f->k[SS_K_GUID].p,
			    SSPACES_GUID_LEN))
			return refuse(p, -EINVAL, "drive record twice", f->id);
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
	unsigned int i;

	for (i = 0; i < p->n_spaces; i++)
		if (p->spaces[i].id == f->id)
			return refuse(p, -EINVAL, "space record twice", f->id);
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

static int space_by_id(const struct sspaces_pool *p, u64 id)
{
	unsigned int i;

	for (i = 0; i < p->n_spaces; i++)
		if (p->spaces[i].id == id)
			return (int)i;
	return -1;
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
			 const struct tier *tiers, unsigned int n_tiers,
			 struct used *used, unsigned int *n_used)
{
	u64 owner = f->k[SS_K_OWNER].v, dunit = f->k[SS_K_DUNIT].v;
	u64 vunit = f->k[SS_K_VUNIT].v;
	struct sspaces_extent *e;
	struct sspaces_space *s;
	struct sspaces_drive *d = NULL;
	unsigned int i;
	int si;

	if (f->id != 0)
		return refuse(p, -EINVAL, "extent with a record ID", f->id);
	si = space_by_id(p, owner);
	for (i = 0; si < 0 && i < n_tiers; i++)
		if (tiers[i].id == owner)
			si = space_by_id(p, tiers[i].parent);
	if (si < 0)
		return refuse(p, -EINVAL, "extent of an unknown owner", owner);
	s = &p->spaces[si];
	for (i = 0; i < p->n_drives; i++)
		if (p->drives[i].id == f->k[SS_K_DRIVE].v)
			d = &p->drives[i];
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
	e = realloc(s->extents, (s->n_extents + 1) * sizeof(*e));
	if (!e)
		return -ENOMEM;
	s->extents = e;
	e = &e[s->n_extents++];
	e->vunit = vunit;
	e->column = (u32)f->k[SS_K_COLUMN].v;
	e->copy = (u32)f->k[SS_K_COPY].v;
	e->drive = (unsigned int)(d - p->drives);
	e->dunit = dunit;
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
 * ss_space_health() - a space's health from its extents
 * @p: the pool
 * @s: the space (extents sorted)
 * @st: its extents not in step (F-MAP-014), or NULL
 *
 * Unhealthy when a group cannot be read from its readable extents;
 * Warning when an extent is not readable or lies on a stale member (one
 * that was away: its extents in step still read, but it is behind);
 * Healthy otherwise.
 */
void ss_space_health(const struct sspaces_pool *p, struct sspaces_space *s,
		     const struct ss_stale *st)
{
	unsigned int i, j, k;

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
		if ((s->resiliency == SSPACES_PARITY && missing > s->redundancy) ||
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
	u64 groups = (s->size + s->group_units * SSPACES_UNIT - 1) /
		     (s->group_units * SSPACES_UNIT);
	u64 gbytes = s->group_units * SSPACES_UNIT;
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
	struct tier *tiers = NULL;
	struct used *used = NULL;
	u64 *parents = NULL;
	struct ss_fields f;
	struct sspaces_err e;
	int ret = 0;

	for (i = 0; i < p->n_records; i++)
		n[p->records[i].type & 7]++;
	if (n[SS_REC_POOL] != 1)
		return refuse(p, -EINVAL, "not exactly one pool record",
			      n[SS_REC_POOL]), 0;
	if (n[SS_REC_COLUMN] || n[SS_REC_METADATA])
		return refuse(p, -EOPNOTSUPP,
			      "column or metadata records (never seen)", 0), 0;
	p->drives = calloc(n[SS_REC_DRIVE] + 1, sizeof(*p->drives));
	p->spaces = calloc(n[SS_REC_SPACE] + 1, sizeof(*p->spaces));
	parents = calloc(n[SS_REC_SPACE] + 1, sizeof(*parents));
	tiers = calloc(n[SS_REC_TIER] + 1, sizeof(*tiers));
	used = calloc(n[SS_REC_EXTENT] + 1, sizeof(*used));
	if (!p->drives || !p->spaces || !parents || !tiers || !used) {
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
			tiers[n_tiers].id = f.id;
			tiers[n_tiers++].parent = f.k[SS_K_PARENT].v;
			break;
		}
	}
	if (ret || p->error.code)
		goto out;
	/* parents of internal spaces (F-DB-006 field "parent") */
	for (i = 0; i < p->n_spaces; i++) {
		if (!parents[i])
			continue;
		p->spaces[i].parent = space_by_id(p, parents[i]);
		if (p->spaces[i].parent < 0) {
			refuse(p, -EINVAL, "space with an unknown parent",
			       p->spaces[i].id);
			goto out;
		}
	}
	for (i = 0; i < n_tiers; i++)
		if (space_by_id(p, tiers[i].parent) < 0) {
			refuse(p, -EINVAL, "tier of an unknown space",
			       tiers[i].id);
			goto out;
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
		ret = extent_record(p, &f, tiers, n_tiers, used, &n_used);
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
		p->members[i].stale = p->members[i].db_old;
	for (i = 0; !ret && !p->error.code && i < p->n_spaces; i++)
		ret = finish_space(p, &p->spaces[i]);
	if (!ret && !p->error.code) {
		ss_needed_health(p);
		ss_pool_health(p);
	}
out:
	free(parents);
	free(tiers);
	free(used);
	if (p->error.code) {
		/* a refused pool hands out nothing (sspaces.h) */
		ss_pool_clear(p);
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
	free(p->drives);
	free(p->spaces);
	free(p->name);
	p->drives = NULL;
	p->spaces = NULL;
	p->name = NULL;
	p->n_drives = 0;
	p->n_spaces = 0;
}
