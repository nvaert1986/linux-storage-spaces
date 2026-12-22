// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_core_kunit.c - KUnit suites for the read engine of dm-sspaces
 * (spec 003 T006): the Q coefficients of F-MAP-013, the table checks, and
 * reads of a small simple, mirror and dual parity space over members held
 * in memory (placement, copies compared, two missing pieces rebuilt); and
 * for the writer (spec 005 T027): table slots (CRC 0xE6BEFC97 for the
 * clean one), the FR-031 forms, the 1021 limit, the removal of durable
 * groups, the write plan and the version 2 table.
 */
#include <kunit/test.h>
#include "sspaces_core.h"

#define UNIT		(256ULL << 20)
#define IL		4096
#define ROWS		4
#define MAXM		6

/* members in memory: the first ROWS pieces of each member's one extent */
struct mem {
	u8 data[MAXM][ROWS * IL];
	bool gone[MAXM];
};

static int mem_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	struct mem *m = ctx;

	if (member >= MAXM || m->gone[member] || off + len > ROWS * IL)
		return -EIO;
	memcpy(buf, m->data[member] + off, len);
	return 0;
}

static u8 val(u64 x)
{
	return (u8)(x * 7 + (x >> 12) * 13 + 1);
}

static void test_coeffs(struct kunit *test)
{
	u8 c[15];

	KUNIT_ASSERT_EQ(test, ssc_gf_coeffs(4, c), 0);
	KUNIT_EXPECT_EQ(test, c[0], 9);
	KUNIT_EXPECT_EQ(test, c[1], 1);
	KUNIT_EXPECT_EQ(test, c[2], 8);
	KUNIT_EXPECT_EQ(test, c[3], 2);
	KUNIT_EXPECT_EQ(test, ssc_gf_mul(2, 9), 1);
	KUNIT_EXPECT_EQ(test, ssc_gf_coeffs(0, c), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, ssc_gf_coeffs(16, c), -EOPNOTSUPP);
}

/* a space of @cols columns, one group, member i holding column i */
static void space(struct ssc_space *sp, struct ssc_extent *ext, u32 res,
		  u32 cols, u32 red, u32 copies)
{
	u32 i, dcols = res == SSC_PARITY ? cols - red : cols;

	memset(sp, 0, sizeof(*sp));
	sp->res = res;
	sp->columns = cols;
	sp->redundancy = red;
	sp->copies = copies;
	sp->interleave = IL;
	sp->group_bytes = dcols * UNIT;
	sp->size = sp->group_bytes;
	sp->n_members = MAXM;
	sp->ext = ext;
	sp->n_ext = res == SSC_MIRROR ? copies : cols;
	for (i = 0; i < sp->n_ext; i++) {
		ext[i].vunit = 0;
		ext[i].column = res == SSC_MIRROR ? 0 : i;
		ext[i].copy = res == SSC_MIRROR ? i : 0;
		ext[i].member = i;
		ext[i].off = 0;
		ext[i].state = SSC_IN_STEP;
	}
}

