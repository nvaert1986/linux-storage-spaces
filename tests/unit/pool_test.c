// SPDX-License-Identifier: GPL-2.0-only
/*
 * pool_test.c - the pool model (spec 001 T012, T013) on synthetic pools
 * (invented values): drives matched to members, spaces, tiers, extent
 * groups, health, and every refusal of the model's checks.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "build.h"
#include "sspaces.h"
#include "sspaces_core.h"
#include "test.h"

#define PART_SIZE	(64 * 1024)
#define MAXREC		40
#define UNIT		(256ULL << 20)

static uint8_t pool_g[16], drv[8][16], sg[8][16];

struct recs {
	struct body b[MAXREC];
	uint8_t type[MAXREC];
	uint8_t ver[MAXREC];
	int n;
};

static struct recs R;

static void r_reset(void)
{
	R.n = 0;
	bb_pool16(&R.b[R.n], pool_g, "examplepool");
	R.type[R.n] = 1;
	R.ver[R.n++] = 16;
}

static void r_drive(int i)
{
	char name[16];

	snprintf(name, sizeof(name), "disk-%d", i);
	bb_drive8(&R.b[R.n], 10 + i, drv[i], name);
	R.type[R.n] = 2;
	R.ver[R.n++] = 8;
}

static void r_space(const struct sp17 *s)
{
	bb_space17(&R.b[R.n], s);
	R.type[R.n] = 3;
	R.ver[R.n++] = 17;
}

static void r_extent(uint64_t owner, uint64_t vunit, uint64_t col,
		     uint64_t copy, int drive, uint64_t dunit)
{
	bb_extent6(&R.b[R.n], owner, vunit, col, copy, 10 + drive, dunit);
	R.type[R.n] = 4;
	R.ver[R.n++] = 6;
}

static void r_tier(uint64_t id, uint64_t parent)
{
	bb_tier5(&R.b[R.n], id, parent);
	R.type[R.n] = 6;
	R.ver[R.n++] = 5;
}

static void r_tier_p(int version, uint64_t id, uint64_t parent,
		     const uint64_t *pairs, unsigned int n)
{
	bb_tier(&R.b[R.n], version, id, parent, pairs, n);
	R.type[R.n] = 6;
	R.ver[R.n++] = (uint8_t)version;
}

/* member @i of the pool: drive header, store header, every record */
static size_t part_size = PART_SIZE;

static void member(struct img *im, int i, uint64_t seq)
{
	int k;

	bi_init(im, part_size, 0);
	bi_drive_hdr(im, 3, pool_g, drv[i], 1);
	bi_store_hdr(im, pool_g, seq);
	for (k = 0; k < R.n; k++)
		bi_record(im, R.type[k], R.ver[k], &R.b[k]);
}

/* scan members @mask (bit i: member i) of the pool in R */
static struct sspaces_set *scan_members(unsigned int mask)
{
	struct img im[8];
	const uint8_t *bufs[8];
	size_t lens[8];
	struct sspaces_err err;
	struct sspaces_set *s;
	unsigned int i, n = 0;

	for (i = 0; i < 8; i++) {
		if (!(mask & (1U << i)))
			continue;
		member(&im[n], (int)i, 5);
		bufs[n] = im[n].buf;
		lens[n] = im[n].size;
		n++;
	}
	s = sspaces_scan_mem(bufs, lens, n, &err);
	for (i = 0; i < n; i++)
		bi_free(&im[i]);
	return s;
}

static int scan_err(unsigned int mask)
{
	struct sspaces_set *s = scan_members(mask);
	int e = !s ? 1 : s->n_failed ? s->failed[0].err.code :
		s->n_pools != 1 ? 2 : s->pools[0].error.code;

	if (e && s && s->n_pools == 1)
		fprintf(stderr, "     (%s)\n", s->pools[0].error.msg);
	sspaces_free(s);
	return e;
}

