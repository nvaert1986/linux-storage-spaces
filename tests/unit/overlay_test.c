// SPDX-License-Identifier: GPL-2.0-only
/*
 * overlay_test.c - the write-back cache's line map (F-MAP-008) against a
 * model (invented data): thousands of line entries with drops,
 * reassignments, lines moved to another offset and sparse bitmaps of
 * encodings 1, 2 and 3, so that more than 100 lines are held at once.
 * This runs the map's table growth and rehash, its backward shift
 * deletion and the swap with the last entry on a drop (review 1.0.2).
 * Each seed is read with a checkpoint (plus newer pages, and an older
 * page that must not be applied) and without one (Q-015: empty map, type
 * 1 page in slot 0, pages from sequence 1).
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "sspaces_int.h"
#include "test.h"

#define LS		8192		/* line size: 2 data columns x 4 KiB */
#define NSECT		(LS / 512)
#define NL		192		/* lines in the cache */
#define ROWS		512		/* rows of the space that are used */
#define PSIZE		0x1000
#define NPAGES		96
#define LOGOFF		0x2000ULL
#define MAPOFF		(LOGOFF + NPAGES * PSIZE)
#define MAPSIZE		0x8000
#define DATAOFF		(MAPOFF + 2 * MAPSIZE)
#define CSIZE		(DATAOFF + (u64)NL * LS)
#define CK_SEQ		1000

static u8 img[CSIZE];
static const u8 nobm[1];
static u8 g[16];
static u64 rs;

/* the model: the line and the cached sectors of every row */
static int row_line[ROWS];
static u32 row_bm[ROWS];
static int line_row[NL];
static int live, max_live;

static u32 rnd(void)
{
	rs = rs * 6364136223846793005ULL + 1442695040888963407ULL;
	return (u32)(rs >> 33);
}

static void put(u8 *p, u64 v, int n)
{
	int i;

	for (i = 0; i < n; i++)
		p[i] = (u8)(v >> (8 * i));
}

static void guid_le(u8 *d)
{
	static const int o[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12,
				   13, 14, 15 };
	int i;

	for (i = 0; i < 16; i++)
		d[i] = g[o[i]];
}

/* one line entry at @b + *@off (room up to @cap); false when full */
static bool emit(u8 *b, size_t *off, size_t cap, u64 voff, u32 line,
		 u16 enc, const u8 *bm, u16 blen)
{
	size_t elen = ((size_t)blen + 0x17) & ~(size_t)7;

	if (*off + elen > cap)
		return false;
	memset(b + *off, 0, elen);
	put(b + *off, voff, 8);
	put(b + *off + 8, line, 4);
	put(b + *off + 12, enc, 2);
	put(b + *off + 14, blen, 2);
	memcpy(b + *off + 16, bm, blen);
	*off += elen;
	return true;
}

/* a random bitmap of @enc: its bytes in @bm, the cached sectors returned */
static u32 make_bitmap(u16 enc, u8 *bm, u16 *blen)
{
	u32 set = 0, s = 0, i;
	bool cached = rnd() % 2;

	*blen = 0;
	if (enc == 3)
		return (1U << NSECT) - 1;
	if (enc == 1) {		/* sparse: each sector in four */
		for (i = 0; i < NSECT; i++)
			if (rnd() % 4 == 0)
				set |= 1U << i;
		put(bm, set, NSECT / 8);
		*blen = NSECT / 8;
		return set;
	}
	/* runs, sometimes two of a kind in a row */
	while (s < NSECT) {
		u32 len = 1 + rnd() % 5, j;

		if (len > NSECT - s)
			len = NSECT - s;
		put(bm + *blen, (cached ? 0x8000 : 0) | len, 2);
		*blen += 2;
		for (j = 0; cached && j < len; j++)
			set |= 1U << (s + j);
		s += len;
		if (rnd() % 4)
			cached = !cached;
	}
	return set;
}

static int free_line(void)
{
	int t, l;

	for (t = 0; t < 8; t++) {
		l = (int)(rnd() % NL);
		if (line_row[l] < 0)
			return l;
	}
	for (l = 0; l < NL; l++)
		if (line_row[l] < 0)
			return l;
	return -1;
}

/*
 * one random entry into @b, applied to the model; @drops: allowed (not in
 * a checkpoint). False when it does not fit.
 */