static void test_simple_mirror(struct kunit *test)
{
	struct ssc_extent ext[MAXM];
	struct ssc_scratch scr;
	struct ssc_space sp;
	struct mem *m = kunit_kzalloc(test, sizeof(*m), GFP_KERNEL);
	struct ssc_io io = { mem_read, m };
	u8 *buf = kunit_kzalloc(test, 3 * IL, GFP_KERNEL);
	char err[128];
	u64 x;

	KUNIT_ASSERT_NOT_NULL(test, m);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	/* simple, 2 columns: piece k in column k mod 2, row k / 2 */
	space(&sp, ext, SSC_SIMPLE, 2, 0, 1);
	KUNIT_ASSERT_EQ(test, ssc_validate(&sp, err, sizeof(err)), 0);
	for (x = 0; x < 2 * ROWS * IL; x++)
		m->data[(x / IL) % 2][(x / IL / 2) * IL + x % IL] = val(x);
	KUNIT_ASSERT_EQ(test, ssc_scratch_init(&scr, &sp), 0);
	KUNIT_EXPECT_EQ(test, ssc_read(&sp, &io, &scr, IL - 5, buf, 2 * IL,
				       err, sizeof(err)), 0);
	for (x = 0; x < 2 * IL; x++)
		if (buf[x] != val(IL - 5 + x))
			KUNIT_FAIL(test, "simple: byte %llu", x);
	ssc_scratch_free(&scr);

	/* a two-way mirror: copies compared, one missing still reads */
	space(&sp, ext, SSC_MIRROR, 1, 1, 2);
	memset(m, 0, sizeof(*m));
	for (x = 0; x < ROWS * IL; x++) {
		m->data[0][x] = val(x);
		m->data[1][x] = val(x);
	}
	KUNIT_ASSERT_EQ(test, ssc_scratch_init(&scr, &sp), 0);
	KUNIT_EXPECT_EQ(test, ssc_read(&sp, &io, &scr, 0, buf, IL, err,
				       sizeof(err)), 0);
	m->data[1][IL + 3] ^= 1;
	KUNIT_EXPECT_EQ(test, ssc_read(&sp, &io, &scr, IL, buf, IL, err,
				       sizeof(err)), -EIO);
	m->gone[1] = true;
	KUNIT_EXPECT_EQ(test, ssc_read(&sp, &io, &scr, IL, buf, IL, err,
				       sizeof(err)), 0);
	KUNIT_EXPECT_EQ(test, buf[3], val(IL + 3));
	ssc_scratch_free(&scr);
}

static void test_dual_parity(struct kunit *test)
{
	struct ssc_extent ext[MAXM];
	struct ssc_scratch scr;
	struct ssc_space sp;
	struct mem *m = kunit_kzalloc(test, sizeof(*m), GFP_KERNEL);
	struct ssc_io io = { mem_read, m };
	u8 *buf = kunit_kzalloc(test, 4 * IL, GFP_KERNEL);
	u8 *row = kunit_kzalloc(test, MAXM * IL, GFP_KERNEL);
	char err[128];
	u32 r, j, a, b;
	u64 x;

	KUNIT_ASSERT_NOT_NULL(test, m);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, row);
	space(&sp, ext, SSC_PARITY, 6, 2, 1);
	KUNIT_ASSERT_EQ(test, ssc_validate(&sp, err, sizeof(err)), 0);
	/* rows of 4 data pieces, P and Q, rotated (F-MAP-005, 013) */
	for (r = 0; r < ROWS; r++) {
		memset(row, 0, MAXM * IL);
		for (j = 0; j < 4; j++) {
			for (x = 0; x < IL; x++)
				row[j * IL + x] = val((r * 4 + j) * IL + x);
			for (x = 0; x < IL; x++)
				row[4 * IL + x] ^= row[j * IL + x];
			ssc_gf_mul_piece(row + 5 * IL, row + j * IL,
					 sp.coef[j], IL, true);
		}
		for (j = 0; j < 6; j++)
			memcpy(m->data[(4 * r + j) % 6] + r * IL,
			       row + j * IL, IL);
	}
	KUNIT_ASSERT_EQ(test, ssc_scratch_init(&scr, &sp), 0);
	/* every pair of members missing: rebuilt from P and Q */
	for (a = 0; a < 6; a++)
		for (b = a + 1; b < 6; b++) {
			memset(m->gone, 0, sizeof(m->gone));
			m->gone[a] = true;
			m->gone[b] = true;
			scr.row_ok = false;
			KUNIT_EXPECT_EQ(test, ssc_read(&sp, &io, &scr, 0, buf,
						       4 * IL, err,
						       sizeof(err)), 0);
			for (x = 0; x < 4 * IL; x++)
				if (buf[x] != val(x)) {
					KUNIT_FAIL(test, "members %u %u gone",
						   a, b);
					break;
				}
		}
	ssc_scratch_free(&scr);
}