static struct sp17 sp(uint64_t id, uint8_t kind, uint8_t res,
		      uint64_t cols, uint64_t size)
{
	struct sp17 s = {
		.id = id, .guid = sg[id % 8], .name = "space1", .kind = kind,
		.size = size, .col_extent = UNIT, .resiliency = res,
		.redundancy = res == 3 ? 1 : res == 2 ? 1 : 0,
		.copies = res == 2 ? 2 : 1, .columns = cols, .il_log2 = 18,
	};
	return s;
}

static const struct sspaces_space *user_space(const struct sspaces_set *s)
{
	unsigned int i;

	if (!s || s->n_pools != 1 || s->pools[0].error.code)
		return NULL;
	for (i = 0; i < s->pools[0].n_spaces; i++)
		if (s->pools[0].spaces[i].kind == 2)
			return &s->pools[0].spaces[i];
	return NULL;
}

/* simple, 2 columns, 512 MiB: one group of two 256 MiB extents */
static void pool_simple(void)
{
	struct sp17 s = sp(100, 2, 1, 2, 2 * UNIT);

	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&s);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 1, 0, 1, 1);
}

static void test_simple(void)
{
	const struct sspaces_space *v;
	struct sspaces_set *s;

	pool_simple();
	s = scan_members(3);
	v = user_space(s);
	CHECK(v);
	if (v) {
		const struct sspaces_pool *p = &s->pools[0];

		CHECK(!strcmp(p->name, "examplepool") && p->version == 29);
		CHECK(p->logical_sector == 512 && p->physical_sector == 4096);
		CHECK(p->n_drives == 2 && p->n_spaces == 1);
		CHECK(!strcmp(p->drives[0].name, "disk-0"));
		CHECK(!strcmp(p->drives[1].model, "EXAMPLE DISK"));
		CHECK(p->drives[0].member >= 0 && p->drives[1].member >= 0);
		CHECK(p->drives[0].allocated == UNIT);
		CHECK(v->health == SSPACES_HEALTHY);
		CHECK(v->group_units == 2 && v->n_groups == 1);
		CHECK(v->allocated == 2 * UNIT && !v->thin);
		CHECK(v->interleave == 256 * 1024 && v->columns == 2);
		CHECK(v->n_extents == 2 && v->extents[1].column == 1);
		CHECK(!strcmp(v->name, "space1") && v->parent == -1);
	}
	sspaces_free(s);

	/* a column's drive is missing: a simple space cannot be read */
	s = scan_members(1);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_FAILED);
	CHECK(v && s->pools[0].drives[1].member == -1);
	sspaces_free(s);
}

static void test_mirror_parity(void)
{
	const struct sspaces_space *v;
	struct sspaces_set *s;
	struct sp17 m = sp(100, 2, 2, 1, UNIT);
	struct sp17 q = sp(100, 2, 3, 3, 2 * UNIT);
	struct sp17 d = sp(100, 2, 3, 4, 2 * UNIT);

	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&m);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 0, 1, 1, 1);
	s = scan_members(3);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_HEALTHY && v->copies == 2);
	sspaces_free(s);
	s = scan_members(2);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_DEGRADED);
	sspaces_free(s);

	/* review L2: a two-way mirror with only copy 0, or copy 0 twice */
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&m);
	r_extent(100, 0, 0, 0, 0, 1);
	s = scan_members(3);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_FAILED);
	sspaces_free(s);
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&m);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 0, 0, 1, 1);
	s = scan_members(3);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_FAILED);
	sspaces_free(s);
	/* F-MAP-011: a repair caught halfway, three records of two copies */
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&m);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 0, 1, 1, 1);
	r_extent(100, 0, 0, 2, 1, 3);
	s = scan_members(3);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_HEALTHY);
	sspaces_free(s);
	/* F-MAP-012: copies 1 and 2 after a repair, no copy 0 */
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&m);
	r_extent(100, 0, 0, 1, 0, 1);
	r_extent(100, 0, 0, 2, 1, 1);
	s = scan_members(3);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_HEALTHY);
	sspaces_free(s);

	/* single parity, 3 columns: one missing is degraded, two failed */
	r_reset();
	r_drive(0);
	r_drive(1);
	r_drive(2);
	r_space(&q);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 1, 0, 1, 1);
	r_extent(100, 0, 2, 0, 2, 1);
	s = scan_members(7);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_HEALTHY && v->group_units == 2);
	sspaces_free(s);
	s = scan_members(5);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_DEGRADED);
	sspaces_free(s);
	s = scan_members(4);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_FAILED);
	sspaces_free(s);

	/* dual parity, 4 columns: two missing is still degraded */
	d.redundancy = 2;
	d.size = 2 * UNIT;
	r_reset();
	r_drive(0);
	r_drive(1);
	r_drive(2);
	r_drive(3);
	r_space(&d);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 1, 0, 1, 1);
	r_extent(100, 0, 2, 0, 2, 1);
	r_extent(100, 0, 3, 0, 3, 1);
	s = scan_members(0x9);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_DEGRADED && v->redundancy == 2);
	sspaces_free(s);
	s = scan_members(0x8);
	v = user_space(s);
	CHECK(v && v->health == SSPACES_FAILED);
	sspaces_free(s);
}

