// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_core.c - the read engine shared by dm-sspaces and libsspaces
 * (spec 003): table parsing and validation, placement (F-MAP-001 to 003),
 * mirror copies compared (F-MAP-004), parity rows checked and rebuilt
 * (F-MAP-005, F-MAP-011, F-MAP-013), and the overlay of newer writes
 * (F-MAP-008, F-MAP-010) laid over the result.
 */
#include "sspaces_core.h"

#define UNIT		(256ULL << 20)
#define GF_POLY		0x13
#define CHUNK		512
#define PACKET		128

#define fail(err, len, ...)	snprintf(err, len, __VA_ARGS__)

/* --- GF(16), bit-sliced (F-MAP-013) --- */

u8 ssc_gf_mul(u8 a, u8 b)
{
	u8 r = 0;

	while (b) {
		if (b & 1)
			r ^= a;
		b >>= 1;
		a <<= 1;
		if (a & 0x10)
			a ^= GF_POLY;
	}
	return r & 0xF;
}

u8 ssc_gf_inv(u8 a)
{
	u8 x;

	for (x = 1; x < 16; x++)
		if (ssc_gf_mul(a, x) == 1)
			return x;
	return 0;
}

static unsigned int gf_weight(u8 c)
{
	unsigned int w = 0, b;
	u8 m = c;

	for (b = 0; b < 4; b++) {
		w += hweight8(m);
		m = ssc_gf_mul(m, 2);
	}
	return w;
}

/* c_j = (j + 1) / t, t the first candidate of lowest weight (F-MAP-013) */
int ssc_gf_coeffs(unsigned int k, u8 c[15])
{
	unsigned int best = ~0U, cand, j, w;
	u8 t, best_t = 1;

	if (k == 0 || k > 15)
		return -EOPNOTSUPP;
	for (cand = 0; cand <= k; cand++) {
		t = cand == 0 ? 1 : (u8)cand;
		w = 0;
		for (j = 0; j < k; j++)
			w += gf_weight(ssc_gf_mul((u8)(j + 1), ssc_gf_inv(t)));
		if (w < best) {
			best = w;
			best_t = t;
		}
	}
	for (j = 0; j < k; j++)
		c[j] = ssc_gf_mul((u8)(j + 1), ssc_gf_inv(best_t));
	return 0;
}

void ssc_gf_mul_piece(u8 *dst, const u8 *src, u8 c, size_t len, bool add)
{
	u8 m[4], tmp[CHUNK];
	size_t off, i;
	unsigned int b, o;

	for (b = 0; b < 4; b++)
		m[b] = ssc_gf_mul(c, (u8)(1 << b));
	for (off = 0; off < len; off += CHUNK) {
		const u8 *in = src + off;
		u8 *out = dst + off;

		memset(tmp, 0, sizeof(tmp));
		for (o = 0; o < 4; o++)
			for (b = 0; b < 4; b++) {
				if (!(m[b] & (1 << o)))
					continue;
				for (i = 0; i < PACKET; i++)
					tmp[o * PACKET + i] ^=
						in[b * PACKET + i];
			}
		if (add)
			for (i = 0; i < CHUNK; i++)
				out[i] ^= tmp[i];
		else
			memcpy(out, tmp, CHUNK);
	}
}

/* --- the table --- */

struct args {
	unsigned int argc;
	char **argv;
	unsigned int i;
};

static int next_u64(struct args *a, u64 *v)
{
	const char *s;
	u64 x = 0;

	if (a->i >= a->argc)
		return -EINVAL;
	s = a->argv[a->i++];
	if (!*s)
		return -EINVAL;
	for (; *s; s++) {
		if (*s < '0' || *s > '9' || x > (~0ULL - 9) / 10)
			return -EINVAL;
		x = x * 10 + (u64)(*s - '0');
	}
	*v = x;
	return 0;
}

