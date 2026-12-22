// SPDX-License-Identifier: GPL-2.0-only
/*
 * scan_test.c - the container layer on synthetic images (spec 001 T008):
 * GPT, drive header, store header, slots, record assembly and the choice
 * of the database copy.
 */
#include <errno.h>
#include <string.h>
#include "build.h"
#include "sspaces.h"
#include "test.h"

#define PART_SIZE	(64 * 1024)

static uint8_t pool_a[16], pool_b[16], drv[8][16], zero[16];

/*
 * a partition image with a drive header, store header and two records,
 * starting at slot @first
 */
static void member_at(struct img *im, const uint8_t *pool, int d,
		      uint64_t seq, uint16_t flags, uint32_t first)
{
	struct body b = { .n = 0 };

	bi_init(im, PART_SIZE, 0);
	im->next_slot = first;
	bi_drive_hdr(im, 3, pool, drv[d], flags);
	if (!(flags & 1))
		return;
	bi_store_hdr(im, pool, seq);
	bb_pool16(&b, pool, "examplepool");
	bi_record(im, 1, 16, &b);
	bb_drive8(&b, 7, drv[0], "disk-a");	/* same database everywhere */
	bi_record(im, 2, 8, &b);
}

static void member(struct img *im, const uint8_t *pool, int d, uint64_t seq,
		   uint16_t flags)
{
	member_at(im, pool, d, seq, flags, 8);
}

static struct sspaces_set *scan(struct img *ims, unsigned int n)
{
	const uint8_t *bufs[8];
	size_t lens[8];
	struct sspaces_err err;
	unsigned int i;

	for (i = 0; i < n; i++) {
		bufs[i] = ims[i].buf;
		lens[i] = ims[i].size;
	}
	return sspaces_scan_mem(bufs, lens, n, &err);
}

static void test_valid(void)
{
	struct img im;
	struct sspaces_set *s;

	member(&im, pool_a, 0, 5, 1);
	s = scan(&im, 1);
	CHECK(s && s->n_pools == 1 && s->n_failed == 0);
	if (s && s->n_pools == 1) {
		const struct sspaces_pool *p = &s->pools[0];

		CHECK(!p->error.code);
		CHECK(!memcmp(p->guid, pool_a, 16));
		CHECK(p->seq == 5);
		CHECK(p->n_records == 2);
		CHECK(p->records[0].type == 1 && p->records[0].version == 16);
		CHECK(p->records[1].type == 2 &&
		      p->records[1].first_slot > p->records[0].first_slot);
		CHECK(p->members[0].has_db && !p->members[0].db_old);
	}
	sspaces_free(s);
	bi_free(&im);
}

static void test_gpt(void)
{
	struct img im;
	struct sspaces_set *s;
	struct body b = { .n = 0 };

	/* partition at LBA 128, 128 KiB long, on a 256 KiB disk */
	bi_init(&im, 256 * 1024, 128 * 512);
	bi_gpt(&im, 128, 128 + 256 - 1);
	bi_drive_hdr(&im, 3, pool_a, drv[0], 1);
	bi_store_hdr(&im, pool_a, 3);
	bb_pool16(&b, pool_a, "examplepool");
	bi_record(&im, 1, 16, &b);
	s = scan(&im, 1);
	CHECK(s && s->n_pools == 1 && s->n_failed == 0);
	if (s && s->n_pools == 1) {
		CHECK(s->pools[0].members[0].part_start == 128 * 512);
		CHECK(s->pools[0].members[0].part_size == 256 * 512);
		CHECK(s->pools[0].n_records == 1);
	}
	sspaces_free(s);
	/* a damaged entry array */
	im.buf[1024 + 0x20] ^= 1;
	s = scan(&im, 1);
	CHECK(s && s->n_pools == 0 && s->n_failed == 1 &&
	      s->failed[0].err.code == -EINVAL);
	sspaces_free(s);
	/* no GPT at all */
	memset(im.buf, 0, 4096);
	s = scan(&im, 1);
	CHECK(s && s->n_failed == 1 && s->failed[0].err.code == -ENOENT);
	sspaces_free(s);
	bi_free(&im);
}

/* one change to a valid member; the scan must fail with @code */
static void expect_pool_err(struct img *im, int code, const char *what)
{
	struct sspaces_set *s = scan(im, 1);
	int got = !s ? 1 : s->n_failed ? s->failed[0].err.code :
		  s->n_pools ? s->pools[0].error.code : 0;

	if (got != code)
		fprintf(stderr, "%s: got %d, expected %d\n", what, got, code);
	CHECK(got == code);
	sspaces_free(s);
}