/* spec 005 T002: tier records and child spaces (FR-011, FR-016) */
static void tiers_of(int version)
{
	static const uint64_t one[] = { 0, UNIT };
	static const uint64_t two[] = { 0, 1ULL << 30, 1ULL << 30, 4ULL << 30 };
	struct sp17 u = sp(100, 2, 2, 1, UNIT);
	struct sp17 t = sp(101, 6, 2, 1, UNIT);
	struct sp17 j = sp(102, 3, 2, 1, UNIT);
	const struct sspaces_pool *p;
	struct sspaces_set *s;
	unsigned int ch[4], n;

	t.name = "";
	t.parent = 100;
	j.name = "";
	j.parent = 100;
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&u);
	r_space(&t);
	r_space(&j);
	r_tier_p(version, 200, 101, one, 1);
	r_tier_p(version, 201, 100, two, 2);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 0, 1, 1, 1);
	r_extent(200, 0, 0, 0, 0, 2);
	r_extent(200, 0, 0, 1, 1, 2);
	r_extent(102, 0, 0, 0, 0, 3);
	r_extent(102, 0, 0, 1, 1, 3);
	s = scan_members(3);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	if (!s || s->n_pools != 1 || s->pools[0].error.code) {
		if (s && s->n_pools == 1)
			fprintf(stderr, "     (%s)\n", s->pools[0].error.msg);
		sspaces_free(s);
		return;
	}
	p = &s->pools[0];
	CHECK(p->n_tiers == 2);
	CHECK(p->tiers[0].id == 200 && p->tiers[0].version == version &&
	      p->tiers[0].parent_id == 101 && p->tiers[0].parent == 1 &&
	      p->tiers[0].n_pairs == 1 && p->tiers[0].pairs[0].start == 0 &&
	      p->tiers[0].pairs[0].len == UNIT);
	CHECK(p->tiers[1].id == 201 && p->tiers[1].parent == 0 &&
	      p->tiers[1].n_pairs == 2 &&
	      p->tiers[1].pairs[1].start == 1ULL << 30 &&
	      p->tiers[1].pairs[1].len == 4ULL << 30);
	/* the table space through its tier, the other child directly */
	CHECK(p->spaces[1].n_extents == 2 && p->spaces[2].n_extents == 2);
	n = sspaces_space_children(p, 0, ch, 4);
	CHECK(n == 2 && ch[0] == 1 && ch[1] == 2);
	CHECK(p->spaces[ch[0]].kind == 6 && p->spaces[ch[1]].kind == 3);
	CHECK(sspaces_space_children(p, 0, ch, 1) == 2 && ch[0] == 1);
	CHECK(sspaces_space_children(p, 1, ch, 4) == 0);
	CHECK(sspaces_space_children(p, 2, ch, 4) == 0);
	sspaces_free(s);
}