static int next_u32(struct args *a, u32 *v, u32 max)
{
	u64 x;

	if (next_u64(a, &x) || x > max)
		return -EINVAL;
	*v = (u32)x;
	return 0;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

static int validate_v2(struct ssc_space *sp, char *err, size_t errlen);

/* an instance id: exactly 32 lower-case hex digits (FR-062) */
static int next_id(struct args *a, u8 id[SSC_ID_LEN])
{
	const char *h;
	u32 k;

	if (a->i >= a->argc)
		return -EINVAL;
	h = a->argv[a->i++];
	if (strlen(h) != 2 * SSC_ID_LEN)
		return -EINVAL;
	for (k = 0; k < SSC_ID_LEN; k++) {
		int hi = hexval(h[2 * k]), lo = hexval(h[2 * k + 1]);

		if (hi < 0 || lo < 0)
			return -EINVAL;
		id[k] = (u8)(hi << 4 | lo);
	}
	return 0;
}

/**
 * ssc_parse_copy() - parse a per-copy view's table, "1 <id> <copy>"
 *	(target sspaces-copy, FR-080, FR-081)
 * @argc: number of arguments
 * @argv: the arguments after the target name
 * @id: the instance id of its read-write instance
 * @copy: the copy number (below SSC_MAX_COPIES; the instance's copies
 *	are checked by the caller)
 * @err: message on failure
 * @errlen: its size
 *
 * Return: 0 or -EINVAL.
 */
int ssc_parse_copy(unsigned int argc, char **argv, u8 id[SSC_ID_LEN],
		   u32 *copy, char *err, size_t errlen)
{
	struct args a = { argc, argv, 0 };
	u32 ver;

	if (next_u32(&a, &ver, ~0U) || ver != 1) {
		fail(err, errlen, "view table version");
		return -EINVAL;
	}
	if (next_id(&a, id) || next_u32(&a, copy, SSC_MAX_COPIES - 1) ||
	    a.i != a.argc) {
		fail(err, errlen, "view table: <instance id> <copy>");
		return -EINVAL;
	}
	return 0;
}

/* version 2: the dirty region table copies and their kept bytes */
static int parse_drt(struct ssc_space *sp, struct args *a, char *err,
		     size_t errlen)
{
	u32 i, j, k;

	if (next_u32(a, &sp->n_drt, SSC_MAX_COPIES)) {
		fail(err, errlen, "table: dirty region table copies");
		return -EINVAL;
	}
	if (!sp->n_drt)
		return 0;
	sp->drt = ssc_calloc(sp->n_drt, sizeof(*sp->drt));
	if (!sp->drt) {
		fail(err, errlen, "out of memory");
		return -ENOMEM;
	}
	for (i = 0; i < sp->n_drt; i++) {
		struct ssc_drt_copy *d = &sp->drt[i];

		if (next_u32(a, &d->member, SSC_MAX_MEMBERS - 1) ||
		    next_u64(a, &d->slot[0]) || next_u64(a, &d->slot[1])) {
			fail(err, errlen, "table: dirty region table copy %u", i);
			return -EINVAL;
		}
		for (j = 0; j < 2; j++) {
			const char *h;

			if (a->i >= a->argc) {
				fail(err, errlen, "table: kept bytes missing");
				return -EINVAL;
			}
			h = a->argv[a->i++];
			if (!strcmp(h, "z"))
				continue;	/* zeros: d->kept[j] stays NULL */
			if (strlen(h) != 2 * (size_t)SSC_DRT_KEPT) {
				fail(err, errlen, "table: kept bytes length");
				return -EINVAL;
			}
			d->kept[j] = ssc_calloc(1, SSC_DRT_KEPT);
			if (!d->kept[j]) {
				fail(err, errlen, "out of memory");
				return -ENOMEM;
			}
			for (k = 0; k < SSC_DRT_KEPT; k++) {
				int hi = hexval(h[2 * k]), lo = hexval(h[2 * k + 1]);

				if (hi < 0 || lo < 0) {
					fail(err, errlen, "table: kept bytes digits");
					return -EINVAL;
				}
				d->kept[j][k] = (u8)(hi << 4 | lo);
			}
		}
	}
	return 0;
}

/**
 * ssc_parse() - parse and validate a table (version 1, or version 2 for
 *	read-write: no overlay, the dirty region table copies instead)
 * @sp: the space to fill; free it with ssc_free()
 * @argc: number of arguments
 * @argv: the arguments after the target name (member paths are taken
 *	only as present or "-" here; the caller opens the devices)
 * @err: message on failure
 * @errlen: its size
 *
 * Return: 0 or -EINVAL.
 */
int ssc_parse(struct ssc_space *sp, unsigned int argc, char **argv,
	      char *err, size_t errlen)
{
	struct args a = { argc, argv, 0 };
	u32 ver, i, j;
	u64 missing = 0;

	memset(sp, 0, sizeof(*sp));
	if (next_u32(&a, &ver, ~0U) ||
	    (ver != SSC_TABLE_VERSION && ver != SSC_TABLE_VERSION_RW)) {
		fail(err, errlen, "table version");
		return -EINVAL;
	}
	sp->version = ver;
	if (next_u32(&a, &sp->res, 3) || next_u32(&a, &sp->columns, ~0U) ||
	    next_u32(&a, &sp->redundancy, ~0U) ||
	    next_u32(&a, &sp->copies, ~0U) ||
	    next_u64(&a, &sp->interleave) || next_u64(&a, &sp->group_bytes) ||
	    next_u64(&a, &sp->size) || next_u32(&a, &sp->thin, 1) ||
	    /* version 2: the pool's logical sector size (FR-019) */
	    (ver == SSC_TABLE_VERSION_RW &&
	     (next_u32(&a, &sp->lss, 4096) ||
	      (sp->lss != 512 && sp->lss != 4096) ||
	      next_id(&a, sp->id))) ||
	    next_u32(&a, &sp->n_members, SSC_MAX_MEMBERS)) {
		fail(err, errlen, "table layout");
		return -EINVAL;
	}
	for (i = 0; i < sp->n_members; i++) {
		if (a.i >= a.argc) {
			fail(err, errlen, "table members");
			return -EINVAL;
		}
		if (!strcmp(a.argv[a.i++], "-"))
			missing |= 1ULL << i;
	}
	/* version 2: every member present (FR-013) */
	if (ver == SSC_TABLE_VERSION_RW && missing) {
		fail(err, errlen, "table: a missing member in a read-write table");
		return -EINVAL;
	}
	if (next_u32(&a, &sp->n_ext, SSC_MAX_EXTENTS)) {
		fail(err, errlen, "table extent count");
		return -EINVAL;
	}
	sp->ext = ssc_calloc(sp->n_ext ? sp->n_ext : 1, sizeof(*sp->ext));
	if (!sp->ext) {
		fail(err, errlen, "out of memory");	/* review L26 */
		return -ENOMEM;
	}
	for (i = 0; i < sp->n_ext; i++) {
		struct ssc_extent *e = &sp->ext[i];

		if (next_u64(&a, &e->vunit) ||
		    next_u32(&a, &e->column, ~0U) ||
		    next_u32(&a, &e->copy, ~0U) ||
		    next_u32(&a, &e->member, ~0U) ||
		    next_u64(&a, &e->off) || next_u32(&a, &e->state, 1)) {
			fail(err, errlen, "table extent %u", i);
			goto bad;
		}
		/* an extent on a member given as "-" is missing */
		if (e->member < sp->n_members && (missing >> e->member & 1))
			e->member = SSC_NO_MEMBER;
	}
	if (ver == SSC_TABLE_VERSION_RW) {
		int r = parse_drt(sp, &a, err, errlen);

		if (r == -ENOMEM)
			goto nomem;
		if (r)
			goto bad;
		if (a.i != a.argc) {
			fail(err, errlen, "table has %u extra arguments",
			     a.argc - a.i);
			goto bad;
		}
		if (ssc_validate(sp, err, errlen) ||
		    validate_v2(sp, err, errlen))
			goto bad;
		return 0;
	}
	if (next_u32(&a, &sp->n_ov, SSC_MAX_OVERLAY)) {
		fail(err, errlen, "table overlay count");
		goto bad;
	}
	sp->ov = ssc_calloc(sp->n_ov ? sp->n_ov : 1, sizeof(*sp->ov));
	if (!sp->ov)
		goto nomem;
	for (i = 0; i < sp->n_ov; i++) {
		struct ssc_ov *o = &sp->ov[i];

		if (next_u64(&a, &o->voff) || next_u32(&a, &o->len, ~0U) ||
		    next_u32(&a, &o->nsrc, SSC_MAX_COPIES) || !o->nsrc) {
			fail(err, errlen, "table overlay %u", i);
			goto bad;
		}
		for (j = 0; j < o->nsrc; j++)
			if (next_u32(&a, &o->member[j], ~0U) ||
			    next_u64(&a, &o->off[j])) {
				fail(err, errlen, "table overlay %u source", i);
				goto bad;
			}
		for (j = 0; j < o->nsrc; j++)
			if (o->member[j] < sp->n_members &&
			    (missing >> o->member[j] & 1))
				o->member[j] = SSC_NO_MEMBER;
		if (next_u32(&a, &o->phase, SSC_SECTOR - 1) ||
		    next_u32(&a, &o->tail, ~0U)) {
			fail(err, errlen, "table overlay %u tails", i);
			goto bad;
		}
	}
	/* the tails: a count, then "-" or 4 hex digits per pair */
	if (next_u32(&a, &sp->n_tails, SSC_MAX_OVERLAY * 64) ||
	    a.i >= a.argc) {
		fail(err, errlen, "table tails");
		goto bad;
	}
	{
		const char *h = a.argv[a.i++];
		size_t n = strlen(h);

		if (!sp->n_tails ? strcmp(h, "-") :
		    n != (size_t)sp->n_tails * 4) {
			fail(err, errlen, "table tails length");
			goto bad;
		}
		sp->tails = ssc_calloc(sp->n_tails ? sp->n_tails * 2 : 1, 1);
		if (!sp->tails)
			goto nomem;
		for (i = 0; i < sp->n_tails * 2; i++) {
			int hi = hexval(h[2 * i]), lo = hexval(h[2 * i + 1]);

			if (hi < 0 || lo < 0) {
				fail(err, errlen, "table tails digits");
				goto bad;
			}
			sp->tails[i] = (u8)(hi << 4 | lo);
		}
	}
	if (a.i != a.argc) {
		fail(err, errlen, "table has %u extra arguments", a.argc - a.i);
		goto bad;
	}
	if (ssc_validate(sp, err, errlen))
		goto bad;
	return 0;
nomem:
	ssc_free(sp);
	fail(err, errlen, "out of memory");
	return -ENOMEM;
bad:
	ssc_free(sp);
	return -EINVAL;
}

/**
 * ssc_validate() - check a table's values against each other
 * @sp: the space (filled by ssc_parse() or by userspace directly)
 * @err: message on failure
 * @errlen: its size
 *
 * Return: 0 or -EINVAL.
 */
int ssc_validate(struct ssc_space *sp, char *err, size_t errlen)
{
	u64 dcols, col_ext, groups, g;
	u32 i, j, need;

	/* the parser's limits, for tables userspace fills in (review L10) */
	if (sp->n_members > SSC_MAX_MEMBERS || sp->n_ext > SSC_MAX_EXTENTS ||
	    sp->n_ov > SSC_MAX_OVERLAY || sp->n_tails > SSC_MAX_OVERLAY * 64) {
		fail(err, errlen, "table: more entries than a table holds");
		return -EINVAL;
	}
	if (sp->res < SSC_SIMPLE || sp->res > SSC_PARITY ||
	    !sp->columns || sp->columns > SSC_MAX_COLUMNS ||
	    !(sp->res == SSC_SIMPLE ? sp->redundancy == 0 && sp->copies == 1 :
	      sp->res == SSC_MIRROR ? sp->copies >= 2 &&
	      sp->copies <= SSC_MAX_COPIES && sp->redundancy == sp->copies - 1 :
	      (sp->redundancy == 1 || sp->redundancy == 2) &&
	      sp->copies == 1 && sp->columns > sp->redundancy)) {
		fail(err, errlen, "table layout outside the facts");
		return -EINVAL;
	}
	if (sp->interleave < SSC_MIN_INTERLEAVE ||
	    sp->interleave > SSC_MAX_INTERLEAVE ||
	    (sp->interleave & (sp->interleave - 1))) {
		fail(err, errlen, "table interleave");
		return -EINVAL;
	}
	dcols = sp->res == SSC_PARITY ? sp->columns - sp->redundancy :
		sp->columns;
	sp->k = (u32)dcols;
	if (sp->res == SSC_PARITY && ssc_gf_coeffs(sp->k, sp->coef)) {
		fail(err, errlen, "table: no Q coefficients");
		return -EINVAL;
	}
	/* a device-mapper target is counted in 512-byte sectors */
	if (!sp->group_bytes || sp->group_bytes % (dcols * UNIT) ||
	    sp->group_bytes / dcols > (1ULL << 50) || !sp->size ||
	    sp->size % SSC_SECTOR || sp->size > (1ULL << 60)) {
		fail(err, errlen, "table sizes");
		return -EINVAL;
	}
	col_ext = sp->group_bytes / dcols;
	if (col_ext % sp->interleave) {
		fail(err, errlen, "table column extent");
		return -EINVAL;
	}
	groups = (sp->size + sp->group_bytes - 1) / sp->group_bytes;
	/* extents: sorted, inside the space, every group with every column */
	for (i = 0; i < sp->n_ext; i++) {
		const struct ssc_extent *e = &sp->ext[i], *p = i ? e - 1 : NULL;

		/* size <= 2^60: units below 2^32, so vunit * UNIT cannot wrap */
		if (e->vunit >= (1ULL << 32) ||
		    (e->vunit * UNIT) % sp->group_bytes ||
		    e->vunit * UNIT >= sp->size || e->column >= sp->columns ||
		    (e->member >= sp->n_members && e->member != SSC_NO_MEMBER) ||
		    e->off > ~0ULL - col_ext ||
		    (p && (p->vunit > e->vunit ||
			   (p->vunit == e->vunit && (p->column > e->column ||
			    (p->column == e->column &&
			     p->copy >= e->copy)))))) {
			fail(err, errlen, "table extent %u", i);
			return -EINVAL;
		}
	}
	/*
	 * Group by group in the extent list (not one step per group: a thin
	 * space of 2^60 bytes has 2^31 groups, review S3): every group listed
	 * has each column with at least @copies extents (fewer drop the
	 * comparison) and at most twice that (review S4: thousands would
	 * multiply every read; a repair caught halfway lists the missing
	 * member's copy beside the rebuilt one, F-MAP-011, POOL-030), and a
	 * space that is not thin lists every group. The copy numbers may have
	 * gaps (F-MAP-012: no renumbering after a repair); the order check
	 * above keeps them distinct. Every present copy is read and compared,
	 * so an extra one cannot give other data, only an error.
	 */
	for (i = 0, g = 0; i < sp->n_ext;) {
		u64 v = sp->ext[i].vunit, at = v * UNIT / sp->group_bytes;
		u32 col, c;

		if (!sp->thin && at != g) {
			fail(err, errlen, "table: group %llu has no extents",
			     (unsigned long long)g);
			return -EINVAL;
		}
		g = at + 1;
		for (col = 0; col < sp->columns; col++) {
			for (c = 0; i < sp->n_ext && sp->ext[i].vunit == v &&
			     sp->ext[i].column == col; c++, i++)
				;
			if (c < sp->copies || c > 2 * sp->copies) {
				fail(err, errlen,
				     "table: group %llu column %u has %u extents for %u copies",
				     (unsigned long long)at, col, c, sp->copies);
				return -EINVAL;
			}
		}
		if (i < sp->n_ext && sp->ext[i].vunit == v) {
			fail(err, errlen, "table: group %llu has extra extents",
			     (unsigned long long)at);
			return -EINVAL;
		}
	}
	if (!sp->thin && g != groups) {
		fail(err, errlen, "table: group %llu has no extents",
		     (unsigned long long)g);
		return -EINVAL;
	}
	/* overlay: sorted, apart, inside the space, sources and tails valid */
	for (i = 0; i < sp->n_ov; i++) {
		const struct ssc_ov *o = &sp->ov[i];

		/* at most one row of data: a cache line, or a journal write */
		if (!o->len || o->len > (u64)sp->k * sp->interleave ||
		    o->voff > sp->size || o->len > sp->size - o->voff ||
		    !o->nsrc || o->nsrc > SSC_MAX_COPIES ||
		    o->phase >= SSC_SECTOR ||
		    (i && sp->ov[i - 1].voff + sp->ov[i - 1].len > o->voff)) {
			fail(err, errlen, "table overlay %u", i);
			return -EINVAL;
		}
		for (j = 0; j < o->nsrc; j++)
			if ((o->member[j] >= sp->n_members &&
			     o->member[j] != SSC_NO_MEMBER) ||
			    o->off[j] > ~0ULL - o->len) {
				fail(err, errlen, "table overlay %u source", i);
				return -EINVAL;
			}
		need = (o->phase + o->len - 1) / SSC_SECTOR + 1;
		if (o->tail != SSC_NO_TAILS &&
		    (o->tail > sp->n_tails || need > sp->n_tails - o->tail)) {
			fail(err, errlen, "table overlay %u tails", i);
			return -EINVAL;
		}
	}
	return 0;
}

/*
 * the version 2 checks (plan, "The read-write dm table"): simple or
 * mirror, no overlay, the logical sector size 512 or 4096 with the
 * interleave and every extent and slot whole sectors of it (FR-019),
 * every extent present and in step, every group with exactly one extent
 * per column and copy 0 to copies - 1, a mirror of one column with at
 * most 1021 groups and a table copy per copy, its slots 8 KiB, apart and
 * outside every data extent
 */
/* a data extent's place on its member, for the overlap check */
struct ext_key {
	u64 off;
	u32 member;
};

static bool key_lt(const struct ext_key *a, const struct ext_key *b)
{
	return a->member < b->member ||
	       (a->member == b->member && a->off < b->off);
}

static void sift_down(struct ext_key *k, u32 i, u32 n)
{
	struct ext_key t;
	u32 c;

	while ((c = 2 * i + 1) < n) {
		if (c + 1 < n && key_lt(&k[c], &k[c + 1]))
			c++;
		if (!key_lt(&k[i], &k[c]))
			return;
		t = k[i];
		k[i] = k[c];
		k[c] = t;
		i = c;
	}
}

/* heap sort: no libc in the core, and n log n for 2^22 extents */
static void sort_keys(struct ext_key *k, u32 n)
{
	struct ext_key t;
	u32 i;

	for (i = n / 2; i-- > 0;)
		sift_down(k, i, n);
	for (i = n; i-- > 1;) {
		t = k[0];
		k[0] = k[i];
		k[i] = t;
		sift_down(k, 0, i);
	}
}

/* version 2: no two data extents on one member overlap (review m4) */
static int extents_apart(const struct ssc_space *sp, u64 col_ext, char *err,
			 size_t errlen)
{
	struct ext_key *k;
	u32 i;
	int ret = 0;

	if (sp->n_ext < 2)
		return 0;
	k = ssc_calloc(sp->n_ext, sizeof(*k));
	if (!k) {
		fail(err, errlen, "out of memory");
		return -ENOMEM;
	}
	for (i = 0; i < sp->n_ext; i++) {
		k[i].off = sp->ext[i].off;
		k[i].member = sp->ext[i].member;
	}
	sort_keys(k, sp->n_ext);
	for (i = 1; i < sp->n_ext && !ret; i++)
		if (k[i].member == k[i - 1].member &&
		    k[i].off < k[i - 1].off + col_ext) {
			fail(err, errlen, "table: data extents overlap on member %u",
			     k[i].member);
			ret = -EINVAL;
		}
	ssc_kfree(k);
	return ret;
}

static int validate_v2(struct ssc_space *sp, char *err, size_t errlen)
{
	u64 col_ext = sp->group_bytes / sp->columns, groups = 0;
	u32 i, j, s, t, col, c;

	if ((sp->res != SSC_SIMPLE && sp->res != SSC_MIRROR) || sp->n_ov ||
	    sp->n_tails) {
		fail(err, errlen, "table: read-write is for simple and mirror spaces only");
		return -EINVAL;
	}
	if ((sp->lss != 512 && sp->lss != 4096) || sp->interleave % sp->lss) {
		fail(err, errlen, "table: logical sector size");
		return -EINVAL;
	}
	for (i = 0; i < sp->n_ext; i++)
		if (sp->ext[i].off % sp->lss) {
			fail(err, errlen, "table: extent %u not on a logical sector", i);
			return -EINVAL;
		}
	for (i = 0; i < sp->n_ext;) {
		u64 v = sp->ext[i].vunit;

		groups++;
		for (col = 0; col < sp->columns; col++)
			for (c = 0; c < sp->copies; c++, i++)
				if (i >= sp->n_ext || sp->ext[i].vunit != v ||
				    sp->ext[i].column != col ||
				    sp->ext[i].copy != c ||
				    sp->ext[i].member == SSC_NO_MEMBER ||
				    sp->ext[i].state != SSC_IN_STEP) {
					fail(err, errlen,
					     "table: group unit %llu is not one present extent in step per column and copy",
					     (unsigned long long)v);
					return -EINVAL;
				}
		if (i < sp->n_ext && sp->ext[i].vunit == v) {
			fail(err, errlen, "table: group unit %llu has extra extents",
			     (unsigned long long)v);
			return -EINVAL;
		}
	}
	if (extents_apart(sp, col_ext, err, errlen))
		return -EINVAL;
	if (sp->res == SSC_SIMPLE) {
		if (sp->n_drt) {
			fail(err, errlen, "table: a simple space has no dirty region table");
			return -EINVAL;
		}
		return 0;
	}
	if (sp->columns != 1 || groups > SSC_DRT_MAX ||
	    sp->n_drt != sp->copies) {
		fail(err, errlen, "table: mirror columns, group count or table copies");
		return -EINVAL;
	}
	for (i = 0; i < sp->n_drt; i++) {
		const struct ssc_drt_copy *d = &sp->drt[i];

		if (d->member >= sp->n_members) {
			fail(err, errlen, "table: table copy %u member", i);
			return -EINVAL;
		}
		for (s = 0; s < 2; s++) {
			u64 o = d->slot[s];

			if (o % sp->lss || o > ~0ULL - SSC_DRT_SLOT) {
				fail(err, errlen, "table: table copy %u slot offset", i);
				return -EINVAL;
			}
			/* apart from every data extent on its member */
			for (j = 0; j < sp->n_ext; j++) {
				const struct ssc_extent *e = &sp->ext[j];

				if (e->member == d->member &&
				    o < e->off + col_ext &&
				    e->off < o + SSC_DRT_SLOT) {
					fail(err, errlen,
					     "table: table copy %u slot overlaps a data extent", i);
					return -EINVAL;
				}
			}
			/* apart from every other slot on that member */
			for (j = 0; j < sp->n_drt; j++)
				for (t = 0; t < 2; t++) {
					u64 p = sp->drt[j].slot[t];

					if ((j == i && t == s) ||
					    sp->drt[j].member != d->member)
						continue;
					if (o < p + SSC_DRT_SLOT &&
					    p < o + SSC_DRT_SLOT) {
						fail(err, errlen,
						     "table: table slots overlap");
						return -EINVAL;
					}
				}
		}
	}
	return 0;
}

void ssc_free(struct ssc_space *sp)
{
	u32 i;

	for (i = 0; sp->drt && i < sp->n_drt; i++) {
		ssc_kfree(sp->drt[i].kept[0]);
		ssc_kfree(sp->drt[i].kept[1]);
	}
	ssc_kfree(sp->drt);
	sp->drt = NULL;
	sp->n_drt = 0;
	ssc_kfree(sp->ext);
	ssc_kfree(sp->ov);
	ssc_kfree(sp->tails);
	sp->ext = NULL;
	sp->ov = NULL;
	sp->tails = NULL;
}

int ssc_scratch_init(struct ssc_scratch *scr, const struct ssc_space *sp)
{
	memset(scr, 0, sizeof(*scr));
	scr->row = ssc_calloc(sp->columns, sp->interleave);
	scr->tmp[0] = ssc_calloc(1, sp->interleave);
	scr->tmp[1] = ssc_calloc(1, sp->interleave);
	scr->cmp = ssc_calloc(sp->columns, sp->interleave);
	if (!scr->row || !scr->tmp[0] || !scr->tmp[1] || !scr->cmp) {
		ssc_scratch_free(scr);
		return -ENOMEM;
	}
	return 0;
}

void ssc_scratch_free(struct ssc_scratch *scr)
{
	ssc_kfree(scr->row);
	ssc_kfree(scr->tmp[0]);
	ssc_kfree(scr->tmp[1]);
	ssc_kfree(scr->cmp);
	memset(scr, 0, sizeof(*scr));
}

/* --- reading --- */

/**
 * struct where - where one byte of the space lies (F-MAP-001, F-MAP-003)
 * @vunit: virtual unit of its extent group
 * @k: number of its piece in the group (data pieces, interleave each)
 * @in: offset in that piece
 * @n: bytes from there to the end of the piece, at most the length asked
 * @col: simple and mirror: the column of the piece
 * @coff: simple and mirror: the offset in that column's extent
 */
struct where {
	u64 vunit;
	u64 k;
	u64 in;
	size_t n;
	u32 col;
	u64 coff;
};

/* the placement both reads and writes use */
static void locate(const struct ssc_space *sp, u64 off, size_t len,
		   struct where *w)
{
	u64 x = off % sp->group_bytes;

	w->vunit = off / sp->group_bytes * (sp->group_bytes / UNIT);
	w->k = x / sp->interleave;
	w->in = x % sp->interleave;
	w->n = (size_t)(sp->interleave - w->in);
	if (w->n > len)
		w->n = len;
	w->col = (u32)(w->k % sp->columns);
	w->coff = (w->k / sp->columns) * sp->interleave + w->in;
}

static u32 group_first(const struct ssc_space *sp, u64 vunit)
{
	u32 lo = 0, hi = sp->n_ext;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (sp->ext[mid].vunit < vunit)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/*
 * @len bytes at @off of column @col's extents in the group from @first:
 * every readable copy must agree; -ENOENT when none could be read
 */
static int read_piece(const struct ssc_space *sp, const struct ssc_io *io,
		      struct ssc_scratch *scr, u32 first, u64 vunit, u32 col,
		      u64 off, u8 *dst, size_t len, char *err, size_t errlen)
{
	u32 i, got = 0;

	for (i = first; i < sp->n_ext && sp->ext[i].vunit == vunit; i++) {
		const struct ssc_extent *e = &sp->ext[i];

		if (e->column != col || e->member == SSC_NO_MEMBER ||
		    e->state != SSC_IN_STEP)
			continue;
		/* a member that fails a read counts as missing here */
		if (io->read(io->ctx, e->member, e->off + off,
			     got ? scr->cmp : dst, len))
			continue;
		if (got && memcmp(dst, scr->cmp, len)) {
			fail(err, errlen,
			     "copies differ at group unit %llu column %u offset %llu",
			     (unsigned long long)vunit, col,
			     (unsigned long long)off);
			return -EIO;
		}
		got++;
	}
	if (!got) {
		fail(err, errlen, "no copy of group unit %llu column %u",
		     (unsigned long long)vunit, col);
		return -ENOENT;
	}
	return 0;
}

static u8 *row_piece(const struct ssc_space *sp, struct ssc_scratch *scr,
		     u32 i)
{
	return scr->row + (size_t)i * sp->interleave;
}

static void xor_into(u8 *dst, const u8 *src, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		dst[i] ^= src[i];
}

static bool zero(const u8 *p, size_t n)
{
	while (n--)
		if (*p++)
			return false;
	return true;
}

/* check a row against its parity and rebuild what is missing */
static int solve_row(const struct ssc_space *sp, struct ssc_scratch *scr)
{
	size_t il = sp->interleave;
	u32 k = sp->k, j, a = 0, b = 0, nd = 0;
	bool dual = sp->redundancy == 2;
	bool p_gone = scr->missing & (1ULL << k);
	bool q_gone = dual && (scr->missing & (1ULL << (k + 1)));

	for (j = 0; j < k; j++)
		if (scr->missing & (1ULL << j)) {
			if (nd++)
				b = j;
			else
				a = j;
		}
	/* P' and Q': the parity plus every present data piece */
	memcpy(scr->tmp[0], row_piece(sp, scr, k), il);
	if (dual)
		memcpy(scr->tmp[1], row_piece(sp, scr, k + 1), il);
	for (j = 0; j < k; j++) {
		if (scr->missing & (1ULL << j))
			continue;
		xor_into(scr->tmp[0], row_piece(sp, scr, j), il);
		if (dual)
			ssc_gf_mul_piece(scr->tmp[1], row_piece(sp, scr, j),
					 sp->coef[j], il, true);
	}
	if (nd == 0)
		return ((!p_gone && !zero(scr->tmp[0], il)) ||
			(dual && !q_gone && !zero(scr->tmp[1], il))) ?
		       -EBADMSG : 0;
	if (nd == 1 && !p_gone) {
		memcpy(row_piece(sp, scr, a), scr->tmp[0], il);
		if (dual && !q_gone) {
			ssc_gf_mul_piece(scr->tmp[1], row_piece(sp, scr, a),
					 sp->coef[a], il, true);
			if (!zero(scr->tmp[1], il))
				return -EBADMSG;
		}
		return 0;
	}
	if (nd == 1 && p_gone && dual && !q_gone) {
		ssc_gf_mul_piece(row_piece(sp, scr, a), scr->tmp[1],
				 ssc_gf_inv(sp->coef[a]), il, false);
		return 0;
	}
	if (nd == 2 && dual && !p_gone && !q_gone) {
		ssc_gf_mul_piece(scr->tmp[1], scr->tmp[0], sp->coef[a], il,
				 true);
		ssc_gf_mul_piece(row_piece(sp, scr, b), scr->tmp[1],
				 ssc_gf_inv(sp->coef[a] ^ sp->coef[b]), il,
				 false);
		memcpy(row_piece(sp, scr, a), scr->tmp[0], il);
		xor_into(row_piece(sp, scr, a), row_piece(sp, scr, b), il);
		return 0;
	}
	return -EIO;
}

static int load_row(const struct ssc_space *sp, const struct ssc_io *io,
		    struct ssc_scratch *scr, u32 first, u64 vunit, u64 row,
		    char *err, size_t errlen)
{
	u32 n = sp->columns, i, nmiss = 0;
	int ret;

	if (scr->row_ok && scr->row_vunit == vunit && scr->row_num == row)
		return 0;
	scr->row_ok = false;
	scr->missing = 0;
	for (i = 0; i < n; i++) {
		u32 col = (u32)((sp->k * row + i) % n);

		ret = read_piece(sp, io, scr, first, vunit, col,
				 row * sp->interleave, row_piece(sp, scr, i),
				 sp->interleave, err, errlen);
		if (ret == -ENOENT) {
			scr->missing |= 1ULL << i;
			nmiss++;
			continue;
		}
		if (ret)
			return ret;
	}
	if (nmiss > sp->redundancy) {
		fail(err, errlen, "%u pieces of a row missing", nmiss);
		return -EIO;
	}
	ret = solve_row(sp, scr);
	if (ret == -EBADMSG) {
		fail(err, errlen,
		     "group unit %llu row %llu does not match its parity",
		     (unsigned long long)vunit, (unsigned long long)row);
		return -EIO;
	}
	if (ret) {
		fail(err, errlen, "a row has too many pieces missing");
		return ret;
	}
	scr->row_vunit = vunit;
	scr->row_num = row;
	scr->row_ok = true;
	return 0;
}

/* the newer bytes of the overlay over [off, off + len) of @buf */
static int apply_overlay(const struct ssc_space *sp, const struct ssc_io *io,
			 struct ssc_scratch *scr, u64 off, u8 *buf, size_t len,
			 char *err, size_t errlen)
{
	u32 lo = 0, hi = sp->n_ov, i, j;

	/* the first segment that ends after @off */
	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (sp->ov[mid].voff + sp->ov[mid].len <= off)
			lo = mid + 1;
		else
			hi = mid;
	}
	for (i = lo; i < sp->n_ov && sp->ov[i].voff < off + len; i++) {
		const struct ssc_ov *o = &sp->ov[i];
		u64 a = o->voff > off ? o->voff : off;
		u64 b = o->voff + o->len < off + len ? o->voff + o->len :
			off + len;
		u64 d = a - o->voff, n = b - a, p;
		u8 *dst = buf + (a - off);
		u32 got = 0;

		/* every readable source copy must agree */
		for (j = 0; j < o->nsrc; j++) {
			if (o->member[j] == SSC_NO_MEMBER)
				continue;
			if (io->read(io->ctx, o->member[j], o->off[j] + d,
				     got ? scr->cmp : dst, (size_t)n))
				continue;
			if (got && memcmp(dst, scr->cmp, (size_t)n)) {
				fail(err, errlen,
				     "the copies of newer data at %llu differ",
				     (unsigned long long)a);
				return -EIO;
			}
			got++;
		}
		if (!got) {
			fail(err, errlen, "no copy of newer data at %llu",
			     (unsigned long long)a);
			return -EIO;
		}
		/* the journal's sector tails (F-MAP-010) */
		if (o->tail == SSC_NO_TAILS)
			continue;
		for (p = d; p < d + n; p++) {
			u64 q = o->phase + p;

			if (q % SSC_SECTOR < SSC_SECTOR - 2)
				continue;
			dst[p - d] = sp->tails[2 * (o->tail + q / SSC_SECTOR) +
					       (q % SSC_SECTOR) -
					       (SSC_SECTOR - 2)];
		}
	}
	return 0;
}

/**
 * ssc_read() - read a range of the space
 * @sp: the space
 * @io: how to read its members
 * @scr: scratch buffers (one reader at a time)
 * @off: byte offset
 * @buf: destination
 * @len: length
 * @err: message on failure
 * @errlen: its size
 *
 * Return: 0; -EINVAL for a range outside the space; -EIO when the data
 * cannot be read with certainty.
 */
int ssc_read(const struct ssc_space *sp, const struct ssc_io *io,
	     struct ssc_scratch *scr, u64 off, void *buf, size_t len,
	     char *err, size_t errlen)
{
	u64 off0 = off;
	size_t len0 = len;
	u8 *dst = buf;
	int ret;

	if (off > sp->size || len > sp->size - off) {
		fail(err, errlen, "read past the end");
		return -EINVAL;
	}
	while (len) {
		struct where w;
		u64 vunit, k, in;
		size_t n;
		u32 first;

		locate(sp, off, len, &w);
		vunit = w.vunit;
		k = w.k;
		in = w.in;
		n = w.n;
		first = group_first(sp, vunit);
		if (first >= sp->n_ext || sp->ext[first].vunit != vunit) {
			if (!sp->thin) {
				fail(err, errlen,
				     "group unit %llu is not allocated",
				     (unsigned long long)vunit);
				return -EIO;
			}
			memset(dst, 0, n);
		} else if (sp->res == SSC_PARITY) {
			ret = load_row(sp, io, scr, first, vunit, k / sp->k,
				       err, errlen);
			if (ret)
				return ret;
			memcpy(dst, row_piece(sp, scr, (u32)(k % sp->k)) + in,
			       n);
		} else {
			ret = read_piece(sp, io, scr, first, vunit, w.col,
					 w.coff, dst, n, err, errlen);
			if (ret)
				return -EIO;
		}
		dst += n;
		off += n;
		len -= n;
	}
	return sp->n_ov ? apply_overlay(sp, io, scr, off0, buf, len0, err,
					errlen) : 0;
}

/**
 * ssc_table_args() - the arguments of @sp's table line after the target
 *	type, as sspaces_table() writes them and ssc_parse() reads them
 * @sp: the space
 *
 * Device-mapper splits a table line into an argv that it grows by doubling
 * a kmalloc'd array (dm_split_args()), which stops at 524,288 entries: a
 * space beyond SSC_TABLE_MAX_ARGS cannot be loaded in one table (review
 * S11).
 *
 * Return: the number of arguments.
 */
u64 ssc_table_args(const struct ssc_space *sp)
{
	u64 n = 10 + (u64)sp->n_members + 1 + 6 * (u64)sp->n_ext + 1 + 1 + 1;
	u32 i;

	for (i = 0; i < sp->n_ov; i++)
		n += 5 + 2 * (u64)sp->ov[i].nsrc;
	return n;
}

/* --- writes (spec 005) --- */

/**
 * ssc_write_plan_max() - the most pieces ssc_write_plan() gives for @len
 * @sp: the space
 * @len: length of the write
 *
 * Return: the size of the piece array the caller passes.
 */
u64 ssc_write_plan_max(const struct ssc_space *sp, size_t len)
{
	return ((u64)len / sp->interleave + 2) * sp->copies;
}

/* the first extent of group @vunit, or n_ext when the group has none */
static u32 group_of(const struct ssc_space *sp, u64 vunit)
{
	u32 first = group_first(sp, vunit);

	return first < sp->n_ext && sp->ext[first].vunit == vunit ? first :
	       sp->n_ext;
}

/**
 * ssc_write_plan() - the pieces of a write, per column and copy
 * @sp: a simple or mirror space without overlay
 * @off: byte offset
 * @len: length
 * @pc: the pieces, in the order of the range, every copy of a piece in
 *	turn (FR-021, FR-022: every copy of every column it touches)
 * @max: the size of @pc (ssc_write_plan_max())
 * @n: the number of pieces
 * @err: message on failure
 * @errlen: its size
 *
 * Placement is the one of ssc_read() (F-MAP-001, F-MAP-003, F-MAP-004).
 * Nothing is planned for a request any part of which lies in a group
 * without extents: a thin space fails it with -ENOSPC (FR-023).
 *
 * Return: 0; -EINVAL for a range outside the space, a space that is not
 * simple or mirror, an overlay, or a too small @pc; -ENOSPC as above;
 * -EIO for a column whose extents are not exactly one present copy in
 * step per copy number below @sp->copies.
 */
int ssc_write_plan(const struct ssc_space *sp, u64 off, size_t len,
		   struct ssc_wpiece *pc, u32 max, u32 *n, char *err,
		   size_t errlen)
{
	u64 g, last, b;
	u32 i, c;

	*n = 0;
	if ((sp->res != SSC_SIMPLE && sp->res != SSC_MIRROR) || sp->n_ov) {
		fail(err, errlen, "space not writable");
		return -EINVAL;
	}
	if (off > sp->size || len > sp->size - off) {
		fail(err, errlen, "write past the end");
		return -EINVAL;
	}
	if (!len)
		return 0;
	/* every group of the range first: nothing is planned on a failure */
	last = (off + len - 1) / sp->group_bytes;
	for (g = off / sp->group_bytes; g <= last; g++) {
		u64 vunit = g * (sp->group_bytes / UNIT);

		if (group_of(sp, vunit) == sp->n_ext) {
			fail(err, errlen, "group unit %llu is not allocated",
			     (unsigned long long)vunit);
			return sp->thin ? -ENOSPC : -EIO;
		}
	}
	for (b = 0; b < len;) {
		struct where w;
		u32 first;

		locate(sp, off + b, len - (size_t)b, &w);
		first = group_of(sp, w.vunit);
		for (i = first, c = 0; i < sp->n_ext &&
		     sp->ext[i].vunit == w.vunit; i++) {
			const struct ssc_extent *e = &sp->ext[i];
			struct ssc_wpiece *p;

			if (e->column != w.col)
				continue;
			if (e->member == SSC_NO_MEMBER ||
			    e->state != SSC_IN_STEP || e->copy != c) {
				fail(err, errlen,
				     "group unit %llu column %u copy %u not writable",
				     (unsigned long long)w.vunit, w.col, c);
				return -EIO;
			}
			if (*n >= max) {
				fail(err, errlen, "too many write pieces");
				return -EINVAL;
			}
			p = &pc[(*n)++];
			p->vunit = w.vunit;
			p->column = w.col;
			p->copy = c++;
			p->member = e->member;
			p->off = e->off + w.coff;
			p->len = (u32)w.n;
			p->boff = b;
		}
		if (c != sp->copies) {
			fail(err, errlen,
			     "group unit %llu column %u has %u copies, not %u",
			     (unsigned long long)w.vunit, w.col, c, sp->copies);
			return -EIO;
		}
		b += w.n;
	}
	return 0;
}

/* --- the dirty region table (spec 005, FR-016, FR-030 to FR-035) --- */

/**
 * ssc_crc32() - CRC-32 as zlib computes it (reflected, 0xEDB88320, the
 *	register and the result inverted)
 * @buf: the bytes
 * @len: their number
 *
 * Return: the CRC.
 */
u32 ssc_crc32(const void *buf, size_t len)
{
	const u8 *p = buf;
	u32 crc = ~0U;
	unsigned int b;

	while (len--) {
		crc ^= *p++;
		for (b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1)));
	}
	return ~crc;
}

