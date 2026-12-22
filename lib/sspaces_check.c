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

/* per-copy readers of a mirror, for FR-088's agreement per copy */
static struct sspaces_reader *copy_r[SSPACES_MAX_COPIES];
static unsigned int n_copy_r;

#define AGREE_MAX	(16ULL << 20)	/* compared per run, from its start */
#define AGREE_CHUNK	(64U << 10)

/*
 * FR-088: for a run whose copies differ, whether each copy equals copy 0
 * (its first AGREE_MAX bytes), appended to @out
 */
static void agreement(const struct bad_run *b, char *out, size_t n)
{
	static u8 a[AGREE_CHUNK], x[AGREE_CHUNK];
	struct sspaces_err e;
	size_t at = 0;
	unsigned int cp;
	u64 o, end = b->off + (b->len < AGREE_MAX ? b->len : AGREE_MAX);

	out[0] = 0;
	for (cp = 1; cp < n_copy_r && at < n; cp++) {
		const char *how = "equals copy 0";

		for (o = b->off; o < end; o += AGREE_CHUNK) {
			size_t k = end - o < AGREE_CHUNK ? (size_t)(end - o) :
				   AGREE_CHUNK;

			if (sspaces_read(copy_r[0], o, a, k, &e) ||
			    sspaces_read(copy_r[cp], o, x, k, &e)) {
				how = "could not be compared";
				break;
			}
			if (memcmp(a, x, k)) {
				how = "differs from copy 0";
				break;
			}
		}
		at += (size_t)snprintf(out + at, n - at, "%scopy %u %s",
				       cp == 1 ? " (" : ", ", cp, how);
	}
	if (at && at < n)
		snprintf(out + at, n - at, ")");
}