/* F-DB-008: template tiers (parent 0) are ignored; tiered spaces refused */
static void test_template_tiers(void)
{
	static const uint64_t one[] = { 0, 1ULL << 30 };
	const struct sspaces_space *v;
	struct sspaces_set *s;
	struct sp17 u = sp(100, 2, 1, 1, UNIT);

	r_reset();
	r_drive(0);
	r_space(&u);
	r_extent(100, 0, 0, 0, 0, 1);
	r_tier_p(5, 7, 0, NULL, 0);
	r_tier_p(5, 8, 0, NULL, 0);
	s = scan_members(1);
	v = user_space(s);
	CHECK(v && v->n_extents == 1);
	if (v)
		CHECK(s->pools[0].n_tiers == 0);
	sspaces_free(s);
	r_tier_p(4, 9, 0, NULL, 0);
	CHECK(scan_err(1) == 0);
	/* a space owned through two tiers: refused by name */
	r_tier_p(5, 19, 100, one, 1);
	r_tier_p(5, 20, 100, one, 1);
	CHECK(scan_err(1) == -EOPNOTSUPP);
}

static void test_tiers(void)
{
	static const uint64_t one[] = { 0, UNIT };
	struct sp17 u = sp(100, 2, 1, 1, UNIT);

	tiers_of(4);
	tiers_of(5);
	/* a pair count beyond the body refuses the record */
	r_reset();
	r_drive(0);
	r_space(&u);
	r_extent(100, 0, 0, 0, 0, 1);
	r_tier_p(5, 200, 100, one, 1);
	CHECK(scan_err(1) == 0);
	R.b[R.n - 1].n -= 8;
	CHECK(scan_err(1) == -EINVAL);
}

/*
 * spec 005 T007: a two-way mirror (groups 0 and 1) with a table space of
 * one 256 MiB extent per copy at drive unit 0 of members 0 and 1; the
 * images hold the data area up to that extent's end
 */
#define DRT_PART	((512ULL << 20) + UNIT)
#define DRT_A		(512ULL << 20)
#define DRT_B		(DRT_A + UNIT - SSC_DRT_SLOT)

static struct img drt_im[2];

static void drt_pool(void)
{
	struct sp17 u = sp(100, 2, 2, 1, 2 * UNIT);
	struct sp17 t = sp(101, 3, 2, 1, UNIT);

	t.name = "";
	t.parent = 100;
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&u);
	r_space(&t);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 0, 1, 1, 1);
	r_extent(100, 1, 0, 0, 0, 2);
	r_extent(100, 1, 0, 1, 1, 2);
	r_extent(101, 0, 0, 0, 0, 0);
	r_extent(101, 0, 0, 1, 1, 0);
	part_size = DRT_PART;
	member(&drt_im[0], 0, 5);
	member(&drt_im[1], 1, 5);
	part_size = PART_SIZE;
}

/* slot @slot of copy @copy: @n entries, sequence @seq */
static void drt_put(int copy, int slot, const u64 *e, u32 n, u64 seq,
		    const u8 *kept)
{
	u8 *s = drt_im[copy].buf + (slot ? DRT_B : DRT_A);
	u32 crc;

	CHECK(ssc_drt_build(s, e, n, kept) == 0);
	if (!seq)
		return;
	memcpy(s + 8, &seq, 8);	/* little-endian host */
	memset(s + 0x14, 0, 4);
	crc = sspaces_crc32(0, s, SSC_DRT_HDR + 8 * (size_t)n);
	memcpy(s + 0x14, &crc, 4);
}

static int drt_read(unsigned int n_members, struct sspaces_drt *d,
		    struct sspaces_set **out)
{
	const uint8_t *bufs[2] = { drt_im[0].buf, drt_im[1].buf };
	size_t lens[2] = { drt_im[0].size, drt_im[1].size };
	struct sspaces_err err;
	struct sspaces_set *s;
	int ret;

	s = sspaces_scan_mem(bufs, lens, n_members, &err);
	*out = s;
	if (!s || s->n_pools != 1 || s->pools[0].error.code)
		return -100;
	ret = sspaces_drt_read(s, 0, 0, 1, d, &err);
	if (ret)
		fprintf(stderr, "     (%s)\n", err.msg);
	return ret;
}