static void put_le32(u8 *p, u32 v)
{
	unsigned int i;

	for (i = 0; i < 4; i++)
		p[i] = (u8)(v >> (8 * i));
}

static void put_le64(u8 *p, u64 v)
{
	unsigned int i;

	for (i = 0; i < 8; i++)
		p[i] = (u8)(v >> (8 * i));
}

/**
 * ssc_drt_build() - one table slot
 * @slot: SSC_DRT_SLOT bytes to fill
 * @entries: the entries
 * @n: their number, at most SSC_DRT_MAX
 * @kept: the SSC_DRT_KEPT bytes after the header as found (FR-035), or
 *	NULL for zeros: the bytes beyond the count come from there
 *
 * Signature "SPACEDRT", sequence 0 (the marking rule of FR-030), the
 * count, the CRC-32 of the first 0x18 + 8 x @n bytes with the CRC field
 * zero, then the entries; little-endian (FR-016).
 *
 * Return: 0, or -EINVAL for more than SSC_DRT_MAX entries.
 */
int ssc_drt_build(u8 *slot, const u64 *entries, u32 n, const u8 *kept)
{
	u32 i;

	if (n > SSC_DRT_MAX)
		return -EINVAL;
	memcpy(slot, "SPACEDRT", 8);
	put_le64(slot + 0x08, 0);
	put_le32(slot + 0x10, n);
	put_le32(slot + 0x14, 0);
	if (kept)
		memcpy(slot + SSC_DRT_HDR, kept, SSC_DRT_KEPT);
	else
		memset(slot + SSC_DRT_HDR, 0, SSC_DRT_KEPT);
	for (i = 0; i < n; i++)
		put_le64(slot + SSC_DRT_HDR + 8 * i, entries[i]);
	put_le32(slot + 0x14, ssc_crc32(slot, SSC_DRT_HDR + 8 * (size_t)n));
	return 0;
}

