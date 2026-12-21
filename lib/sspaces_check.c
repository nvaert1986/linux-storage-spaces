// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_check.c - check a pool's metadata and redundancy (spec 004),
 * read-only. Findings go to a callback; the return value is an fsck-style
 * exit code.
 *
 * The redundancy check reads every row (or one in N) of every space whose
 * data is read, through the read path of spec 002, which compares every
 * present mirror copy and checks every parity row against P and Q: a read
 * that fails that way is an inconsistency at that row.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include "sspaces_int.h"

#define EXIT_DEGRADED	4	/* inconsistencies or a state to act on */
#define EXIT_UNCHECKED	8	/* something could not be checked */

struct ctx {
	sspaces_check_cb cb;
	void *user;
	int exit;
};

static void __printf(8, 9) report(struct ctx *c, int sev, int pool,
				  int space, int member, u64 off, u64 len,
				  const char *fmt, ...)
{
	struct sspaces_finding f = { sev, pool, space, member, off, len, NULL };
	char msg[SSPACES_MSG_LEN];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	f.msg = msg;
	if (sev == SSPACES_WARNING || sev == SSPACES_ERROR)
		c->exit |= EXIT_DEGRADED;
	if (sev == SSPACES_UNCHECKED)
		c->exit |= EXIT_UNCHECKED;
	c->cb(&f, c->user);
}

static bool wanted(const struct sspaces_pool *p, unsigned int i,
		   const char *want)
{
	const struct sspaces_space *s = &p->spaces[i];
	char g[SSPACES_GUID_STRLEN];

	if (s->kind != 2)
		return false;
	if (!want)
		return true;
	sspaces_guid_str(s->guid, g);
	return !strcmp(want, s->name) || !strcasecmp(want, g);
}

/* a drive by its name, else its serial number, else its GUID */
static const char *drive_label(const struct sspaces_drive *d, char *buf)
{
	if (d->name[0])
		return d->name;
	if (d->serial[0])
		return d->serial;
	sspaces_guid_str(d->guid, buf);
	return buf;
}

/* the extents a column record names: which member holds them */
static void check_store(struct ctx *c, const struct sspaces_set *set,
			const struct sspaces_pool *p, unsigned int pi,
			unsigned int si)
{
	const struct sspaces_space *s = &p->spaces[si];
	char g[SSPACES_GUID_STRLEN];
	struct sspaces_err err;
	struct ss_stale st;
	unsigned int i;

	if (ss_stale_load(set, p, s, &st, &err)) {
		report(c, err.code == -EINVAL ? SSPACES_ERROR :
		       SSPACES_UNCHECKED, (int)pi, (int)si, -1, 0, 0,
		       "metadata store: %s", err.msg);
		return;
	}
	for (i = 0; st.used && i < s->n_extents; i++) {
		const struct sspaces_extent *e = &s->extents[i];
		const struct sspaces_drive *d = &p->drives[e->drive];

		if (!ss_stale_has(&st, e))
			continue;
		report(c, SSPACES_WARNING, (int)pi, (int)si, d->member,
		       e->vunit * SSPACES_UNIT, s->group_units * SSPACES_UNIT,
		       "space %s: extent of group %llu column %u copy %u on drive %s is not in step (a column record): it is read from the other copies or parity",
		       s->name, (unsigned long long)e->vunit, e->column,
		       e->copy, drive_label(d, g));
	}
	ss_stale_free(&st);
}

/* the bytes of one row of data (parity: k pieces; else every column) */
static u64 row_bytes(const struct sspaces_space *s)
{
	u64 cols = s->resiliency == SSPACES_PARITY ?
		   s->columns - s->redundancy : s->columns;

	return cols * s->interleave;
}

/* a run of rows that failed the same way, reported as one finding */
struct bad_run {
	u64 off, len;
	int sev;
	char msg[SSPACES_MSG_LEN];
};

static void flush_run(struct ctx *c, struct bad_run *b, unsigned int pi,
		      unsigned int si)
{
	if (b->len)
		report(c, b->sev, (int)pi, (int)si, -1, b->off, b->len, "%s",
		       b->msg);
	b->len = 0;
}