static void test_drt_slots(void)
{
	static u8 kept[SSC_DRT_KEPT];
	static const u64 e01[] = { 0, 1 }, e11[] = { 1, 1 }, e17[] = { 1, 7 };
	struct sspaces_drt d;
	struct sspaces_set *s;
	unsigned int i;

	drt_pool();
	/* clean: count 0, sequence 0 everywhere */
	for (i = 0; i < 4; i++)
		drt_put(i / 2, i % 2, NULL, 0, 0, NULL);
	CHECK(drt_read(2, &d, &s) == 0);
	CHECK(d.n_slots == 4 && !d.n_invalid && !d.n_unknown && !d.n_union);
	for (i = 0; i < d.n_slots; i++)
		CHECK(d.slots[i].why == SSPACES_DRT_VALID &&
		      d.slots[i].copy == i / 2 && d.slots[i].slot == i % 2 &&
		      d.slots[i].member == (int)(i / 2) &&
		      d.slots[i].count == 0 && d.slots[i].picked == -1);
	CHECK(d.slots[1].off == DRT_B);
	sspaces_drt_free(&d);
	sspaces_free(s);

	/* marks: the union over both slots of both copies; the picks */
	for (i = 0; i < sizeof(kept); i++)
		kept[i] = (u8)(i ^ 0x5C);
	drt_put(0, 0, e01, 2, 0, kept);
	drt_put(0, 1, e01, 2, 0, NULL);
	drt_put(1, 0, e11, 2, 5, NULL);
	drt_put(1, 1, NULL, 0, 3, NULL);
	CHECK(drt_read(2, &d, &s) == 0);
	CHECK(d.n_union == 2 && d.uni[0] == 0 && d.uni[1] == 1);
	CHECK(!d.n_invalid && !d.n_unknown);
	CHECK(d.slots[0].picked == -1 && d.slots[1].picked == -1);
	CHECK(d.slots[2].picked == 1 && d.slots[2].seq == 5 &&
	      d.slots[3].picked == 0 && d.slots[3].seq == 3);
	CHECK(d.slots[2].count == 2 && d.slots[2].entries[0] == 1 &&
	      d.slots[2].entries[1] == 1);
	/* the bytes after the entries as read (FR-035) */
	CHECK(d.slots[0].kept && !memcmp(d.slots[0].kept + 16, kept + 16,
					 SSC_DRT_KEPT - 16));
	sspaces_drt_free(&d);
	sspaces_free(s);

	/* torn, wrong CRC, count above 1021; an entry naming no group */
	drt_im[1].buf[DRT_B] = 0;
	drt_im[0].buf[DRT_B + SSC_DRT_HDR] ^= 1;
	CHECK(drt_read(2, &d, &s) == 0);
	CHECK(d.n_invalid == 2 && d.slots[3].why == SSPACES_DRT_NO_SIG &&
	      d.slots[1].why == SSPACES_DRT_CRC);
	CHECK(d.slots[2].picked == 1 && d.slots[0].picked == 1);
	CHECK(d.n_union == 2);
	sspaces_drt_free(&d);
	sspaces_free(s);
	drt_put(0, 1, e17, 2, 0, NULL);
	memcpy(drt_im[1].buf + DRT_B, "SPACEDRT", 8);
	drt_im[1].buf[DRT_B + 0x10] = 0xFE;	/* count 1022 */
	drt_im[1].buf[DRT_B + 0x11] = 0x03;
	CHECK(drt_read(2, &d, &s) == 0);
	CHECK(d.slots[3].why == SSPACES_DRT_COUNT && d.slots[3].count == 1022);
	CHECK(d.slots[1].why == SSPACES_DRT_VALID &&
	      d.slots[1].n_unknown == 1 && d.n_unknown == 1);
	CHECK(d.n_union == 2 && d.uni[0] == 0 && d.uni[1] == 1);
	sspaces_drt_free(&d);
	sspaces_free(s);

	/* member 1 missing: its slots are unread */
	CHECK(drt_read(1, &d, &s) == 0);
	CHECK(d.n_slots == 4 && d.slots[2].why == SSPACES_DRT_UNREAD &&
	      d.slots[3].member == -1 && d.n_invalid == 2 &&
	      d.slots[0].why == SSPACES_DRT_VALID);
	sspaces_drt_free(&d);
	/* not a mirror and its table space */
	CHECK(sspaces_drt_read(s, 0, 1, 0, &d, &s->pools[0].error) ==
	      -EINVAL);
	s->pools[0].error.code = 0;
	CHECK(sspaces_drt_read(s, 0, 0, 0, &d, NULL) == -EINVAL);
	sspaces_free(s);
	bi_free(&drt_im[0]);
	bi_free(&drt_im[1]);
}