/**
 * ssc_drt_init() - the table state of a mirror: its existing groups, none
 *	marked; the caller fills @drt->n_copies and @drt->copy
 * @drt: the state to fill; free it with ssc_drt_free()
 * @sp: a validated mirror space
 *
 * Return: 0; -EINVAL for a space that is not a mirror or that has more
 * than SSC_DRT_MAX groups (FR-017); -ENOMEM.
 */
int ssc_drt_init(struct ssc_drt *drt, const struct ssc_space *sp)
{
	u32 i, n = 0;

	memset(drt, 0, sizeof(*drt));
	if (sp->res != SSC_MIRROR)
		return -EINVAL;
	for (i = 0; i < sp->n_ext; i++)
		if (!i || sp->ext[i].vunit != sp->ext[i - 1].vunit)
			if (++n > SSC_DRT_MAX)
				return -EINVAL;
	drt->grp = ssc_calloc(n ? n : 1, sizeof(*drt->grp));
	drt->entries = ssc_calloc(SSC_DRT_MAX, sizeof(u64));
	drt->next = ssc_calloc(SSC_DRT_MAX, sizeof(u64));
	if (!drt->grp || !drt->entries || !drt->next) {
		ssc_drt_free(drt);
		return -ENOMEM;
	}
	for (i = 0; i < sp->n_ext; i++)
		if (!i || sp->ext[i].vunit != sp->ext[i - 1].vunit)
			drt->grp[drt->n_groups++].vunit = sp->ext[i].vunit;
	return 0;
}

