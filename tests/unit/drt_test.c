// SPDX-License-Identifier: GPL-2.0-only
/*
 * drt_test.c - the dirty region table functions of the shared core
 * (spec 005, FR-016, FR-030 to FR-035): slot building checked against a
 * parser and a CRC-32 of the test's own, the entry sets of FR-031, the
 * 1021 limit, and the state of marked, in-flight and candidate groups
 * with the removal rule of FR-033. Invented layouts only.
 */
#include <string.h>
#include "sspaces_int.h"
#include "sspaces_core.h"
#include "test.h"

#define UNIT_BYTES	(256ULL << 20)

/* a table-driven CRC-32 (zlib), independent of the core's bitwise one */
static u32 crc_tab[256];

static void crc_init(void)
{
	u32 i, c, b;

	for (i = 0; i < 256; i++) {
		c = i;
		for (b = 0; b < 8; b++)
			c = c & 1 ? 0xEDB88320U ^ (c >> 1) : c >> 1;
		crc_tab[i] = c;
	}
}

static u32 ref_crc(const u8 *p, size_t n)
{
	u32 c = ~0U;

	while (n--)
		c = crc_tab[(c ^ *p++) & 0xFF] ^ (c >> 8);
	return ~c;
}

static u64 get_le(const u8 *p, unsigned int n)
{
	u64 v = 0;

	while (n--)
		v = v << 8 | p[n];
	return v;
}

/* the checks of FR-016 on one slot; the count, or -1 when invalid */
static int parse_slot(const u8 *slot, u64 *seq, u64 *entries)
{
	u8 tmp[SSC_DRT_SLOT];
	u32 n, crc, i;

	if (memcmp(slot, "SPACEDRT", 8))
		return -1;
	n = (u32)get_le(slot + 0x10, 4);
	if (n > SSC_DRT_MAX)
		return -1;
	crc = (u32)get_le(slot + 0x14, 4);
	memcpy(tmp, slot, SSC_DRT_SLOT);
	memset(tmp + 0x14, 0, 4);
	if (ref_crc(tmp, SSC_DRT_HDR + 8 * (size_t)n) != crc)
		return -1;
	*seq = get_le(slot + 0x08, 8);
	for (i = 0; i < n; i++)
		entries[i] = get_le(slot + SSC_DRT_HDR + 8 * i, 8);
	return (int)n;
}

/* a fixed mirror with @n groups at units @vunit (one column), or 0..n-1 */
static struct ssc_extent ext_buf[2 * 1100];

static void mirror(struct ssc_space *sp, u32 n, const u64 *vunit)
{
	u32 i;

	memset(sp, 0, sizeof(*sp));
	sp->res = SSC_MIRROR;
	sp->columns = 1;
	sp->redundancy = 1;
	sp->copies = 2;
	sp->interleave = 1 << 18;
	sp->group_bytes = UNIT_BYTES;
	sp->n_members = 2;
	sp->thin = !!vunit;
	sp->n_ext = 2 * n;
	sp->ext = ext_buf;
	for (i = 0; i < n; i++) {
		u64 v = vunit ? vunit[i] : i;

		ext_buf[2 * i] = (struct ssc_extent){ v, 0, 0, 0, v * UNIT_BYTES,
						      0 };
		ext_buf[2 * i + 1] = (struct ssc_extent){ v, 0, 1, 1,
							  v * UNIT_BYTES, 0 };
		sp->size = (v + 1) * UNIT_BYTES;
	}
}

static int setup(struct ssc_drt *drt, u32 n, const u64 *vunit)
{
	struct ssc_space sp;
	char err[128];

	mirror(&sp, n, vunit);
	if (ssc_validate(&sp, err, sizeof(err)))
		return -1;
	return ssc_drt_init(drt, &sp);
}