static void test_tier_thin(void)
{
	const struct sspaces_space *v;
	struct sspaces_set *s;
	struct sp17 u = sp(100, 2, 1, 1, 4 * UNIT);
	struct sp17 c = sp(101, 11, 2, 1, UNIT);

	/* a cache space owned through a tier (F-DB-008) */
	c.name = "";
	c.parent = 100;
	u.thin = 1;
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&u);
	r_space(&c);
	r_tier(200, 101);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 2, 0, 0, 1, 1);	/* thin: groups 0 and 2 only */
	r_extent(200, 0, 0, 0, 0, 2);
	r_extent(200, 0, 0, 1, 1, 2);
	s = scan_members(3);
	v = user_space(s);
	CHECK(v);
	if (v) {
		const struct sspaces_space *k = &s->pools[0].spaces[1];

		CHECK(v->thin && v->n_groups == 2 && v->allocated == 2 * UNIT);
		CHECK(k->kind == 11 && k->n_extents == 2 && k->parent == 0);
		CHECK(k->health == SSPACES_HEALTHY);
	}
	sspaces_free(s);

	/* the same as a fixed space: groups missing */
	u.thin = 0;
	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&u);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 2, 0, 0, 1, 1);
	CHECK(scan_err(3) == -EINVAL);
}

/* give an extent body (record ID 0: one length byte 0) the ID @id */
static void ext_id(struct body *b, uint8_t id)
{
	memmove(b->b + 2, b->b + 1, b->n - 1);
	b->b[0] = 1;
	b->b[1] = id;
	b->n += 1;
}

/* one change to the simple pool must refuse it with @code */
#define REFUSE(code, change) do { \
	pool_simple(); \
	change; \
	CHECK(scan_err(3) == (code)); \
} while (0)

/* a refused pool is empty: no records, drives or spaces, no member's drive */
static void refused_empty(void)
{
	struct sspaces_set *s = scan_members(3);
	struct sspaces_pool *p = s && s->n_pools == 1 ? &s->pools[0] : NULL;
	unsigned int i;

	CHECK(p && p->error.code);
	if (p) {
		CHECK(!p->records && !p->n_records && !p->rec_data);
		CHECK(!p->drives && !p->n_drives);
		CHECK(!p->spaces && !p->n_spaces);
		for (i = 0; i < p->n_members; i++)
			CHECK(p->members[i].drive == -1);
	}
	sspaces_free(s);
}

static void test_refused_empty(void)
{
	pool_simple();
	r_extent(100, 0, 0, 1, 0, 1);			/* overlap */
	refused_empty();
	pool_simple();
	R.n -= 1;					/* column missing */
	refused_empty();
	pool_simple();
	bb_pool16(&R.b[R.n], pool_g, "b");		/* a second pool record */
	R.type[R.n] = 1;
	R.ver[R.n++] = 16;
	refused_empty();
}