/**
 * ssc_drt_free() - free a table state and the kept bytes of its copies
 * @drt: the state from ssc_drt_init()
 */
void ssc_drt_free(struct ssc_drt *drt)
{
	u32 i;

	for (i = 0; i < SSC_MAX_COPIES; i++) {
		ssc_kfree(drt->copy[i].kept[0]);
		ssc_kfree(drt->copy[i].kept[1]);
	}
	ssc_kfree(drt->grp);
	ssc_kfree(drt->entries);
	ssc_kfree(drt->next);
	memset(drt, 0, sizeof(*drt));
}

/**
 * ssc_drt_find() - the index of group @vunit
 * @drt: the table state
 * @vunit: the group's number
 *
 * Return: the index, or -ENOENT for a group that does not exist.
 */
int ssc_drt_find(const struct ssc_drt *drt, u64 vunit)
{
	u32 lo = 0, hi = drt->n_groups;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (drt->grp[mid].vunit < vunit)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < drt->n_groups && drt->grp[lo].vunit == vunit ? (int)lo :
	       -ENOENT;
}

/**
 * ssc_drt_cand() - is group @g a removal candidate (FR-033)
 * @drt: the table state
 * @g: the group's index
 *
 * Return: true when it is marked, has no write in flight, and a flush to
 * every member completed after its last write.
 */
