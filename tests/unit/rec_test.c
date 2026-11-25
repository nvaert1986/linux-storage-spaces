// SPDX-License-Identifier: GPL-2.0-only
/*
 * rec_test.c - the record field tables (spec 001 T009 to T011; F-DB-011)
 * on invented record bodies. The bodies are written here from the
 * encodings of F-DB-011, independently of the library's tables.
 */
#include <string.h>
#include "build.h"
#include "sspaces_int.h"
#include "test.h"

#define MAXPOS	40

static struct sspaces_record rec(u8 type, u8 version, const struct body *b)
{
	struct sspaces_record r = {
		.type = type, .version = version, .first_slot = 8,
		.body_len = b->n, .body = b->b,
	};
	return r;
}

/*
 * a body: record ID @id, then one field per encoding character of @enc
 * (blanks ignored) with the integer @val[pos]; strings are "ab", GUIDs
 * the pattern of guid_fill(5), log2 bytes 2^@val[pos] when set, else 9
 */
static void put(struct body *b, u64 id, const char *enc, const u64 *val)
{
	unsigned int pos = 0;
	u8 g[16];

	guid_fill(g, 5);
	b->n = 0;
	bb_varint(b, id);
	for (; *enc; enc++) {
		u64 v = pos < MAXPOS ? val[pos] : 0;

		switch (*enc) {
		case ' ':
			continue;
		case 'V':
			bb_varint(b, v);
			break;
		case '1':
			bb_u8(b, (u8)v);
			break;
		case '2':
			bb_u16(b, (u16)v);
			break;
		case '4':
			bb_u16(b, (u16)(v >> 16));
			bb_u16(b, (u16)v);
			break;
		case '8':
			bb_u64(b, v);
			break;
		case 'L':
			bb_log2(b, v ? (u8)v : 9);
			break;
		case 'G':
			bb_guid(b, g);
			break;
		case 'S':
			bb_str(b, "ab");
			break;
		case 'B':
			bb_u16(b, 0);
			break;
		}
		pos++;
	}
}

static void pool_tail(struct body *b)
{
	int i;

	for (i = 1; i <= 3; i++) {
		bb_u8(b, (u8)i);
		bb_varint(b, 1);
		bb_varint(b, 2);
		bb_varint(b, 3);
		bb_varint(b, 4);
		bb_log2(b, 18);
	}
}

static void test_self_check(void)
{
	CHECK(ss_rec_self_check() == 0);
}

static void test_pool(void)
{
	static const char *const enc[] = {
		[13] = "VGSS2 1LL11 11V11 11VVB",
		[14] = "VGSS2 1LL11 181V1 111VV B",
		[15] = "VGSS2 1LL11 181V1 111VV VB",
		[16] = "VGSS2 1LL11 181V1 1111V VVB",
	};
	struct sspaces_err err;
	struct ss_fields f;
	struct sspaces_record r;
	struct body b;
	u64 val[MAXPOS] = { 0 };
	unsigned int v;

	val[5] = 29;
	val[6] = 9;
	val[7] = 12;
	val[11] = 256ULL << 20;
	for (v = 13; v <= 16; v++) {
		put(&b, 1, enc[v], val);
		pool_tail(&b);
		r = rec(SS_REC_POOL, (u8)v, &b);
		CHECK(!ss_rec_decode(&r, &f, &err));
		CHECK(f.id == 1);
		CHECK(f.k[SS_K_POOL_VERSION].v == 29);
		CHECK(f.k[SS_K_LSS].v == 512 && f.k[SS_K_PSS].v == 4096);
		CHECK(f.k[SS_K_NAME].v == 3 && f.k[SS_K_NAME].p[1] == 'a');
		/* version 13 has no unit size field */
		CHECK(v == 13 ? !(f.set & BIT(SS_K_UNIT)) :
		      f.k[SS_K_UNIT].v == 256ULL << 20);

		/* the body must end exactly after the tail */
		bb_u8(&b, 0);
		r = rec(SS_REC_POOL, (u8)v, &b);
		CHECK(ss_rec_decode(&r, &f, &err) == -EINVAL);
		/* and every truncation is refused */
		b.n -= 1;
		while (b.n > 0) {
			b.n--;
			r = rec(SS_REC_POOL, (u8)v, &b);
			CHECK(ss_rec_decode(&r, &f, &err) == -EINVAL);
		}
	}

	/* a log2 byte above 63; 0xFF means 0 */
	val[6] = 70;
	put(&b, 1, enc[16], val);
	pool_tail(&b);
	r = rec(SS_REC_POOL, 16, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EOPNOTSUPP);
	val[6] = 0xFF;
	put(&b, 1, enc[16], val);
	pool_tail(&b);
	r = rec(SS_REC_POOL, 16, &b);
	CHECK(!ss_rec_decode(&r, &f, &err) && f.k[SS_K_LSS].v == 0);
}