static void flush_run(struct ctx *c, struct bad_run *b, unsigned int pi,
		      unsigned int si)
{
	char agree[160] = "";

	if (b->len && b->sev == SSPACES_ERROR && n_copy_r > 1)
		agreement(b, agree, sizeof(agree));
	if (b->len)
		report(c, b->sev, (int)pi, (int)si, -1, b->off, b->len,
		       "%s%s", b->msg, agree);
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

/* a dirty region table space: the child of kind 3 or 6 of a mirror */
static bool is_table(const struct sspaces_pool *p, unsigned int i)
{
	const struct sspaces_space *x = &p->spaces[i];

	return x->parent >= 0 && (x->kind == 3 || x->kind == 6) &&
	       p->spaces[x->parent].resiliency == SSPACES_MIRROR;
}

static const char *const why_name[] = {
	"valid", "torn or not a table (no SPACEDRT)", "invalid (count above 1021)",
	"invalid (CRC-32 wrong)", "not read (member missing or outside it)",
};

/*
 * spec 005 FR-042, FR-043: every slot of every copy of a mirror's table,
 * on its own; marks and bad slots with the advice
 */
static void check_table(struct ctx *c, const struct sspaces_set *set,
			const struct sspaces_pool *p, unsigned int pi,
			unsigned int si)
{
	const struct sspaces_space *s = &p->spaces[si];
	struct sspaces_drt d;
	struct sspaces_err err;
	unsigned int i, k, n = 0, t = 0, torn = 0;
	char list[160];

	for (i = 0; i < p->n_spaces; i++)
		if (is_table(p, i) && p->spaces[i].parent == (int)si) {
			t = i;
			n++;
		}
	if (n != 1) {
		report(c, SSPACES_UNCHECKED, (int)pi, (int)si, -1, 0, 0,
		       "space %s: %s", s->name, n ? "more than one dirty region table" :
		       "mirror without a dirty region table");
		return;
	}
	if (sspaces_drt_read(set, pi, si, t, &d, &err)) {
		report(c, SSPACES_UNCHECKED, (int)pi, (int)si, -1, 0, 0,
		       "space %s: dirty region table not read: %s", s->name,
		       err.msg);
		return;
	}
	for (i = 0; i < d.n_slots; i++) {
		const struct sspaces_drt_slot *x = &d.slots[i];
		size_t at = 0;

		list[0] = 0;
		for (k = 0; x->why == SSPACES_DRT_VALID && k < x->count &&
		     at < sizeof(list) - 24; k++)
			at += (size_t)snprintf(list + at, sizeof(list) - at,
					       "%s%llu", k ? " " : "",
					       (unsigned long long)x->entries[k]);
		if (x->why == SSPACES_DRT_VALID && k < x->count)
			snprintf(list + at, sizeof(list) - at, " ...");
		/*
		 * a slot on a missing member was not read: the read-write
		 * setup refuses (FR-013), it runs no resync, and the slot is
		 * not torn
		 */
		if (x->why == SSPACES_DRT_UNREAD)
			report(c, SSPACES_WARNING, (int)pi, (int)si, x->member,
			       0, 0,
			       "space %s: table copy %u slot %c: not read, its member is missing; read-write is refused until it is back (FR-013)",
			       s->name, x->copy, x->slot ? 'B' : 'A');
		else if (x->why != SSPACES_DRT_VALID && ++torn)
			report(c, SSPACES_WARNING, (int)pi, (int)si, x->member,
			       0, 0,
			       "space %s: table copy %u slot %c: %s; a read-write setup runs a full resync (FR-040a)",
			       s->name, x->copy, x->slot ? 'B' : 'A',
			       why_name[x->why]);
		else
			report(c, x->count ? SSPACES_WARNING : SSPACES_INFO,
			       (int)pi, (int)si, x->member, 0, 0,
			       "space %s: table copy %u slot %c: sequence %llu, count %u%s%s, Windows takes it: %s",
			       s->name, x->copy, x->slot ? 'B' : 'A',
			       (unsigned long long)x->seq, x->count,
			       x->count ? ", groups " : "", list,
			       x->picked < 0 ? "either (equal sequences)" :
			       x->picked ? "yes" : "no");
		if (x->n_unknown)
			report(c, SSPACES_ERROR, (int)pi, (int)si, x->member,
			       0, 0,
			       "space %s: table copy %u slot %c: %u entries name no extent group: read-write is refused, read-only works",
			       s->name, x->copy, x->slot ? 'B' : 'A',
			       x->n_unknown);
	}
	if (d.n_union || torn)
		report(c, SSPACES_WARNING, (int)pi, (int)si, -1, 0, 0,
		       "space %s: %u marked groups%s: their copies may differ until a read-write setup on Linux (sspaces-setup or sspaces-export with --read-write) or Windows brings them in step; after a crash of a Linux writer, set the pool up read-write on Linux once before Windows uses it",
		       s->name, d.n_union,
		       torn ? " and torn or invalid slots" : "");
	sspaces_drt_free(&d);
}

/* the read-write verdict of a virtual disk (FR-042, spec 005) */
static void check_verdict(struct ctx *c, const struct sspaces_set *set,
			  const struct sspaces_pool *p, unsigned int pi,
			  unsigned int si)
{
	struct sspaces_rw_verdict v;

	if (sspaces_rw_check(set, pi, si, &v) == -ENOMEM) {
		sspaces_rw_verdict_free(&v);
		return;
	}
	report(c, SSPACES_INFO, (int)pi, (int)si, -1, 0, 0,
	       "space %s: read-write verdict: %s", p->spaces[si].name,
	       v.granted ? "may be written" : v.msg);
	sspaces_rw_verdict_free(&v);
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
	/*
	 * a mirror's table: every slot of every copy on its own (spec 005,
	 * FR-042); the copies of the data are compared below, so the mirror
	 * is opened without the 1.x table check
	 */
	if (s->kind == 2 && s->resiliency != SSPACES_PARITY)
		check_verdict(c, set, p, pi, si);
	if (s->resiliency == SSPACES_MIRROR && s->kind == 2) {
		check_table(c, set, p, pi, si);
		flags = SSPACES_OPEN_INTERNAL;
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
	/* FR-088: per-copy readers to say which copy agrees with copy 0 */
	n_copy_r = 0;
	if (s->kind == 2 && s->resiliency == SSPACES_MIRROR) {
		struct sspaces_open_opts oo = { SSPACES_OPEN_INTERNAL, 0 };
		unsigned int k;

		for (k = 0; k < s->copies && k < SSPACES_MAX_COPIES; k++) {
			oo.copy = (int)k;
			if (sspaces_space_open2(set, pi, si, &oo, &copy_r[k],
						&err))
				break;
			n_copy_r++;
		}
	}
	check_rows(c, r, s, pi, si, o ? o->sample : 1);
	while (n_copy_r)
		sspaces_space_close(copy_r[--n_copy_r]);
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

				/* a table: reported per copy and slot */
				if (x->parent == (int)j && !is_table(p, k) &&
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