/* mark the groups @v (number @n) with one MARK table write */
static int mark(struct ssc_drt *drt, const u64 *v, u32 n)
{
	u32 i;
	int ret;

	for (i = 0; i < n; i++)
		ssc_drt_want(drt, (u32)ssc_drt_find(drt, v[i]));
	ret = ssc_drt_select(drt, SSC_DRT_MARK);
	if (!ret)
		ssc_drt_done(drt, 0);
	return ret;
}

static void test_crc(void)
{
	static const u8 check[] = "123456789";
	u8 slot[SSC_DRT_SLOT], hdr[SSC_DRT_HDR];
	u64 seq = 1, e[1];
	size_t i;

	CHECK(ssc_crc32(check, 9) == 0xCBF43926U);
	CHECK(ref_crc(check, 9) == 0xCBF43926U);
	/* the clean slot: count 0, sequence 0 (pool.md, F-MAP-004) */
	memset(slot, 0xAA, sizeof(slot));
	CHECK(ssc_drt_build(slot, NULL, 0, NULL) == 0);
	CHECK(!memcmp(slot, "SPACEDRT", 8));
	CHECK(get_le(slot + 0x08, 8) == 0);
	CHECK(get_le(slot + 0x10, 4) == 0);
	CHECK(get_le(slot + 0x14, 4) == 0xE6BEFC97U);
	CHECK(slot[0x14] == 0x97 && slot[0x15] == 0xFC &&
	      slot[0x16] == 0xBE && slot[0x17] == 0xE6);
	memcpy(hdr, slot, sizeof(hdr));
	memset(hdr + 0x14, 0, 4);
	CHECK(ssc_crc32(hdr, sizeof(hdr)) == 0xE6BEFC97U);
	CHECK(parse_slot(slot, &seq, e) == 0 && seq == 0);
	for (i = SSC_DRT_HDR; i < SSC_DRT_SLOT; i++)
		if (slot[i]) {
			CHECK(!"kept bytes not zero");
			break;
		}
}

static void slot_round_trip(u32 n, const u8 *kept)
{
	static u64 in[SSC_DRT_MAX], out[SSC_DRT_MAX];
	u8 slot[SSC_DRT_SLOT], tmp[SSC_DRT_SLOT];
	u64 seq = 1;
	u32 i;

	for (i = 0; i < n; i++)
		in[i] = 3 * (u64)i + (i & 1 ? 0x100000000ULL : 0);
	CHECK(ssc_drt_build(slot, in, n, kept) == 0);
	CHECK(parse_slot(slot, &seq, out) == (int)n);
	CHECK(seq == 0);
	CHECK(!memcmp(in, out, n * sizeof(u64)));
	memcpy(tmp, slot, sizeof(tmp));
	memset(tmp + 0x14, 0, 4);
	CHECK(get_le(slot + 0x14, 4) ==
	      ssc_crc32(tmp, SSC_DRT_HDR + 8 * (size_t)n));
	/* the bytes beyond the count come from @kept (FR-035) */
	if (kept)
		CHECK(!memcmp(slot + SSC_DRT_HDR + 8 * n, kept + 8 * n,
			      SSC_DRT_KEPT - 8 * n));
}

static void test_slots(void)
{
	static u8 kept[SSC_DRT_KEPT];
	static u64 e[SSC_DRT_MAX + 1];
	u8 slot[SSC_DRT_SLOT];
	size_t i;

	for (i = 0; i < sizeof(kept); i++)
		kept[i] = (u8)(i * 7 + 1);
	slot_round_trip(1, NULL);
	slot_round_trip(2, NULL);
	slot_round_trip(1021, NULL);
	slot_round_trip(1, kept);
	slot_round_trip(2, kept);
	slot_round_trip(1021, kept);	/* 0x18 + 8 x 1021 = 8192 */
	/* little-endian: one entry 0x0102030405060708 */
	e[0] = 0x0102030405060708ULL;
	CHECK(ssc_drt_build(slot, e, 1, NULL) == 0);
	CHECK(slot[0x18] == 0x08 && slot[0x1F] == 0x01 && slot[0x10] == 1);
	CHECK(ssc_drt_build(slot, e, SSC_DRT_MAX + 1, NULL) == -EINVAL);
}