/* read the rows from @from to @to (or one in N) */
static void check_range(struct ctx *c, struct sspaces_reader *r,
			const struct sspaces_space *s, unsigned int pi,
			unsigned int si, unsigned int sample, u8 *buf,
			u64 from, u64 to, struct bad_run *b)
{
	u64 rb = row_bytes(s), gb = s->group_units * SSPACES_UNIT;
	u64 nrows = gb / rb, off;

	for (off = from; off < to; off += rb) {
		u64 row = (off % gb) / rb, len = rb;
		struct sspaces_err err;
		int sev;

		if (sample > 1 && row % sample && row != 0 &&
		    row != nrows - 1)
			continue;
		if (len > to - off)
			len = to - off;
		if (!sspaces_read(r, off, buf, (size_t)len, &err))
			continue;
		/* copies or parity that differ: an inconsistency */
		sev = strstr(err.msg, "differ") ||
		      strstr(err.msg, "does not match") ?
		      SSPACES_ERROR : SSPACES_UNCHECKED;
		if (b->len && b->off + b->len == off && b->sev == sev) {
			b->len += len;
			continue;
		}
		flush_run(c, b, pi, si);
		b->off = off;
		b->len = len;
		b->sev = sev;
		snprintf(b->msg, sizeof(b->msg), "%s", err.msg);
	}
}

/*
 * read every row (or one in N) and report the rows that do not match; a
 * thin space only where it has extents: the rest reads as zeros and has
 * nothing to compare (review S2: a thin space may declare up to 2^60
 * bytes)
 */
static void check_rows(struct ctx *c, struct sspaces_reader *r,
		       const struct sspaces_space *s, unsigned int pi,
		       unsigned int si, unsigned int sample)
{
	u64 gb = s->group_units * SSPACES_UNIT;
	struct bad_run b = { 0 };
	unsigned int i = 0;
	u8 *buf = malloc(row_bytes(s));

	if (!buf) {
		report(c, SSPACES_UNCHECKED, (int)pi, (int)si, -1, 0, 0,
		       "space %s: out of memory", s->name);
		return;
	}
	if (!s->thin)
		check_range(c, r, s, pi, si, sample, buf, 0, s->size, &b);
	while (s->thin && i < s->n_extents) {
		u64 v = s->extents[i].vunit, from = v * SSPACES_UNIT;

		while (i < s->n_extents && s->extents[i].vunit == v)
			i++;
		if (from < s->size)
			check_range(c, r, s, pi, si, sample, buf, from,
				    s->size - from < gb ? s->size : from + gb,
				    &b);
	}
	flush_run(c, &b, pi, si);
	free(buf);
}

#define TABLE_COPIES	3	/* a mirror has two or three copies */

/* "count N (groups a b ...)" of one slot, into @b */
static void slot_text(char *b, size_t n, const struct ss_drt_slot *x)
{
	size_t at;
	unsigned int k;

	if (!x->valid) {
		snprintf(b, n, "not valid");
		return;
	}
	at = (size_t)snprintf(b, n, "count %u", x->count);
	for (k = 0; k < x->count && k < SS_DRT_SHOWN && at < n; k++)
		at += (size_t)snprintf(b + at, n - at, "%s%llu",
				       k ? " " : " (groups ",
				       (unsigned long long)x->groups[k]);
	if (x->count && at < n)
		snprintf(b + at, n - at, "%s)",
			 x->count > SS_DRT_SHOWN ? " ..." : "");
}

/*
 * 1.0.3: a mirror's dirty region table space is checked copy by copy,
 * not row by row through the compared read: after a power cut its copies
 * may differ (F-MAP-004), which is not damage. Each copy's two slots:
 * signature, count and CRC (a slot failing them: a warning); copies that
 * differ: a note naming each copy's marks and the marked groups.
 */