static void test_refusals(void)
{
	struct img im;

	member(&im, pool_a, 0, 5, 1);
	im.buf[0x30] ^= 1;			/* drive header CRC */
	expect_pool_err(&im, -EINVAL, "drive header crc");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_drive_hdr(&im, 2, pool_a, drv[0], 1);	/* same layout as 3 */
	expect_pool_err(&im, 0, "drive header version 2");
	bi_drive_hdr(&im, 1, pool_a, drv[0], 1);
	expect_pool_err(&im, -EOPNOTSUPP, "drive header version 1");
	bi_drive_hdr(&im, 3, pool_a, drv[0], 3);
	expect_pool_err(&im, -EINVAL, "drive header flag bit 1");
	bi_drive_hdr(&im, 3, zero, drv[0], 1);
	expect_pool_err(&im, -EINVAL, "zero pool GUID");
	bi_drive_hdr(&im, 3, pool_a, zero, 1);
	expect_pool_err(&im, -EINVAL, "zero drive GUID");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	im.buf[0x1000 + 0x50] ^= 1;		/* store header CRC */
	expect_pool_err(&im, -EINVAL, "store header crc");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_count(&im, 40);			/* free slots formatted */
	expect_pool_err(&im, 0, "free slots");
	memset(im.buf + 0x1000 + 64 * 30, 0, 4);	/* no signature */
	expect_pool_err(&im, -EINVAL, "slot without signature");
	memset(im.buf + 0x1000 + 64 * 30, 0, 64);
	expect_pool_err(&im, -EINVAL, "zero slot below the count");
	bi_count(&im, 40);
	memset(im.buf + 0x1000 + 64 * 41, 0x5A, 64);	/* past the count */
	expect_pool_err(&im, 0, "slots past the count are not read");
	bi_count(&im, (PART_SIZE - 0x1000) / 64 + 1);
	expect_pool_err(&im, -EINVAL, "slot count past the partition");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	im.buf[0x1000 + 0x27] = 32;		/* slot size */
	bi_count(&im, 10);
	expect_pool_err(&im, -EINVAL, "slot size 32");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_count(&im, 7);			/* below the header slots */
	expect_pool_err(&im, -EINVAL, "slot count 7");
	im.buf[0x1000 + 0x20] = 0;		/* capacity 0x00FFFF80 -> ... */
	im.buf[0x1000 + 0x21] = 0;
	im.buf[0x1000 + 0x22] = 0;
	im.buf[0x1000 + 0x23] = 9;		/* capacity 9 */
	bi_count(&im, 10);
	expect_pool_err(&im, -EINVAL, "slot count above capacity");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_count(&im, 31);
	bi_slot(&im, 30, 30, 0, 0, 0);		/* a free slot */
	expect_pool_err(&im, 0, "free slot");
	bi_slot(&im, 30, 30, 31, 0, 1);		/* first slot above itself */
	expect_pool_err(&im, -EINVAL, "first slot above its own");
	bi_slot(&im, 30, 30, 30, 1, 1);		/* index not below count */
	expect_pool_err(&im, -EINVAL, "fragment index");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_slot(&im, 9, 10, 9, 0, 1);		/* wrong slot number */
	expect_pool_err(&im, -EINVAL, "slot number");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_slot(&im, 9, 9, 9, 0, 2);		/* second fragment missing */
	expect_pool_err(&im, -EINVAL, "missing fragment");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_count(&im, 21);
	bi_slot(&im, 20, 20, 9, 0, 1);		/* fragment 0 twice */
	expect_pool_err(&im, -EINVAL, "fragment twice");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	bi_slot(&im, 9, 9, 4, 0, 1);		/* first slot in the header */
	expect_pool_err(&im, -EINVAL, "first slot in the store header");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	im.buf[0x1000 + 64 * 8 + 16 + 6] = 0x40; /* body length 0x40xx */
	expect_pool_err(&im, -EINVAL, "body longer than its fragments");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 0);		/* no database copy */
	expect_pool_err(&im, -ENOENT, "no database copy");
	bi_free(&im);

	member(&im, pool_a, 0, 5, 1);
	im.size = 300;				/* too short for a header */
	expect_pool_err(&im, -ENOENT, "truncated");
	im.size = 0x1100;			/* too short for slots */
	expect_pool_err(&im, -EINVAL, "no slots");
	bi_free(&im);
}