static void test_space(void)
{
	struct sspaces_err err;
	struct ss_fields f;
	struct sspaces_record r;
	struct body b;
	u64 val[MAXPOS] = { 0 };
	u8 g[16];

	/* version 17: positions of F-DB-006 and F-DB-011 */
	val[5] = 2;
	val[6] = 4ULL << 30;
	val[8] = 1;
	val[9] = 1ULL << 30;
	val[15] = 1;		/* one GUID in the tail */
	val[16] = 3;
	val[17] = 1;
	val[18] = 1;
	val[19] = 1;
	val[20] = 3;
	val[21] = 18;
	val[27] = 77;
	put(&b, 12, "VGSS2 1VV1V 11111 V1VVV VLVVV BVVVV VV", val);
	guid_fill(g, 6);
	bb_guid(&b, g);
	r = rec(SS_REC_SPACE, 17, &b);
	CHECK(!ss_rec_decode(&r, &f, &err));
	CHECK(f.id == 12 && f.k[SS_K_KIND].v == 2);
	CHECK(f.k[SS_K_SIZE].v == 4ULL << 30);
	CHECK(f.k[SS_K_PROVISIONING].v == 1);
	CHECK(f.k[SS_K_COL_EXTENT].v == 1ULL << 30);
	CHECK(f.k[SS_K_RESILIENCY].v == 3 && f.k[SS_K_REDUNDANCY].v == 1);
	CHECK(f.k[SS_K_COPIES].v == 1 && f.k[SS_K_PARITY_GROUPS].v == 1);
	CHECK(f.k[SS_K_COLUMNS].v == 3);
	CHECK(f.k[SS_K_INTERLEAVE].v == 256 * 1024);
	CHECK(f.k[SS_K_PARENT].v == 77);
	/* the GUID the count announces is missing */
	b.n -= 16;
	r = rec(SS_REC_SPACE, 17, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EINVAL);
	/* a huge count ends at the body's end */
	val[15] = ~0ULL;
	put(&b, 12, "VGSS2 1VV1V 11111 V1VVV VLVVV BVVVV VV", val);
	r = rec(SS_REC_SPACE, 17, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EINVAL);

	/* version 9 keeps the size in 256 MiB units */
	memset(val, 0, sizeof(val));
	val[6] = 16;
	val[14] = 3;
	val[18] = 3;
	val[23] = 5;
	put(&b, 12, "VGSS2 1VV1V 111V1 VVVVL VVBV", val);
	r = rec(SS_REC_SPACE, 9, &b);
	CHECK(!ss_rec_decode(&r, &f, &err));
	CHECK(f.k[SS_K_SIZE].v == 4ULL << 30);
	CHECK(f.k[SS_K_RESILIENCY].v == 3 && f.k[SS_K_COLUMNS].v == 3);
	CHECK(f.k[SS_K_PARENT].v == 5);
	/* a unit count that overflows in bytes */
	val[6] = 1ULL << 40;
	put(&b, 12, "VGSS2 1VV1V 111V1 VVVVL VVBV", val);
	r = rec(SS_REC_SPACE, 9, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EOPNOTSUPP);
}

static void test_drive(void)
{
	struct sspaces_err err;
	struct ss_fields f;
	struct sspaces_record r;
	struct body b;
	u64 val[MAXPOS] = { 0 };

	/* version 5: sizes in 256 MiB units, no model or serial */
	val[7] = 32;
	val[8] = 30;
	put(&b, 3, "VGSS2 11VV", val);
	r = rec(SS_REC_DRIVE, 5, &b);
	CHECK(!ss_rec_decode(&r, &f, &err));
	CHECK(f.k[SS_K_SIZE].v == 8ULL << 30);
	CHECK(f.k[SS_K_DATA_SIZE].v == 30ULL << 28);
	CHECK(!(f.set & BIT(SS_K_MODEL)));

	memset(val, 0, sizeof(val));
	val[14] = 8ULL << 30;
	val[15] = 7ULL << 30;
	put(&b, 3, "VGSS2 1SSSS 11GGV VV", val);
	r = rec(SS_REC_DRIVE, 8, &b);
	CHECK(!ss_rec_decode(&r, &f, &err));
	CHECK(f.k[SS_K_SIZE].v == 8ULL << 30);
	CHECK(f.k[SS_K_DATA_SIZE].v == 7ULL << 30);
	CHECK(f.k[SS_K_MODEL].v == 3 && f.k[SS_K_SERIAL].v == 3);
	r = rec(SS_REC_DRIVE, 7, &b);	/* one varint too many for 7 */
	CHECK(ss_rec_decode(&r, &f, &err) == -EINVAL);
}