static void test_forms(void)
{
	static const u64 four[] = { 0, 2, 4, 6 };
	static const u64 high[] = { 3, 1500, 5000, 70000 };
	static const u64 one[] = { 9 };
	struct ssc_drt drt;
	u64 v;

	/* one group in flight: the lowest other existing group is added */
	CHECK(setup(&drt, 4, four) == 0);
	CHECK(drt.n_groups == 4);
	v = 4;
	CHECK(mark(&drt, &v, 1) == 0);
	CHECK(drt.n_entries == 2 && drt.entries[0] == 0 &&
	      drt.entries[1] == 4);
	ssc_drt_free(&drt);
	CHECK(setup(&drt, 4, four) == 0);
	v = 0;
	CHECK(mark(&drt, &v, 1) == 0);
	CHECK(drt.n_entries == 2 && drt.entries[0] == 0 &&
	      drt.entries[1] == 2);
	/* two in flight: those two, sorted, no addition */
	ssc_drt_free(&drt);
	CHECK(setup(&drt, 4, four) == 0);
	ssc_drt_want(&drt, (u32)ssc_drt_find(&drt, 6));
	ssc_drt_want(&drt, (u32)ssc_drt_find(&drt, 2));
	ssc_drt_want(&drt, (u32)ssc_drt_find(&drt, 6));
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	CHECK(drt.n_next == 2 && drt.next[0] == 2 && drt.next[1] == 6);
	ssc_drt_done(&drt, 0);
	CHECK(ssc_drt_find(&drt, 5) == -ENOENT);
	ssc_drt_free(&drt);

	/* a single group in the space: that group twice */
	CHECK(setup(&drt, 1, one) == 0);
	v = 9;
	CHECK(mark(&drt, &v, 1) == 0);
	CHECK(drt.n_entries == 2 && drt.entries[0] == 9 &&
	      drt.entries[1] == 9);
	ssc_drt_free(&drt);

	/* group numbers above 1020 (F-WR-007 G3) */
	CHECK(setup(&drt, 4, high) == 0);
	v = 70000;
	CHECK(mark(&drt, &v, 1) == 0);
	CHECK(drt.n_entries == 2 && drt.entries[0] == 3 &&
	      drt.entries[1] == 70000);
	ssc_drt_free(&drt);
	CHECK(setup(&drt, 4, high) == 0);
	ssc_drt_want(&drt, (u32)ssc_drt_find(&drt, 5000));
	ssc_drt_want(&drt, (u32)ssc_drt_find(&drt, 1500));
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	CHECK(drt.n_next == 2 && drt.next[0] == 1500 && drt.next[1] == 5000);
	ssc_drt_done(&drt, 0);
	ssc_drt_free(&drt);
}