static void test_refusals(void)
{
	struct sp17 s;

	REFUSE(0, (void)0);
	REFUSE(-EINVAL, r_extent(100, 0, 0, 1, 0, 1));	/* overlap */
	REFUSE(-EINVAL, r_extent(555, 0, 0, 1, 1, 5));	/* owner */
	REFUSE(-EINVAL, (R.n -= 1, r_extent(100, 0, 2, 0, 1, 1)));
	REFUSE(-EINVAL, (R.n -= 1, r_extent(100, 0, 1, 0, 1, 29)));
	REFUSE(0, (R.n -= 1, r_extent(100, 0, 1, 0, 1, 28)));
	REFUSE(-EINVAL, (R.n -= 1, r_extent(100, 1, 1, 0, 1, 1)));
	REFUSE(-EINVAL, (R.n -= 1, r_extent(100, 2, 1, 0, 1, 1)));
	REFUSE(-EINVAL, R.n -= 1);			/* column missing */
	REFUSE(-EINVAL, (bb_extent6(&R.b[R.n - 1], 100, 0, 1, 0, 77, 1)));
	REFUSE(-EINVAL, ext_id(&R.b[R.n - 1], 1));	/* extent with an ID */
	REFUSE(-EINVAL, r_drive(1));			/* drive twice */
	REFUSE(-EINVAL, (bb_pool16(&R.b[R.n], pool_g, "b"),
			 R.type[R.n] = 1, R.ver[R.n++] = 16));
	REFUSE(-EINVAL, bb_pool16(&R.b[0], drv[0], "other pool"));
	REFUSE(-EINVAL, r_tier(300, 999));		/* tier of nothing */

	s = sp(100, 7, 1, 2, 2 * UNIT);			/* unknown kind */
	REFUSE(-EOPNOTSUPP, bb_space17(&R.b[3], &s));
	s = sp(100, 2, 1, 2, 2 * UNIT);
	s.groups = 2;					/* parity groups */
	REFUSE(-EOPNOTSUPP, bb_space17(&R.b[3], &s));
	s = sp(100, 2, 1, 2, 2 * UNIT);
	s.il_log2 = 8;					/* interleave 256 */
	REFUSE(-EOPNOTSUPP, bb_space17(&R.b[3], &s));
	s = sp(100, 2, 1, 2, 2 * UNIT);
	s.col_extent = UNIT / 2;			/* not whole units */
	REFUSE(-EOPNOTSUPP, bb_space17(&R.b[3], &s));
	s = sp(100, 2, 1, 2, 2 * UNIT);
	s.redundancy = 1;				/* simple, redundant */
	REFUSE(-EOPNOTSUPP, bb_space17(&R.b[3], &s));
	s = sp(100, 2, 1, 0, 2 * UNIT);			/* no columns */
	REFUSE(-EOPNOTSUPP, bb_space17(&R.b[3], &s));
	s = sp(100, 2, 1, 2, 2 * UNIT);
	s.parent = 999;					/* unknown parent */
	REFUSE(-EINVAL, bb_space17(&R.b[3], &s));
	s = sp(100, 2, 2, 1, 2 * UNIT);
	s.copies = 4;					/* 4-way user mirror */
	s.redundancy = 3;
	REFUSE(-EOPNOTSUPP, bb_space17(&R.b[3], &s));

	/* an internal kind 1 space is a mirror on every member */
	s = sp(101, 1, 2, 1, UNIT);
	s.copies = 4;
	s.redundancy = 3;
	REFUSE(0, (r_space(&s), r_extent(101, 0, 0, 0, 0, 0),
		   r_extent(101, 0, 0, 1, 1, 0)));
}

static void test_members(void)
{
	struct img im[3];
	const uint8_t *bufs[3];
	size_t lens[3];
	struct sspaces_err err;
	struct sspaces_set *s;
	struct sp17 m = sp(100, 2, 2, 1, UNIT);
	int i;

	r_reset();
	r_drive(0);
	r_drive(1);
	r_space(&m);
	r_extent(100, 0, 0, 0, 0, 1);
	r_extent(100, 0, 0, 1, 1, 1);
	member(&im[0], 0, 6);
	member(&im[1], 1, 2);	/* away while the pool changed: stale */
	member(&im[2], 5, 1);	/* a retired member: not in the database */
	for (i = 0; i < 3; i++) {
		bufs[i] = im[i].buf;
		lens[i] = im[i].size;
	}
	s = sspaces_scan_mem(bufs, lens, 3, &err);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	if (s && s->n_pools == 1 && !s->pools[0].error.code) {
		const struct sspaces_pool *p = &s->pools[0];

		CHECK(p->members[1].db_old && p->members[1].drive == 1);
		CHECK(p->members[2].drive == -1);
		CHECK(p->spaces[0].health == SSPACES_DEGRADED);
	}
	sspaces_free(s);
	for (i = 0; i < 3; i++)
		bi_free(&im[i]);
}