static void test_copies(void)
{
	struct img im[3];
	struct sspaces_set *s;

	/* member 1 was away: its copy is older */
	member(&im[0], pool_a, 0, 6, 1);
	member(&im[1], pool_a, 1, 2, 1);
	member(&im[2], pool_a, 2, 6, 1);
	s = scan(im, 3);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	if (s && s->n_pools == 1) {
		CHECK(s->pools[0].seq == 6);
		CHECK(s->pools[0].members[1].db_old);
		CHECK(!s->pools[0].members[0].db_old);
		CHECK(s->pools[0].db_member == 0);
	}
	sspaces_free(s);

	/* the same records in other slots: equal */
	bi_free(&im[2]);
	member_at(&im[2], pool_a, 2, 6, 1, 20);
	s = scan(im, 3);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	sspaces_free(s);

	/* the same sequence, other records: refused */
	im[2].buf[0x1000 + 64 * 20 + 16 + 8 + 10] ^= 1;	/* in the GUID */
	s = scan(im, 3);
	CHECK(s && s->n_pools == 1 && s->pools[0].error.code == -EINVAL);
	sspaces_free(s);

	/* a damaged copy is left out; another one with its sequence is read */
	im[2].buf[0x1000 + 64 * 20 + 16 + 8 + 10] ^= 1;
	im[2].buf[0x1000 + 64 * 21] = 'X';	/* a slot without signature */
	s = scan(im, 3);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	if (s && s->n_pools == 1) {
		CHECK(s->pools[0].members[2].db_err.code == -EINVAL);
		CHECK(s->pools[0].seq == 6 && s->pools[0].db_member == 0);
		/* review L4: that member may be behind: stale, Warning */
		CHECK(s->pools[0].members[2].stale);
		CHECK(!s->pools[0].members[0].stale);
	}
	sspaces_free(s);

	/* the newest copy fails on its only member: never an older copy */
	s = scan((struct img[]){ im[1], im[2] }, 2);
	CHECK(s && s->n_pools == 1 && s->pools[0].error.code == -EINVAL);
	sspaces_free(s);

	/* a store header that fails its checks is no candidate (Windows) */
	im[2].buf[0x1000 + 0x50] ^= 1;
	s = scan((struct img[]){ im[1], im[2] }, 2);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	if (s && s->n_pools == 1) {
		CHECK(s->pools[0].seq == 2 && s->pools[0].db_member == 0);
		CHECK(s->pools[0].members[1].db_err.code == -EINVAL);
	}
	sspaces_free(s);
	im[2].buf[0x1000 + 0x50] ^= 1;

	/* every copy damaged */
	s = scan(&im[2], 1);
	CHECK(s && s->n_pools == 1 && s->pools[0].error.code == -EINVAL);
	sspaces_free(s);

	/* a store state other than 1 refuses the pool */
	bi_free(&im[2]);
	member(&im[2], pool_a, 2, 6, 1);
	im[2].buf[0x1000 + 0x31] = 3;
	im[2].buf[0x1000 + 0x0C] = 0;
	im[2].buf[0x1000 + 0x0D] = 0;
	im[2].buf[0x1000 + 0x0E] = 0;
	im[2].buf[0x1000 + 0x0F] = 0;
	{
		uint32_t c = sspaces_crc32(0, im[2].buf + 0x1000, 512);

		im[2].buf[0x1000 + 0x0C] = c >> 24;
		im[2].buf[0x1000 + 0x0D] = (c >> 16) & 0xFF;
		im[2].buf[0x1000 + 0x0E] = (c >> 8) & 0xFF;
		im[2].buf[0x1000 + 0x0F] = c & 0xFF;
	}
	s = scan(im, 3);
	CHECK(s && s->n_pools == 1 && s->pools[0].error.code == -EOPNOTSUPP);
	sspaces_free(s);

	/* a record version without a table refuses the pool */
	bi_free(&im[2]);
	member(&im[2], pool_a, 2, 6, 1);
	im[2].buf[0x1000 + 64 * 8 + 16 + 1] = 99;
	s = scan(im, 3);
	CHECK(s && s->n_pools == 1 && s->pools[0].error.code == -EOPNOTSUPP);
	sspaces_free(s);

	/* the same member twice */
	s = scan((struct img[]){ im[0], im[0] }, 2);
	CHECK(s && s->n_pools == 1 && s->pools[0].error.code == -EINVAL);
	sspaces_free(s);

	/* a member of another pool is another pool */
	bi_free(&im[1]);
	member(&im[1], pool_b, 1, 4, 1);
	s = scan(im, 2);
	CHECK(s && s->n_pools == 2);
	if (s && s->n_pools == 2) {
		CHECK(!memcmp(s->pools[0].guid, pool_a, 16));
		CHECK(!memcmp(s->pools[1].guid, pool_b, 16));
		CHECK(s->pools[0].n_members == 1 && s->pools[1].n_members == 1);
	}
	sspaces_free(s);

	/* a store header that names another pool */
	bi_free(&im[1]);
	member(&im[1], pool_a, 1, 6, 1);
	bi_store_hdr(&im[1], pool_b, 6);
	s = scan(&im[1], 1);
	CHECK(s && s->n_pools == 1 && s->pools[0].error.code == -EINVAL);
	sspaces_free(s);

	bi_free(&im[0]);
	bi_free(&im[1]);
	bi_free(&im[2]);
}

