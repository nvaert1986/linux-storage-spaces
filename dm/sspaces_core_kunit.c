// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_core_kunit.c - KUnit suites for the read engine of dm-sspaces
 * (spec 003 T006): the Q coefficients of F-MAP-013, the table checks, and
 * reads of a small simple, mirror and dual parity space over members held
 * in memory (placement, copies compared, two missing pieces rebuilt).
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

static struct kunit_case sspaces_core_cases[] = {
	KUNIT_CASE(test_coeffs),
	KUNIT_CASE(test_simple_mirror),
	KUNIT_CASE(test_dual_parity),
	KUNIT_CASE(test_table_checks),
	{}
};

static struct kunit_suite sspaces_core_suite = {
	.name = "dm-sspaces-core",
	.test_cases = sspaces_core_cases,
};

kunit_test_suite(sspaces_core_suite);