/* N drives, N spaces, N extents of the last space: the scan time in ns */
static long many_records(unsigned int N)
{
	size_t size = 0x1000 + 64ULL * (4 * 3 * N + 16) + (1 << 20);
	uint8_t g0[16], dg[16], sg2[16];
	struct sspaces_err err;
	struct sspaces_set *set;
	struct timespec t0, t1;
	const uint8_t *bufs[1];
	size_t lens[1];
	struct body b;
	struct img im;
	unsigned int i;

	guid_fill(g0, 2);
	bi_init(&im, size, 0);
	bi_drive_hdr(&im, 3, pool_g, g0, 1);
	bi_store_hdr(&im, pool_g, 5);
	memset(&b, 0, sizeof(b));
	bb_pool16(&b, pool_g, "examplepool");
	bi_record(&im, 1, 16, &b);
	for (i = 0; i < N; i++) {
		memset(dg, 0, 16);
		memcpy(dg, &i, sizeof(i));
		dg[15] = 0x5a;
		memset(&b, 0, sizeof(b));
		bb_drive8(&b, 10 + i, i ? dg : g0, "disk");
		bi_record(&im, 2, 8, &b);
	}
	for (i = 0; i < N; i++) {
		struct sp17 x = { .id = 1000000 + i, .guid = sg2, .name = "s",
				  .kind = 2, .size = (uint64_t)(N + 1) * UNIT,
				  .thin = 1, .col_extent = UNIT, .resiliency = 1,
				  .copies = 1, .columns = 1, .il_log2 = 18 };

		memset(sg2, 0, 16);
		memcpy(sg2, &i, sizeof(i));
		sg2[15] = 0xa5;
		memset(&b, 0, sizeof(b));
		bb_space17(&b, &x);
		bi_record(&im, 3, 17, &b);
	}
	for (i = 0; i < N; i++) {
		memset(&b, 0, sizeof(b));
		bb_extent6(&b, 1000000 + N - 1, i, 0, 0, 10 + N - 1 - i / 28,
			   1 + i % 28);
		bi_record(&im, 4, 6, &b);
	}
	bufs[0] = im.buf;
	lens[0] = im.size;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	set = sspaces_scan_mem(bufs, lens, 1, &err);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK(set && set->n_pools == 1 && !set->pools[0].error.code &&
	      set->pools[0].n_spaces == N);
	sspaces_free(set);
	bi_free(&im);
	return (t1.tv_sec - t0.tv_sec) * 1000000000L +
	       (t1.tv_nsec - t0.tv_nsec);
}

/*
 * Review S12: building a pool must not grow quadratically with its
 * records (1.0.0: 4 times the time for twice the records; now about 2):
 * a growth ratio, not a fixed time, so a loaded machine does not matter
 */
static void test_many_records(void)
{
	long t1 = many_records(8000), t2 = many_records(16000);

	CHECK(t2 < 3 * t1 + 20000000L);
}

int main(void)
{
	int i;

	guid_fill(pool_g, 1);
	for (i = 0; i < 8; i++) {
		guid_fill(drv[i], (uint8_t)(10 + i));
		guid_fill(sg[i], (uint8_t)(40 + i));
	}
	RUN(test_simple);
	RUN(test_mirror_parity);
	RUN(test_tier_thin);
	RUN(test_tiers);
	RUN(test_template_tiers);
	RUN(test_drt_slots);
	RUN(test_refusals);
	RUN(test_refused_empty);
	RUN(test_members);
	RUN(test_many_records);
	TEST_DONE("pool_test");
}