bool ssc_drt_cand(const struct ssc_drt *drt, u32 g)
{
	const struct ssc_drt_group *e = &drt->grp[g];

	return e->marked && !e->inflight && !e->pending;
}

/**
 * ssc_drt_want() - group @g is about to be written
 * @drt: the table state
 * @g: the group's index
 *
 * Return: 1 when a table write (SSC_DRT_MARK) must make the group durable
 * in the table first (FR-030), 0 when it is marked already.
 */
int ssc_drt_want(struct ssc_drt *drt, u32 g)
{
	struct ssc_drt_group *e = &drt->grp[g];

	/* a group a table write in progress removes counts as unmarked */
	if (e->marked && !(drt->busy && !e->next))
		return 0;
	e->want = 1;
	return 1;
}

static void drt_next_clear(struct ssc_drt *drt)
{
	u32 i;

	for (i = 0; i < drt->n_groups; i++)
		drt->grp[i].next = 0;
}

/**
 * ssc_drt_select() - the entries of the next table write, in @drt->next
 * @drt: the table state
 * @mode: SSC_DRT_MARK: the marked groups and the wanted ones;
 *	SSC_DRT_REMOVE: the marked groups that are not removal candidates
 *	(FR-032, FR-033); SSC_DRT_CLEAR: none (FR-034)
 *
 * Entries are existing groups only, each once and sorted (FR-031). A set
 * of one group gets the lowest other existing group added, or, in a space
 * with a single group, that group again, so a table that is not clean
 * has at least two entries. The caller builds the slots from @drt->next
 * with ssc_drt_build() and reports the end with ssc_drt_done(); until
 * then no other table write starts.
 *
 * Return: 0; -EBUSY while a table write is in progress, or for
 * SSC_DRT_CLEAR while a group is wanted or is not a removal candidate;
 * -EIO after a failure (FR-037); -EALREADY for SSC_DRT_MARK with nothing
 * wanted; -EAGAIN for SSC_DRT_REMOVE that would not change the table
 * (no candidate, or only one that FR-031 adds back); -ENOSPC for more
 * than SSC_DRT_MAX entries (FR-032: remove candidates first).
 */