static void test_table_checks(struct kunit *test)
{
	struct ssc_extent ext[MAXM];
	struct ssc_space sp;
	char err[128];

	space(&sp, ext, SSC_SIMPLE, 2, 0, 1);
	sp.interleave = 3000;			/* not a power of two */
	KUNIT_EXPECT_EQ(test, ssc_validate(&sp, err, sizeof(err)), -EINVAL);
	space(&sp, ext, SSC_SIMPLE, 2, 0, 1);
	sp.size = 1000;				/* not whole sectors */
	KUNIT_EXPECT_EQ(test, ssc_validate(&sp, err, sizeof(err)), -EINVAL);
	space(&sp, ext, SSC_SIMPLE, 2, 0, 1);
	sp.n_ext = 1;				/* a column missing */
	KUNIT_EXPECT_EQ(test, ssc_validate(&sp, err, sizeof(err)), -EINVAL);
	space(&sp, ext, SSC_MIRROR, 1, 1, 4);	/* four copies */
	KUNIT_EXPECT_EQ(test, ssc_validate(&sp, err, sizeof(err)), -EINVAL);
	space(&sp, ext, SSC_SIMPLE, 2, 0, 1);
	ext[1].member = 99;			/* no such member */
	KUNIT_EXPECT_EQ(test, ssc_validate(&sp, err, sizeof(err)), -EINVAL);
}

/* spec 005: a clean slot, and an entry little-endian (FR-016) */
static void test_drt_slot(struct kunit *test)
{
	static const u64 e[1] = { 0x0102030405060708ULL };
	u8 *slot = kunit_kzalloc(test, SSC_DRT_SLOT, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, slot);
	memset(slot, 0xAA, SSC_DRT_SLOT);
	KUNIT_EXPECT_EQ(test, ssc_drt_build(slot, NULL, 0, NULL), 0);
	KUNIT_EXPECT_EQ(test, memcmp(slot, "SPACEDRT", 8), 0);
	KUNIT_EXPECT_EQ(test, slot[0x08] | slot[0x0F] | slot[0x10], 0);
	KUNIT_EXPECT_EQ(test, slot[0x14], 0x97);
	KUNIT_EXPECT_EQ(test, slot[0x15], 0xFC);
	KUNIT_EXPECT_EQ(test, slot[0x16], 0xBE);
	KUNIT_EXPECT_EQ(test, slot[0x17], 0xE6);
	KUNIT_EXPECT_EQ(test, slot[SSC_DRT_SLOT - 1], 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_build(slot, e, 1, NULL), 0);
	KUNIT_EXPECT_EQ(test, slot[0x10], 1);
	KUNIT_EXPECT_EQ(test, slot[0x18], 0x08);
	KUNIT_EXPECT_EQ(test, slot[0x1F], 0x01);
	KUNIT_EXPECT_EQ(test, ssc_drt_build(slot, e, SSC_DRT_MAX + 1, NULL),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ssc_crc32("123456789", 9), 0xCBF43926U);
}

/* a two-way mirror of @n groups (one column), units 0 to n - 1 */
static void mirror_groups(struct ssc_space *sp, struct ssc_extent *ext, u32 n)
{
	u32 i;

	memset(sp, 0, sizeof(*sp));
	sp->res = SSC_MIRROR;
	sp->columns = 1;
	sp->redundancy = 1;
	sp->copies = 2;
	sp->interleave = IL;
	sp->group_bytes = UNIT;
	sp->size = n * UNIT;
	sp->n_members = 2;
	sp->n_ext = 2 * n;
	sp->ext = ext;
	for (i = 0; i < 2 * n; i++) {
		ext[i].vunit = i / 2;
		ext[i].column = 0;
		ext[i].copy = i % 2;
		ext[i].member = i % 2;
		ext[i].off = (u64)(i / 2) * UNIT;
		ext[i].state = SSC_IN_STEP;
	}
}