static void test_crc(void)
{
	/* the standard check value of CRC-32 */
	CHECK(sspaces_crc32(0, "123456789", 9) == 0xCBF43926);
	CHECK(sspaces_crc32(sspaces_crc32(0, "1234", 4), "56789", 5) ==
	      0xCBF43926);
}

static void test_guid_str(void)
{
	char s[SSPACES_GUID_STRLEN];
	uint8_t g[16];
	int i;

	for (i = 0; i < 16; i++)
		g[i] = (uint8_t)(0xA0 + i);
	sspaces_guid_str(g, s);
	CHECK(!strcmp(s, "{a0a1a2a3-a4a5-a6a7-a8a9-aaabacadaeaf}"));
}

/* review L12: option values, digits only and in range */
static void test_parse_uint(void)
{
	unsigned long v = 7;

	CHECK(!sspaces_parse_uint("8080", 65535, &v) && v == 8080);
	CHECK(!sspaces_parse_uint("65535", 65535, &v) && v == 65535);
	CHECK(sspaces_parse_uint("65536", 65535, &v) == -EINVAL);
	CHECK(sspaces_parse_uint("3x", 65535, &v) == -EINVAL);
	CHECK(sspaces_parse_uint("", 65535, &v) == -EINVAL);
	CHECK(sspaces_parse_uint("-1", 65535, &v) == -EINVAL);
	CHECK(sspaces_parse_uint("99999999999999999999999", ~0UL, &v) == -EINVAL);
}

/* review S6: control characters in text output as \xHH */
static void test_text(void)
{
	const char *plain = "space1 \xc3\xa9t\xc3\xa9";

	CHECK(sspaces_text(plain) == plain);
	CHECK(!strcmp(sspaces_text("a\x1b]0;x\x07\x62"), "a\\x1b]0;x\\x07b"));
	CHECK(!strcmp(sspaces_text("\xc2\x9b\x32J\x7f\n"),
		      "\\xc2\\x9b2J\\x7f\\x0a"));
	CHECK(!strcmp(sspaces_text("\xc2\xa0ok"), "\xc2\xa0ok"));
}

/* spec 005 T001: per copy the store state and both sequences (FR-012) */
static void test_store_state(void)
{
	struct img im[2];
	struct sspaces_set *s;
	const struct sspaces_member *m;

	member(&im[0], pool_a, 0, 6, 1);
	member(&im[1], pool_a, 1, 6, 1);
	/* a commit under way on member 1: state 2, +0x40 one above */
	bi_store_state(&im[1], 2, 6, 7);
	s = scan(im, 2);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	if (s && s->n_pools == 1) {
		m = s->pools[0].members;
		CHECK(m[0].db_state == 1 && m[0].db_seq == 6 &&
		      m[0].db_seq_next == 6);
		CHECK(m[1].db_state == 2 && m[1].db_seq == 6 &&
		      m[1].db_seq_next == 7);
		/* nothing new refused for reading */
		CHECK(s->pools[0].seq == 6 && !m[1].db_old);
	}
	sspaces_free(s);
	/* state 1 with sequences that differ stays refused for that copy */
	bi_store_state(&im[1], 1, 6, 7);
	s = scan(im, 2);
	CHECK(s && s->n_pools == 1 && !s->pools[0].error.code);
	if (s && s->n_pools == 1)
		CHECK(s->pools[0].members[1].db_err.code == -EINVAL);
	sspaces_free(s);
	/* state 3 is refused as before */
	bi_store_state(&im[1], 3, 6, 7);
	s = scan(im, 2);
	CHECK(s && s->n_pools == 1 &&
	      s->pools[0].error.code == -EOPNOTSUPP);
	sspaces_free(s);
	bi_free(&im[0]);
	bi_free(&im[1]);
}

int main(void)
{
	int i;

	guid_fill(pool_a, 1);
	guid_fill(pool_b, 2);
	for (i = 0; i < 8; i++)
		guid_fill(drv[i], (uint8_t)(10 + i));
	RUN(test_text);
	RUN(test_parse_uint);
	RUN(test_crc);
	RUN(test_guid_str);
	RUN(test_valid);
	RUN(test_gpt);
	RUN(test_refusals);
	RUN(test_copies);
	RUN(test_store_state);
	TEST_DONE("scan_test");
}