int ssc_drt_select(struct ssc_drt *drt, enum ssc_drt_mode mode)
{
	u32 i, n = 0, want = 0, cand = 0, other;
	int ret;

	if (drt->busy)
		return -EBUSY;
	if (drt->failed)
		return -EIO;
	if (mode != SSC_DRT_MARK && mode != SSC_DRT_REMOVE &&
	    mode != SSC_DRT_CLEAR)
		return -EINVAL;
	for (i = 0; i < drt->n_groups; i++) {
		struct ssc_drt_group *e = &drt->grp[i];
		bool c = ssc_drt_cand(drt, i);

		want += e->want;
		cand += c;
		switch (mode) {
		case SSC_DRT_MARK:
			e->next = e->marked || e->want;
			break;
		case SSC_DRT_REMOVE:
			e->next = e->marked && !c;
			break;
		default:	/* SSC_DRT_CLEAR */
			e->next = 0;
			if (e->want || (e->marked && !c)) {
				drt_next_clear(drt);
				return -EBUSY;
			}
			break;
		}
		n += e->next;
	}
	ret = mode == SSC_DRT_MARK && !want ? -EALREADY :
	      mode == SSC_DRT_REMOVE && !cand ? -EAGAIN :
	      n > SSC_DRT_MAX ? -ENOSPC : 0;
	if (ret) {
		drt_next_clear(drt);
		return ret;
	}
	/* FR-031: at least two entries in a table that is not clean */
	if (n == 1 && drt->n_groups > 1) {
		other = drt->grp[0].next ? 1 : 0;
		drt->grp[other].next = 1;
		n++;
	}
	/* a removal whose only candidate comes back as the added group */
	for (i = 0; mode == SSC_DRT_REMOVE && i < drt->n_groups; i++)
		if (drt->grp[i].next != drt->grp[i].marked)
			break;
	if (mode == SSC_DRT_REMOVE && i == drt->n_groups) {
		drt_next_clear(drt);
		return -EAGAIN;
	}
	drt->n_next = 0;
	for (i = 0; i < drt->n_groups; i++)
		if (drt->grp[i].next)
			drt->next[drt->n_next++] = drt->grp[i].vunit;
	if (drt->n_next == 1)
		drt->next[drt->n_next++] = drt->next[0];
	drt->busy = 1;
	return 0;
}

