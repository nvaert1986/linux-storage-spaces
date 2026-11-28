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

/**
 * ssc_parse() - parse and validate a table (version 1)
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
	if (next_u32(&a, &ver, ~0U) || ver != SSC_TABLE_VERSION) {
		fail(err, errlen, "table version");
		return -EINVAL;
	}
	if (next_u32(&a, &sp->res, 3) || next_u32(&a, &sp->columns, ~0U) ||
	    next_u32(&a, &sp->redundancy, ~0U) ||
	    next_u32(&a, &sp->copies, ~0U) ||
	    next_u64(&a, &sp->interleave) || next_u64(&a, &sp->group_bytes) ||
	    next_u64(&a, &sp->size) || next_u32(&a, &sp->thin, 1) ||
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

void ssc_free(struct ssc_space *sp)
{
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
		u64 vunit = off / sp->group_bytes * (sp->group_bytes / UNIT);
		u64 x = off % sp->group_bytes;
		u64 k = x / sp->interleave, in = x % sp->interleave;
		size_t n = (size_t)(sp->interleave - in);
		u32 first = group_first(sp, vunit);

		if (n > len)
			n = len;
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
			ret = read_piece(sp, io, scr, first, vunit,
					 (u32)(k % sp->columns),
					 (k / sp->columns) * sp->interleave + in,
					 dst, n, err, errlen);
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