static void test_limit(void)
{
	static u8 slot[SSC_DRT_SLOT];
	static u64 e[SSC_DRT_MAX];
	struct ssc_drt drt;
	u64 seq;
	u32 i;

	/* 1021 groups, every one in flight: 1021 entries, a full slot */
	CHECK(setup(&drt, SSC_DRT_MAX, NULL) == 0);
	for (i = 0; i < SSC_DRT_MAX; i++)
		CHECK(ssc_drt_want(&drt, i) == 1);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	CHECK(drt.n_next == SSC_DRT_MAX && drt.next[1020] == 1020);
	CHECK(ssc_drt_build(slot, drt.next, drt.n_next, NULL) == 0);
	CHECK(parse_slot(slot, &seq, e) == (int)SSC_DRT_MAX);
	ssc_drt_done(&drt, 0);
	CHECK(drt.n_entries == SSC_DRT_MAX);
	ssc_drt_free(&drt);
	/* 1022 groups refuse (FR-017) */
	CHECK(setup(&drt, SSC_DRT_MAX + 1, NULL) == -EINVAL);

	/*
	 * FR-032: more than 1021 entries is refused by select, nothing is
	 * written; the state is built by hand, as init refuses such a space
	 */
	CHECK(setup(&drt, 4, NULL) == 0);
	ssc_kfree(drt.grp);
	drt.grp = ssc_calloc(SSC_DRT_MAX + 1, sizeof(*drt.grp));
	drt.n_groups = SSC_DRT_MAX + 1;
	for (i = 0; i < drt.n_groups; i++) {
		drt.grp[i].vunit = i;
		drt.grp[i].marked = i < SSC_DRT_MAX;
		drt.grp[i].pending = 1;
	}
	CHECK(ssc_drt_want(&drt, SSC_DRT_MAX) == 1);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == -ENOSPC);
	CHECK(!drt.busy);
	CHECK(ssc_drt_select(&drt, SSC_DRT_REMOVE) == -EAGAIN);
	/* group 7 becomes a candidate: removed, then the new group fits */
	drt.grp[7].pending = 0;
	CHECK(ssc_drt_select(&drt, SSC_DRT_REMOVE) == 0);
	CHECK(drt.n_next == SSC_DRT_MAX - 1 && drt.next[7] == 8);
	ssc_drt_done(&drt, 0);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	CHECK(drt.n_next == SSC_DRT_MAX && drt.next[SSC_DRT_MAX - 1] ==
	      SSC_DRT_MAX);
	ssc_drt_done(&drt, 0);
	ssc_drt_free(&drt);
}