/* FR-031: the lowest other group added; a single group repeated */
static void test_drt_forms(struct kunit *test)
{
	struct ssc_extent ext[8];
	struct ssc_space sp;
	struct ssc_drt drt;

	mirror_groups(&sp, ext, 3);
	KUNIT_ASSERT_EQ(test, ssc_drt_init(&drt, &sp), 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_want(&drt, 2), 1);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_MARK), 0);
	KUNIT_EXPECT_EQ(test, drt.n_next, 2U);
	KUNIT_EXPECT_EQ(test, drt.next[0], 0ULL);
	KUNIT_EXPECT_EQ(test, drt.next[1], 2ULL);
	ssc_drt_done(&drt, 0);
	ssc_drt_free(&drt);
	mirror_groups(&sp, ext, 1);
	KUNIT_ASSERT_EQ(test, ssc_drt_init(&drt, &sp), 0);
	ssc_drt_want(&drt, 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_MARK), 0);
	KUNIT_EXPECT_EQ(test, drt.n_next, 2U);
	KUNIT_EXPECT_EQ(test, drt.next[0], drt.next[1]);
	ssc_drt_done(&drt, 0);
	ssc_drt_free(&drt);
}

/* the 1021 limit (FR-032): refused by select, nothing written */
static void test_drt_limit(struct kunit *test)
{
	struct ssc_extent ext[2];
	struct ssc_space sp;
	struct ssc_drt drt;
	u32 i;

	mirror_groups(&sp, ext, 1);
	KUNIT_ASSERT_EQ(test, ssc_drt_init(&drt, &sp), 0);
	ssc_kfree(drt.grp);
	drt.grp = ssc_calloc(SSC_DRT_MAX + 1, sizeof(*drt.grp));
	KUNIT_ASSERT_NOT_NULL(test, drt.grp);
	drt.n_groups = SSC_DRT_MAX + 1;
	for (i = 0; i < drt.n_groups; i++) {
		drt.grp[i].vunit = i;
		drt.grp[i].marked = i < SSC_DRT_MAX;
		drt.grp[i].pending = 1;
	}
	KUNIT_EXPECT_EQ(test, ssc_drt_want(&drt, SSC_DRT_MAX), 1);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_MARK), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_REMOVE), -EAGAIN);
	drt.grp[7].pending = 0;
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_REMOVE), 0);
	KUNIT_EXPECT_EQ(test, drt.n_next, SSC_DRT_MAX - 1);
	ssc_drt_done(&drt, 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_MARK), 0);
	KUNIT_EXPECT_EQ(test, drt.n_next, SSC_DRT_MAX);
	ssc_drt_done(&drt, 0);
	ssc_drt_free(&drt);
}

/* FR-033: removed only after a flush that started after the last write */
static void test_drt_removal(struct kunit *test)
{
	struct ssc_extent ext[6];
	struct ssc_space sp;
	struct ssc_drt drt;
	u64 f1, f2;

	mirror_groups(&sp, ext, 3);
	KUNIT_ASSERT_EQ(test, ssc_drt_init(&drt, &sp), 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_write_begin(&drt, 1), -EAGAIN);
	ssc_drt_want(&drt, 1);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_MARK), 0);
	ssc_drt_done(&drt, 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_write_begin(&drt, 1), 0);
	f1 = ssc_drt_flush_begin(&drt);
	ssc_drt_write_end(&drt, 1, 0);
	ssc_drt_flush_end(&drt, f1, 0);
	KUNIT_EXPECT_FALSE(test, ssc_drt_cand(&drt, 1));
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_CLEAR), -EBUSY);
	f2 = ssc_drt_flush_begin(&drt);
	ssc_drt_flush_end(&drt, f2, 0);
	KUNIT_EXPECT_TRUE(test, ssc_drt_cand(&drt, 1));
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_CLEAR), 0);
	KUNIT_EXPECT_EQ(test, drt.n_next, 0U);
	ssc_drt_done(&drt, 0);
	/* FR-037: a failed write ends all writing */
	ssc_drt_want(&drt, 2);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_MARK), 0);
	ssc_drt_done(&drt, 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_write_begin(&drt, 2), 0);
	ssc_drt_write_end(&drt, 2, -EIO);
	KUNIT_EXPECT_EQ(test, ssc_drt_write_begin(&drt, 2), -EIO);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_CLEAR), -EIO);
	ssc_drt_free(&drt);
}