static void check_table(struct ctx *c, const struct sspaces_set *set,
			const struct sspaces_pool *p, unsigned int pi,
			unsigned int si)
{
	const struct sspaces_space *s = &p->spaces[si];
	const char *name = p->spaces[s->parent].name;
	struct ss_drt_slot slot[TABLE_COPIES][2], *first = NULL;
	char a[160], b[160], uni[200];
	bool ok[TABLE_COPIES] = { false }, differ = false;
	unsigned int k, n, i, j, copies = s->copies, n_g = 0;
	u64 g[2 * TABLE_COPIES * SS_DRT_SHOWN];
	size_t at = 0;
	struct sspaces_err err;

	if (copies > TABLE_COPIES)
		copies = TABLE_COPIES;
	for (k = 0; k < copies; k++) {
		if (ss_drt_read_copy(set, pi, si, (int)k, slot[k], &err))
			continue;	/* a missing member: reported already */
		ok[k] = true;
		for (n = 0; n < 2; n++)
			if (!slot[k][n].valid)
				report(c, SSPACES_WARNING, (int)pi, (int)si, -1,
				       0, 0,
				       "space %s: dirty region table copy %u slot %c is not valid (signature, count or CRC)",
				       name, k, n ? 'B' : 'A');
		if (!first)
			first = slot[k];
		else if (memcmp(first, slot[k], sizeof(slot[k])))
			differ = true;
	}
	if (!differ)
		return;
	for (k = 0; k < copies; k++) {
		if (!ok[k])
			continue;
		slot_text(a, sizeof(a), &slot[k][0]);
		slot_text(b, sizeof(b), &slot[k][1]);
		report(c, SSPACES_INFO, (int)pi, (int)si, -1, 0, 0,
		       "space %s: dirty region table copy %u: slot A %s, slot B %s",
		       name, k, a, b);
		/* the marked groups of every valid slot, each once */
		for (n = 0; n < 2; n++) {
			const struct ss_drt_slot *x = &slot[k][n];

			for (i = 0; x->valid && i < x->count &&
			     i < SS_DRT_SHOWN; i++) {
				for (j = 0; j < n_g && g[j] != x->groups[i]; j++)
					;
				if (j == n_g)
					g[n_g++] = x->groups[i];
			}
		}
	}
	uni[0] = 0;
	for (j = 0; j < n_g && at < sizeof(uni); j++)
		at += (size_t)snprintf(uni + at, sizeof(uni) - at, "%s%llu",
				       j ? " " : "", (unsigned long long)g[j]);
	report(c, SSPACES_INFO, (int)pi, (int)si, -1, 0, 0,
	       "space %s: the copies of the dirty region table differ, as after a power cut during writes (F-MAP-004), not damage: marked groups %s",
	       name, n_g ? uni : "none");
}

/* a mirror's dirty region table space (kind 6, or kind 3 of a mirror) */
static bool is_table(const struct sspaces_pool *p, const struct sspaces_space *s)
{
	return s->parent >= 0 && (s->kind == 6 || s->kind == 3) &&
	       p->spaces[s->parent].resiliency == SSPACES_MIRROR;
}

static void check_space(struct ctx *c, const struct sspaces_set *set,
			const struct sspaces_pool *p, unsigned int pi,
			unsigned int si, const struct sspaces_check_opts *o)
{
	const struct sspaces_space *s = &p->spaces[si];
	unsigned int flags = s->kind == 2 ? 0 : SSPACES_OPEN_INTERNAL;
	struct sspaces_reader *r = NULL;
	struct sspaces_err err;

	check_store(c, set, p, pi, si);
	if (s->health == SSPACES_FAILED) {
		report(c, SSPACES_ERROR, (int)pi, (int)si, -1, 0, 0,
		       "space %s cannot be read: %s", s->name,
		       ss_copies_ok_tree(p, s) ?
		       "more drives missing than it tolerates" :
		       "an extent group has fewer copies than the space, more than twice as many, or one twice (G1)");
		return;
	}
	if (is_table(p, s)) {
		check_table(c, set, p, pi, si);
		return;
	}
	/* a mirror's dirty regions: a warning; its copies are compared below */
	if (s->resiliency == SSPACES_MIRROR && s->kind == 2) {
		if (sspaces_space_open(set, pi, si, 0, &r, &err) ==
		    -EOPNOTSUPP && strstr(err.msg, "dirty regions"))
			report(c, SSPACES_WARNING, (int)pi, (int)si, -1, 0, 0,
			       "%s", err.msg);
		sspaces_space_close(r);
		r = NULL;
	}
	if (sspaces_space_open(set, pi, si, flags | SSPACES_OPEN_CHECK, &r,
			       &err)) {
		report(c, SSPACES_UNCHECKED, (int)pi, (int)si, -1, 0, 0,
		       "space %s not checked: %s", s->name[0] ? s->name :
		       "(internal)", err.msg);
		return;
	}
	if (s->health == SSPACES_DEGRADED)
		report(c, SSPACES_INFO, (int)pi, (int)si, -1, 0, 0,
		       "space %s: where pieces are missing, the rows are rebuilt and cannot all be checked",
		       s->name[0] ? s->name : "(internal)");
	check_rows(c, r, s, pi, si, o ? o->sample : 1);
	sspaces_space_close(r);
}