static void test_removal(void)
{
	struct ssc_drt drt;
	u8 slot[SSC_DRT_SLOT];
	u64 f1, f2, f3;
	int g2, g3;

	CHECK(setup(&drt, 5, NULL) == 0);
	g2 = ssc_drt_find(&drt, 2);
	g3 = ssc_drt_find(&drt, 3);
	CHECK(g2 == 2 && g3 == 3);
	/* FR-030: no write into a group before it is durable in the table */
	CHECK(ssc_drt_write_begin(&drt, 2) == -EAGAIN);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == -EALREADY);
	CHECK(ssc_drt_want(&drt, 2) == 1);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == -EBUSY);
	CHECK(ssc_drt_write_begin(&drt, 2) == -EAGAIN);	/* not durable yet */
	ssc_drt_done(&drt, 0);
	CHECK(drt.n_entries == 2 && drt.entries[0] == 0 &&
	      drt.entries[1] == 2);
	CHECK(ssc_drt_want(&drt, 2) == 0);
	/* the added group is marked and has no write: a candidate at once */
	CHECK(ssc_drt_cand(&drt, 0));
	CHECK(ssc_drt_cand(&drt, 2));

	/* FR-033: in flight, then completed, then flushed */
	CHECK(ssc_drt_write_begin(&drt, 2) == 0);
	CHECK(ssc_drt_write_begin(&drt, 2) == 0);
	CHECK(!ssc_drt_cand(&drt, 2));
	f1 = ssc_drt_flush_begin(&drt);
	ssc_drt_write_end(&drt, 2, 0);
	ssc_drt_flush_end(&drt, f1, 0);
	CHECK(!ssc_drt_cand(&drt, 2));		/* one still in flight */
	f2 = ssc_drt_flush_begin(&drt);
	ssc_drt_write_end(&drt, 2, 0);		/* after f2 started */
	ssc_drt_flush_end(&drt, f2, 0);
	CHECK(!ssc_drt_cand(&drt, 2));
	f3 = ssc_drt_flush_begin(&drt);
	ssc_drt_flush_end(&drt, f3, 0);
	CHECK(ssc_drt_cand(&drt, 2));
	/* a new write makes it wait for the next flush again */
	CHECK(ssc_drt_write_begin(&drt, 2) == 0);
	ssc_drt_write_end(&drt, 2, 0);
	CHECK(!ssc_drt_cand(&drt, 2));
	/* flushes may end out of order: an older one covers less */
	f1 = ssc_drt_flush_begin(&drt);
	CHECK(ssc_drt_write_begin(&drt, 2) == 0);
	ssc_drt_write_end(&drt, 2, 0);
	f2 = ssc_drt_flush_begin(&drt);
	ssc_drt_flush_end(&drt, f1, 0);
	CHECK(!ssc_drt_cand(&drt, 2));
	ssc_drt_flush_end(&drt, f2, 0);
	CHECK(ssc_drt_cand(&drt, 2));

	/* group 3 joins: 0, 2, 3 marked; 3 written, not flushed */
	CHECK(ssc_drt_want(&drt, 3) == 1);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	CHECK(drt.n_next == 3);
	ssc_drt_done(&drt, 0);
	CHECK(ssc_drt_write_begin(&drt, 3) == 0);
	ssc_drt_write_end(&drt, 3, 0);
	CHECK(ssc_drt_select(&drt, SSC_DRT_CLEAR) == -EBUSY);
	/* removal leaves 3, alone: the lowest other group is added */
	CHECK(ssc_drt_select(&drt, SSC_DRT_REMOVE) == 0);
	CHECK(drt.n_next == 2 && drt.next[0] == 0 && drt.next[1] == 3);
	/* while 2 is being removed it takes no write and counts as unmarked */
	CHECK(ssc_drt_write_begin(&drt, 2) == -EAGAIN);
	CHECK(ssc_drt_want(&drt, 2) == 1);
	CHECK(ssc_drt_write_begin(&drt, 3) == 0);
	ssc_drt_write_end(&drt, 3, 0);
	ssc_drt_done(&drt, 0);
	CHECK(!drt.grp[2].marked && drt.grp[2].want);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	CHECK(drt.n_next == 3);
	ssc_drt_done(&drt, 0);
	CHECK(ssc_drt_write_begin(&drt, 2) == 0);
	ssc_drt_write_end(&drt, 2, 0);

	/* release: clear once everything is flushed (FR-034) */
	CHECK(ssc_drt_select(&drt, SSC_DRT_CLEAR) == -EBUSY);
	f1 = ssc_drt_flush_begin(&drt);
	ssc_drt_flush_end(&drt, f1, 0);
	CHECK(ssc_drt_select(&drt, SSC_DRT_CLEAR) == 0);
	CHECK(drt.n_next == 0);
	CHECK(ssc_drt_build(slot, drt.next, drt.n_next, NULL) == 0);
	CHECK(get_le(slot + 0x14, 4) == 0xE6BEFC97U);
	ssc_drt_done(&drt, 0);
	CHECK(drt.n_entries == 0 && !drt.grp[0].marked);
	CHECK(ssc_drt_write_begin(&drt, 3) == -EAGAIN);

	/* FR-037: a failed write leaves its group marked, no more writes */
	CHECK(ssc_drt_want(&drt, 4) == 1);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	ssc_drt_done(&drt, 0);
	CHECK(ssc_drt_write_begin(&drt, 4) == 0);
	ssc_drt_write_end(&drt, 4, -EIO);
	CHECK(drt.failed);
	CHECK(ssc_drt_write_begin(&drt, 4) == -EIO);
	CHECK(ssc_drt_select(&drt, SSC_DRT_CLEAR) == -EIO);
	CHECK(ssc_drt_select(&drt, SSC_DRT_REMOVE) == -EIO);
	CHECK(drt.grp[4].marked);
	ssc_drt_free(&drt);

	/* a failed table write fails the device too */
	CHECK(setup(&drt, 3, NULL) == 0);
	ssc_drt_want(&drt, 1);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	ssc_drt_done(&drt, -EIO);
	CHECK(drt.failed && !drt.busy && !drt.grp[1].marked);
	CHECK(ssc_drt_write_begin(&drt, 1) == -EIO);
	ssc_drt_free(&drt);

	/* a failed flush fails the device */
	CHECK(setup(&drt, 3, NULL) == 0);
	f1 = ssc_drt_flush_begin(&drt);
	ssc_drt_flush_end(&drt, f1, -EIO);
	CHECK(drt.failed);
	ssc_drt_free(&drt);

	/* not a mirror */
	{
		struct ssc_space sp;

		mirror(&sp, 2, NULL);
		sp.res = SSC_SIMPLE;
		CHECK(ssc_drt_init(&drt, &sp) == -EINVAL);
	}
}