/* FR-021 to FR-023: every copy of every piece; thin ENOSPC */
static void test_write_plan(struct kunit *test)
{
	struct ssc_extent ext[6];
	struct ssc_wpiece pc[8];
	struct ssc_space sp;
	char err[128];
	u32 n;

	mirror_groups(&sp, ext, 3);
	KUNIT_ASSERT_EQ(test, ssc_validate(&sp, err, sizeof(err)), 0);
	KUNIT_EXPECT_EQ(test, ssc_write_plan(&sp, UNIT - 512, 1024, pc, 8, &n,
					     err, sizeof(err)), 0);
	KUNIT_EXPECT_EQ(test, n, 4U);
	KUNIT_EXPECT_EQ(test, pc[0].member, 0U);
	KUNIT_EXPECT_EQ(test, pc[1].member, 1U);
	KUNIT_EXPECT_EQ(test, pc[0].off, UNIT - 512);
	KUNIT_EXPECT_EQ(test, pc[2].off, UNIT);
	KUNIT_EXPECT_EQ(test, pc[2].boff, 512ULL);
	/* thin, the middle group gone: nothing planned */
	ext[2] = ext[4];
	ext[3] = ext[5];
	sp.n_ext = 4;
	sp.thin = 1;
	KUNIT_ASSERT_EQ(test, ssc_validate(&sp, err, sizeof(err)), 0);
	KUNIT_EXPECT_EQ(test, ssc_write_plan(&sp, UNIT - 512, 1024, pc, 8, &n,
					     err, sizeof(err)), -ENOSPC);
	KUNIT_EXPECT_EQ(test, n, 0U);
}

/* FR-060, FR-062: a version 2 table and two of its refusals */
#define V2_ID		"00112233445566778899aabbccddeeff"
#define V2_LAYOUT	"2 2 1 1 2 262144 268435456 268435456 0 512 " V2_ID " 2"
#define V2_EXT		"2 0 0 0 0 536870912 0 0 0 1 1 536870912 0"
#define V2_SLOTS	"268427264 z z 1 0 268427264 z z"
/* both copies on member 0 at the same place: overlapping extents */
#define V2_EXT2		"2 0 0 0 0 536870912 0 0 0 1 0 536870912 0"

static void test_table_v2(struct kunit *test)
{
	static char ok[] = V2_LAYOUT " a b " V2_EXT " 2 0 0 " V2_SLOTS;
	static char miss[] = V2_LAYOUT " a - " V2_EXT " 2 0 0 " V2_SLOTS;
	static char over[] = V2_LAYOUT " a b " V2_EXT " 2 0 536870912 " V2_SLOTS;
	static char twice[] = V2_LAYOUT " a b " V2_EXT2 " 2 0 0 " V2_SLOTS;
	char *tables[4] = { ok, miss, over, twice }, *argv[64], *p, *s;
	struct ssc_space sp;
	char err[128];
	int want[4] = { 0, -EINVAL, -EINVAL, -EINVAL };
	unsigned int t, argc;

	for (t = 0; t < 4; t++) {
		s = tables[t];
		argc = 0;
		while ((p = strsep(&s, " ")) && argc < ARRAY_SIZE(argv))
			argv[argc++] = p;
		KUNIT_EXPECT_EQ(test, ssc_parse(&sp, argc, argv, err,
						sizeof(err)), want[t]);
		if (!want[t]) {
			KUNIT_EXPECT_EQ(test, sp.version, 2U);
			KUNIT_EXPECT_EQ(test, sp.lss, 512U);
			KUNIT_EXPECT_EQ(test, sp.id[0], 0x00);
			KUNIT_EXPECT_EQ(test, sp.id[15], 0xff);
			KUNIT_EXPECT_EQ(test, sp.n_drt, 2U);
			ssc_free(&sp);
		}
	}
}

/* spec 005 T050: a per-copy view's table (FR-080, FR-081) */
static int parse_copy_str(char *s, u8 *id, u32 *copy)
{
	char *argv[8], *p, err[128];
	unsigned int argc = 0;

	while ((p = strsep(&s, " ")) && argc < ARRAY_SIZE(argv))
		argv[argc++] = p;
	return ssc_parse_copy(argc, argv, id, copy, err, sizeof(err));
}