static bool op(u8 *b, size_t *off, size_t cap, bool drops)
{
	int row = (int)(rnd() % ROWS), line;
	u64 voff = (u64)row * LS;
	u8 bm[2 * NSECT] = { 0 };
	u16 enc, blen;
	u32 set;

	line = -1;
	if (!drops || rnd() % 100 >= 25) {
		if (row_line[row] >= 0 && rnd() % 2)
			line = row_line[row];	/* the same line, new sectors */
		else
			line = free_line();	/* a new line for the offset */
	}
	if (line < 0) {			/* a drop, also when no line is free */
		if (!drops || !emit(b, off, cap, voff, 0xFFFFFFFF, 3, bm, 0))
			return false;
		if (row_line[row] >= 0) {
			line_row[row_line[row]] = -1;
			row_line[row] = -1;
			live--;
		}
		return true;
	}
	enc = (u16)(1 + rnd() % 3);
	set = make_bitmap(enc, bm, &blen);
	if (!emit(b, off, cap, voff, (u32)line, enc, bm, blen))
		return false;
	if (row_line[row] < 0)
		live++;
	else if (row_line[row] != line)
		line_row[row_line[row]] = -1;
	row_line[row] = line;
	line_row[line] = row;
	row_bm[row] = set;
	if (live > max_live)
		max_live = live;
	return true;
}

static void page_head(u8 *p, u64 seq, u32 type, u64 n)
{
	memcpy(p, "SPSLOT", 6);
	guid_le(p + 8);
	put(p + 0x18, 1, 4);
	put(p + 0x1C, PSIZE, 4);
	put(p + 0x20, type, 4);
	put(p + 0x28, seq, 8);
	put(p + 0x30, n, 8);
	put(p + 0x24, 0, 4);
	put(p + 0x24, sspaces_crc32(0, p, PSIZE), 4);
}

/* the cache of @seed; @fresh: without a checkpoint. Returns the pages. */
static int build(u64 seed, bool fresh)
{
	u64 seq = fresh ? 1 : CK_SEQ;
	int i, np, slot = 0;

	rs = seed * 7919 + 1;
	memset(img, 0, sizeof(img));
	for (i = 0; i < ROWS; i++)
		row_line[i] = -1;
	for (i = 0; i < NL; i++)
		line_row[i] = -1;
	live = 0;
	max_live = 0;
	memcpy(img, "SPCACHE", 8);
	guid_le(img + 8);
	put(img + 0x18, 1, 4);
	put(img + 0x1C, 0x60, 4);
	put(img + 0x28, 1, 8);
	put(img + 0x30, LOGOFF, 8);
	put(img + 0x38, PSIZE, 4);
	put(img + 0x3C, NPAGES, 4);
	put(img + 0x40, MAPOFF, 8);
	put(img + 0x48, MAPSIZE, 4);
	put(img + 0x4C, 2, 4);
	put(img + 0x50, DATAOFF, 8);
	put(img + 0x58, LS, 4);
	put(img + 0x5C, NL, 4);
	if (fresh) {
		/* slot 0: the type 1 page, its constant body (no line) */
		put(img + LOGOFF + 0x38, 8, 4);
		put(img + LOGOFF + 0x3C, 1, 4);
		page_head(img + LOGOFF, seq, 1, 1);
		slot = 1;
	} else {
		/* copy 1 holds the checkpoint; its entries assign only */
		u8 *m = img + MAPOFF + MAPSIZE;
		size_t eo = 0x50;
		u32 n = 0;

		while (n < 150 && op(m, &eo, MAPSIZE, false))
			n++;
		memcpy(m, "SPCHECK", 8);
		guid_le(m + 8);
		put(m + 0x18, 1, 4);
		put(m + 0x1C, 0x50, 4);
		put(m + 0x28, CK_SEQ, 8);
		put(m + 0x40, 0x50, 8);
		put(m + 0x48, eo - 0x50, 4);
		put(m + 0x4C, n, 4);
	}
	np = 30 + (int)(rnd() % 20);
	for (i = 0; i < np; i++, slot++) {
		u8 *p = img + LOGOFF + (u64)slot * PSIZE;
		size_t off = 0x38;
		u32 n = 0, want = 60 + rnd() % 120;

		while (n < want && op(p, &off, PSIZE, true))
			n++;
		page_head(p, ++seq, 0, n);
	}
	if (!fresh) {
		/*
		 * a page older than the checkpoint in the last slot: its
		 * entry (a line held by another offset) must not be applied
		 */
		u8 *p = img + LOGOFF + (u64)(NPAGES - 1) * PSIZE;
		size_t off = 0x38;

		for (i = 0; i < NL && line_row[i] < 0; i++)
			;
		emit(p, &off, PSIZE, (u64)(ROWS + 1) * LS, (u32)i, 3, nobm,
		     0);
		page_head(p, CK_SEQ - 3, 0, 1);
	}
	return slot;
}