static void test_filler(void)
{
	struct ssc_drt drt;
	u64 f;

	/* 0 and 2 marked, 2 in flight: removing 0 would add 0 back */
	CHECK(setup(&drt, 3, NULL) == 0);
	CHECK(ssc_drt_want(&drt, 2) == 1);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	ssc_drt_done(&drt, 0);
	CHECK(ssc_drt_write_begin(&drt, 2) == 0);
	CHECK(ssc_drt_cand(&drt, 0) && !ssc_drt_cand(&drt, 2));
	CHECK(ssc_drt_select(&drt, SSC_DRT_REMOVE) == -EAGAIN);
	CHECK(!drt.busy && !drt.grp[0].next && !drt.grp[2].next);
	/* once 2 is durable both go: the clean table */
	ssc_drt_write_end(&drt, 2, 0);
	f = ssc_drt_flush_begin(&drt);
	ssc_drt_flush_end(&drt, f, 0);
	CHECK(ssc_drt_select(&drt, SSC_DRT_REMOVE) == 0);
	CHECK(drt.n_next == 0);
	ssc_drt_done(&drt, 0);
	CHECK(drt.n_entries == 0 && !drt.grp[0].marked && !drt.grp[2].marked);
	CHECK(ssc_drt_select(&drt, SSC_DRT_REMOVE) == -EAGAIN);
	ssc_drt_free(&drt);
}

/* spec 005 T043: suspect groups (FR-084) */
static void test_suspect(void)
{
	struct ssc_space sp;
	struct ssc_drt drt;
	char err[128];

	mirror(&sp, 4, NULL);
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	CHECK(ssc_drt_init(&drt, &sp) == 0);
	CHECK(!ssc_drt_suspect(&drt, &sp, 0, sp.size) &&
	      ssc_drt_n_suspect(&drt) == 0);
	/* a failed write makes its group suspect, for good */
	ssc_drt_want(&drt, 2);
	CHECK(ssc_drt_select(&drt, SSC_DRT_MARK) == 0);
	ssc_drt_done(&drt, 0);
	CHECK(ssc_drt_write_begin(&drt, 2) == 0);
	ssc_drt_write_end(&drt, 2, -EIO);
	CHECK(ssc_drt_suspect(&drt, &sp, 2 * UNIT_BYTES, 512));
	CHECK(ssc_drt_suspect(&drt, &sp, UNIT_BYTES, UNIT_BYTES + 1));
	CHECK(!ssc_drt_suspect(&drt, &sp, UNIT_BYTES, UNIT_BYTES));
	CHECK(!ssc_drt_suspect(&drt, &sp, 3 * UNIT_BYTES, UNIT_BYTES));
	CHECK(!ssc_drt_suspect(&drt, &sp, 2 * UNIT_BYTES, 0));
	/* set by the caller for every group of a failed request */
	ssc_drt_set_suspect(&drt, 0);
	CHECK(ssc_drt_suspect(&drt, &sp, 0, 1) && ssc_drt_n_suspect(&drt) == 2);
	ssc_drt_free(&drt);
}

int main(void)
{
	crc_init();
	RUN(test_crc);
	RUN(test_slots);
	RUN(test_forms);
	RUN(test_limit);
	RUN(test_removal);
	RUN(test_filler);
	RUN(test_suspect);
	TEST_DONE("drt_test");
}