static void test_table_copy(struct kunit *test)
{
	char ok[] = "1 " V2_ID " 1";
	char hi[] = "1 " V2_ID " 3";
	char shortid[] = "1 00112233 1";
	char two[] = "1 " V2_ID;
	u8 got[SSC_ID_LEN];
	u32 copy = 9;

	KUNIT_EXPECT_EQ(test, parse_copy_str(ok, got, &copy), 0);
	KUNIT_EXPECT_EQ(test, copy, 1U);
	KUNIT_EXPECT_EQ(test, got[1], 0x11);
	KUNIT_EXPECT_EQ(test, parse_copy_str(hi, got, &copy), -EINVAL);
	KUNIT_EXPECT_EQ(test, parse_copy_str(shortid, got, &copy), -EINVAL);
	KUNIT_EXPECT_EQ(test, parse_copy_str(two, got, &copy), -EINVAL);
}

/* spec 005 T050: one copy's bytes, and suspect groups (FR-080, FR-084) */
static void test_read_copy(struct kunit *test)
{
	struct mem *m = kunit_kzalloc(test, sizeof(*m), GFP_KERNEL);
	struct ssc_io io = { mem_read, m };
	struct ssc_extent ext[2];
	struct ssc_space sp;
	struct ssc_drt drt;
	char err[128];
	u8 *buf = kunit_kzalloc(test, IL, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, m);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	space(&sp, ext, SSC_MIRROR, 1, 1, 2);
	KUNIT_ASSERT_EQ(test, ssc_validate(&sp, err, sizeof(err)), 0);
	m->data[0][IL + 5] = 0x11;
	m->data[1][IL + 5] = 0x22;
	KUNIT_EXPECT_EQ(test, ssc_read_copy(&sp, &io, 0, IL, buf, IL, err,
					    sizeof(err)), 0);
	KUNIT_EXPECT_EQ(test, buf[5], 0x11);
	KUNIT_EXPECT_EQ(test, ssc_read_copy(&sp, &io, 1, IL, buf, IL, err,
					    sizeof(err)), 0);
	KUNIT_EXPECT_EQ(test, buf[5], 0x22);
	KUNIT_EXPECT_EQ(test, ssc_read_copy(&sp, &io, 2, 0, buf, IL, err,
					    sizeof(err)), -EINVAL);
	m->gone[1] = true;
	KUNIT_EXPECT_EQ(test, ssc_read_copy(&sp, &io, 1, 0, buf, IL, err,
					    sizeof(err)), -EIO);
	/* a failed write: the group is suspect for good */
	KUNIT_ASSERT_EQ(test, ssc_drt_init(&drt, &sp), 0);
	KUNIT_EXPECT_FALSE(test, ssc_drt_suspect(&drt, &sp, 0, IL));
	ssc_drt_want(&drt, 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_select(&drt, SSC_DRT_MARK), 0);
	ssc_drt_done(&drt, 0);
	KUNIT_EXPECT_EQ(test, ssc_drt_write_begin(&drt, 0), 0);
	ssc_drt_write_end(&drt, 0, -EIO);
	KUNIT_EXPECT_TRUE(test, ssc_drt_suspect(&drt, &sp, 0, IL));
	KUNIT_EXPECT_EQ(test, ssc_drt_n_suspect(&drt), 1U);
	ssc_drt_free(&drt);
}

static struct kunit_case sspaces_core_cases[] = {
	KUNIT_CASE(test_coeffs),
	KUNIT_CASE(test_simple_mirror),
	KUNIT_CASE(test_dual_parity),
	KUNIT_CASE(test_table_checks),
	KUNIT_CASE(test_drt_slot),
	KUNIT_CASE(test_drt_forms),
	KUNIT_CASE(test_drt_limit),
	KUNIT_CASE(test_drt_removal),
	KUNIT_CASE(test_write_plan),
	KUNIT_CASE(test_table_v2),
	KUNIT_CASE(test_table_copy),
	KUNIT_CASE(test_read_copy),
	{}
};

static struct kunit_suite sspaces_core_suite = {
	.name = "dm-sspaces-core",
	.test_cases = sspaces_core_cases,
};

kunit_test_suite(sspaces_core_suite);