/**
 * sspaces_check() - check the pools of a scan (spec 004), read-only
 * @set: the scan result
 * @opts: options, or NULL for a full check of every space
 * @cb: called for every finding
 * @ctx: passed to @cb
 *
 * Return: an fsck-style exit code: 0 consistent; 4 (bit) inconsistencies
 * or a degraded state found; 8 (bit) something could not be checked.
 */
int sspaces_check(const struct sspaces_set *set,
		  const struct sspaces_check_opts *opts, sspaces_check_cb cb,
		  void *ctx)
{
	struct ctx c = { cb, ctx, 0 };
	unsigned int i, j, k, n_checked = 0, n_pools = 0;

	for (i = 0; i < set->n_failed; i++)
		report(&c, SSPACES_UNCHECKED, -1, -1, -1, 0, 0, "%s",
		       set->failed[i].err.msg);
	for (i = 0; i < set->n_pools; i++) {
		const struct sspaces_pool *p = &set->pools[i];

		if (!p->error.code)
			n_pools++;
		if (p->error.code) {
			report(&c, p->error.code == -EINVAL ? SSPACES_ERROR :
			       SSPACES_UNCHECKED, (int)i, -1, -1, 0, 0, "%s",
			       p->error.msg);
			continue;
		}
		for (j = 0; j < p->n_members; j++) {
			const struct sspaces_member *m = &p->members[j];

			if (m->db_err.code)
				report(&c, SSPACES_ERROR, (int)i, -1, (int)j,
				       0, 0, "database copy left out: %s",
				       m->db_err.msg);
			if (m->drive < 0)
				report(&c, SSPACES_INFO, (int)i, -1, (int)j,
				       0, 0, "%s: not a member any more (retired)",
				       m->path);
			else if (m->db_old)
				report(&c, SSPACES_WARNING, (int)i, -1, (int)j,
				       0, 0, "%s: older database copy (%llu, pool %llu): %s",
				       m->path,
				       (unsigned long long)m->db_seq,
				       (unsigned long long)p->seq,
				       "it was away while the pool changed");
			else if (m->stale)
				report(&c, SSPACES_WARNING, (int)i, -1, (int)j,
				       0, 0, "%s: stale: it was away while the pool changed",
				       m->path);
		}
		for (j = 0; j < p->n_drives; j++) {
			char g[SSPACES_GUID_STRLEN];

			if (p->drives[j].member < 0)
				report(&c, SSPACES_WARNING, (int)i, -1, -1, 0,
				       0, "drive %s is missing",
				       drive_label(&p->drives[j], g));
		}
		for (j = 0; j < p->n_spaces; j++) {
			if (!wanted(p, j, opts ? opts->space : NULL))
				continue;
			n_checked++;
			check_space(&c, set, p, i, j, opts);
			/* the internal spaces needed to read it */
			for (k = 0; k < p->n_spaces; k++) {
				const struct sspaces_space *x = &p->spaces[k];

				if (x->parent == (int)j &&
				    (x->kind == 3 || x->kind == 6 ||
				     x->kind == 11))
					check_space(&c, set, p, i, k, opts);
			}
		}
	}
	/* review S5: a check of nothing is not "consistent" */
	if (opts && opts->space && !n_checked)
		report(&c, SSPACES_UNCHECKED, -1, -1, -1, 0, 0,
		       "no virtual disk named %s: nothing was checked",
		       opts->space);
	else if (!n_checked && n_pools)	/* not when every pool was refused (T5) */
		report(&c, SSPACES_INFO, -1, -1, -1, 0, 0,
		       "no virtual disk: only the pool metadata was checked");
	return c.exit;
}