/*
 * the overlay must cover exactly the model's cached sectors, each once and
 * from its line, in offset order (a run may come in pieces: encoding 2
 * can name two cached runs in a row)
 */
static bool same(const struct ss_overlay *o)
{
	static u32 cov[ROWS];
	u32 k;
	int r;

	memset(cov, 0, sizeof(cov));
	for (k = 0; k < o->n; k++) {
		const struct ss_ov_entry *e = &o->e[k];
		u64 row = e->voff / LS, sec = e->voff % LS / 512, j;

		if (k && e->voff < o->e[k - 1].voff)
			return false;
		if (row >= ROWS || row_line[row] < 0 || e->voff % 512 ||
		    !e->len || e->len % 512 || sec + e->len / 512 > NSECT ||
		    e->src != DATAOFF + (u64)row_line[row] * LS + sec * 512)
			return false;
		for (j = sec; j < sec + e->len / 512; j++) {
			if (cov[row] & (1U << j))
				return false;
			cov[row] |= 1U << j;
		}
	}
	for (r = 0; r < ROWS; r++)
		if (cov[r] != (row_line[r] < 0 ? 0 : row_bm[r]))
			return false;
	return true;
}

static int load(struct ss_overlay *o)
{
	struct sspaces_space s = { 0 };
	struct sspaces_reader *r;
	struct sspaces_err err;
	int ret;

	memcpy(s.guid, g, 16);
	s.name = "space1";
	s.size = 1ULL << 30;
	s.columns = 3;
	s.redundancy = 1;
	s.copies = 1;
	s.interleave = 4096;
	s.col_extent = 256ULL << 20;
	s.group_units = 2;
	s.resiliency = SSPACES_PARITY;
	r = ss_reader_mem(img, sizeof(img));
	if (!r)
		return -ENOMEM;
	ret = ss_cache_load(r, &s, o, &err);
	if (ret && getenv("OVERLAY_TEST_VERBOSE"))
		fprintf(stderr, "     (%s)\n", err.msg);
	sspaces_space_close(r);
	return ret;
}

static void test_model(void)
{
	struct ss_overlay o;
	int seed, fresh, most = 0;

	for (seed = 1; seed <= 12; seed++)
		for (fresh = 0; fresh < 2; fresh++) {
			build((u64)seed, fresh);
			if (max_live > most)
				most = max_live;
			CHECK(load(&o) == 0);
			CHECK(same(&o));
			ss_overlay_free(&o);
		}
	/* enough lines at once for the tables to grow several times */
	CHECK(most >= 100);
}

/*
 * F-MAP-008 (Q-013): a line given to an offset while another offset
 * still holds it (no drop between) is damage; appended after a model run
 */
static void test_line_still_held(void)
{
	struct ss_overlay o;
	int slot, row, other;

	slot = build(5, true);
	for (row = 0; row < ROWS && row_line[row] < 0; row++)
		;
	for (other = 0; other < ROWS && row_line[other] >= 0; other++)
		;
	CHECK(row < ROWS && other < ROWS);
	if (row < ROWS && other < ROWS) {
		u8 *p = img + LOGOFF + (u64)slot * PSIZE;
		size_t off = 0x38;

		emit(p, &off, PSIZE, (u64)other * LS, (u32)row_line[row], 3,
		     nobm, 0);
		page_head(p, (u64)slot + 1, 0, 1);
		CHECK(load(&o) == -EINVAL);
		ss_overlay_free(&o);
	}
}

int main(void)
{
	int i;

	for (i = 0; i < 16; i++)
		g[i] = (u8)(40 * 17 + i * 3 + 1);
	RUN(test_model);
	RUN(test_line_still_held);
	TEST_DONE("overlay_test");
}