/**
 * ssc_drt_done() - the table write of ssc_drt_select() ended
 * @drt: the table state
 * @err: 0 when both slots on every copy are durable (FR-030), else the
 *	error: the device then fails every further write (FR-037)
 */
void ssc_drt_done(struct ssc_drt *drt, int err)
{
	u32 i;

	drt->busy = 0;
	if (err) {
		drt->failed = 1;
		drt_next_clear(drt);
		return;
	}
	for (i = 0; i < drt->n_groups; i++) {
		struct ssc_drt_group *e = &drt->grp[i];

		e->marked = e->next;
		if (e->marked)
			e->want = 0;
		e->next = 0;
	}
	memcpy(drt->entries, drt->next, drt->n_next * sizeof(u64));
	drt->n_entries = drt->n_next;
}

/**
 * ssc_drt_write_begin() - a data write into group @g is issued
 * @drt: the table state
 * @g: the group's index
 *
 * Return: 0; -EAGAIN when the group is not durable in the table (FR-030:
 * mark it first) or a table write in progress removes it; -EIO after a
 * failure (FR-037).
 */
int ssc_drt_write_begin(struct ssc_drt *drt, u32 g)
{
	struct ssc_drt_group *e = &drt->grp[g];

	if (drt->failed)
		return -EIO;
	if (!e->marked || (drt->busy && !e->next))
		return -EAGAIN;
	e->inflight++;
	return 0;
}

/**
 * ssc_drt_write_end() - a data write into group @g completed on every copy
 * @drt: the table state
 * @g: the group's index
 * @err: its result; an error leaves the group marked for good (FR-036,
 *	FR-037)
 */
void ssc_drt_write_end(struct ssc_drt *drt, u32 g, int err)
{
	struct ssc_drt_group *e = &drt->grp[g];

	if (e->inflight)
		e->inflight--;
	e->pending = 1;
	e->last_end = drt->fseq;
	if (err) {
		drt->failed = 1;
		e->suspect = 1;
	}
}

/**
 * ssc_drt_set_suspect() - a failed request touched group @g (FR-084)
 * @drt: the table state
 * @g: the group's index
 *
 * Never cleared: the group's copies may differ for the rest of the
 * instance's life, and every per-copy view read of it fails.
 */
void ssc_drt_set_suspect(struct ssc_drt *drt, u32 g)
{
	drt->grp[g].suspect = 1;
}

/**
 * ssc_drt_suspect() - does a range overlap a suspect group (FR-084)
 * @drt: the table state
 * @sp: its space
 * @off: byte offset in the space
 * @len: length (0: no group)
 *
 * Return: true when any group of the range is suspect.
 */
bool ssc_drt_suspect(const struct ssc_drt *drt, const struct ssc_space *sp,
		     u64 off, u64 len)
{
	u64 g, last;
	int i;

	if (!len || !drt->grp)
		return false;
	last = (off + len - 1) / sp->group_bytes;
	for (g = off / sp->group_bytes; g <= last; g++) {
		i = ssc_drt_find(drt, g * (sp->group_bytes / UNIT));
		if (i >= 0 && drt->grp[i].suspect)
			return true;
	}
	return false;
}

/**
 * ssc_drt_n_suspect() - the number of suspect groups (FR-088)
 * @drt: the table state
 *
 * Return: the count.
 */
u32 ssc_drt_n_suspect(const struct ssc_drt *drt)
{
	u32 i, n = 0;

	for (i = 0; drt->grp && i < drt->n_groups; i++)
		n += drt->grp[i].suspect;
	return n;
}

/**
 * ssc_drt_flush_begin() - a flush to every member starts
 * @drt: the table state
 *
 * Return: the flush's number, for ssc_drt_flush_end().
 */
u64 ssc_drt_flush_begin(struct ssc_drt *drt)
{
	return ++drt->fseq;
}

/**
 * ssc_drt_flush_end() - flush @id completed on every member
 * @drt: the table state
 * @id: the number ssc_drt_flush_begin() gave
 * @err: its result
 *
 * Writes that completed before the flush started are durable now: their
 * groups may become removal candidates (FR-033).
 */
void ssc_drt_flush_end(struct ssc_drt *drt, u64 id, int err)
{
	u32 i;

	if (err) {
		drt->failed = 1;
		return;
	}
	for (i = 0; i < drt->n_groups; i++)
		if (drt->grp[i].pending && drt->grp[i].last_end < id)
			drt->grp[i].pending = 0;
}

/**
 * ssc_read_copy() - read a range of one copy of a mirror (FR-080): the
 *	bytes that copy holds at the places the read map gives (F-MAP-003,
 *	F-MAP-004), without comparing copies; zeros for a thin space's
 *	unallocated groups (F-MAP-002)
 * @sp: a simple or mirror space without overlay
 * @io: how to read its members
 * @copy: the copy number
 * @off: byte offset
 * @buf: destination
 * @len: length
 * @err: message on failure
 * @errlen: its size
 *
 * Return: 0; -EINVAL for a range outside the space, a space that is not
 * a mirror, or a copy number no extent of the space has; -EIO when the
 * copy's extent is missing, not in step or cannot be read.
 */
int ssc_read_copy(const struct ssc_space *sp, const struct ssc_io *io,
		  u32 copy, u64 off, void *buf, size_t len, char *err,
		  size_t errlen)
{
	u8 *dst = buf;
	u32 i;

	if (sp->res != SSC_MIRROR || sp->n_ov || copy >= sp->copies) {
		fail(err, errlen, "no copy %u of this space", copy);
		return -EINVAL;
	}
	if (off > sp->size || len > sp->size - off) {
		fail(err, errlen, "read past the end");
		return -EINVAL;
	}
	while (len) {
		struct where w;
		const struct ssc_extent *e = NULL;
		u32 first;

		locate(sp, off, len, &w);
		first = group_of(sp, w.vunit);
		for (i = first; i < sp->n_ext && sp->ext[i].vunit == w.vunit;
		     i++)
			if (sp->ext[i].column == w.col &&
			    sp->ext[i].copy == copy) {
				e = &sp->ext[i];
				break;
			}
		if (first == sp->n_ext) {
			if (!sp->thin) {
				fail(err, errlen, "group unit %llu is not allocated",
				     (unsigned long long)w.vunit);
				return -EIO;
			}
			memset(dst, 0, w.n);
		} else if (!e || e->member == SSC_NO_MEMBER ||
			   e->state != SSC_IN_STEP ||
			   io->read(io->ctx, e->member, e->off + w.coff, dst,
				    w.n)) {
			fail(err, errlen, "copy %u of group unit %llu cannot be read",
			     copy, (unsigned long long)w.vunit);
			return -EIO;
		}
		dst += w.n;
		off += w.n;
		len -= w.n;
	}
	return 0;
}