static void test_extent_tier(void)
{
	struct sspaces_err err;
	struct ss_fields f;
	struct sspaces_record r;
	struct body b;
	u64 val[MAXPOS] = { 0 };

	val[3] = 12;
	val[4] = 8;
	val[5] = 1;
	val[6] = 2;
	val[7] = ~0ULL;
	val[8] = 5;
	val[9] = 3;
	put(&b, 0, "V2VVV VVVVV", val);
	r = rec(SS_REC_EXTENT, 5, &b);
	CHECK(!ss_rec_decode(&r, &f, &err));
	CHECK(f.id == 0 && f.k[SS_K_OWNER].v == 12 &&
	      f.k[SS_K_VUNIT].v == 8 && f.k[SS_K_COLUMN].v == 1 &&
	      f.k[SS_K_COPY].v == 2 && f.k[SS_K_DRIVE].v == 5 &&
	      f.k[SS_K_DUNIT].v == 3);

	/* tier 5: two pairs in the tail */
	memset(val, 0, sizeof(val));
	val[21] = 12;
	val[22] = 2;
	put(&b, 20, "VGSS2 11V11 111V1 VVVVL VV4", val);
	bb_u64(&b, 0);
	bb_u64(&b, 1ULL << 30);
	bb_u64(&b, 1);
	bb_u64(&b, 2);
	r = rec(SS_REC_TIER, 5, &b);
	CHECK(!ss_rec_decode(&r, &f, &err));
	CHECK(f.k[SS_K_PARENT].v == 12 && f.k[SS_K_PAIR_COUNT].v == 2);
	b.n -= 8;
	r = rec(SS_REC_TIER, 5, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EINVAL);

	/* tier 4: parent at 20 */
	memset(val, 0, sizeof(val));
	val[20] = 9;
	put(&b, 20, "VGSS2 11V11 11V1V VVVLV V4", val);
	r = rec(SS_REC_TIER, 4, &b);
	CHECK(!ss_rec_decode(&r, &f, &err) && f.k[SS_K_PARENT].v == 9);
}

static void test_unknown(void)
{
	struct sspaces_err err;
	struct ss_fields f;
	struct sspaces_record r;
	struct body b = { .n = 0 };

	bb_varint(&b, 1);
	r = rec(SS_REC_POOL, 12, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EOPNOTSUPP);
	r = rec(SS_REC_SPACE, 18, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EOPNOTSUPP);
	r = rec(SS_REC_COLUMN, 4, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EOPNOTSUPP);
	r = rec(SS_REC_METADATA, 2, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EOPNOTSUPP);
	CHECK(ss_rec_known(SS_REC_EXTENT, 5) && ss_rec_known(SS_REC_TIER, 4));

	/* a varint of 9 bytes does not fit in 64 bits */
	b.n = 0;
	bb_u8(&b, 9);
	memset(b.b + b.n, 1, 9);
	b.n += 9;
	r = rec(SS_REC_EXTENT, 6, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EOPNOTSUPP);
}

/* F-DB-012: a type 7 list of two members and a type 5 column record */
static void test_store_records(void)
{
	struct sspaces_err err;
	struct ss_fields f;
	struct sspaces_record r;
	struct body b;
	u64 val[MAXPOS] = { 0 };
	u8 g[16];

	val[0] = 6;		/* update counter */
	val[1] = 2;		/* two members */
	put(&b, 1, "VV", val);
	guid_fill(g, 1);
	bb_guid(&b, g);
	guid_fill(g, 2);
	bb_guid(&b, g);
	r = rec(SS_REC_METADATA, 1, &b);
	CHECK(!ss_rec_decode(&r, &f, &err) && f.k[SS_K_GUID_COUNT].v == 2);
	b.n -= 16;			/* one GUID short */
	r = rec(SS_REC_METADATA, 1, &b);
	CHECK(ss_rec_decode(&r, &f, &err) == -EINVAL);

	memset(val, 0, sizeof(val));
	val[0] = 4;		/* update counter */
	val[1] = 0;		/* group */
	val[2] = 6;		/* column */
	val[3] = 0;		/* copy */
	val[4] = 2;
	val[5] = 3;
	val[6] = 1;		/* state */
	put(&b, 1, "VVVVV 11", val);
	r = rec(SS_REC_COLUMN, 5, &b);
	CHECK(!ss_rec_decode(&r, &f, &err));
	CHECK(f.k[SS_K_GROUP].v == 0 && f.k[SS_K_COLUMN].v == 6 &&
	      f.k[SS_K_COPY].v == 0 && f.k[SS_K_STATE].v == 1);
}

int main(void)
{
	RUN(test_self_check);
	RUN(test_store_records);
	RUN(test_pool);
	RUN(test_space);
	RUN(test_drive);
	RUN(test_extent_tier);
	RUN(test_unknown);
	TEST_DONE("rec_test");
}
