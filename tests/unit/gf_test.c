// SPDX-License-Identifier: GPL-2.0-only
/*
 * gf_test.c - GF(16) and the Q coefficients (F-MAP-013) of the shared
 * read engine (dm/sspaces_core.c), checked against the values the fact
 * lists, and the bit-sliced piece multiplication against
 * symbol-by-symbol arithmetic.
 */
#include <string.h>
#include "sspaces_int.h"
#include "sspaces_core.h"
#include "test.h"

/* t for each k as F-MAP-013 lists it */
static u8 t_of(unsigned int k)
{
	if (k == 2 || k == 15)
		return 1;
	if (k == 3 || k == 5 || k == 13)
		return 2;
	if (k >= 6 && k <= 14)
		return 4;
	return 0;	/* k = 4: listed by its coefficients */
}

static void test_field(void)
{
	unsigned int a, b;

	CHECK(ssc_gf_mul(2, 9) == 1);	/* 1/2 = 9 */
	CHECK(ssc_gf_mul(8, 2) == 3);	/* x^3 * x = x^4 = x + 1 */
	for (a = 1; a < 16; a++) {
		CHECK(ssc_gf_mul((u8)a, ssc_gf_inv((u8)a)) == 1);
		for (b = 0; b < 16; b++)
			CHECK(ssc_gf_mul((u8)a, (u8)b) ==
			      ssc_gf_mul((u8)b, (u8)a));
	}
}

static void test_coeffs(void)
{
	u8 c[15];
	unsigned int k, j;

	CHECK(!ssc_gf_coeffs(4, c));
	CHECK(c[0] == 9 && c[1] == 1 && c[2] == 8 && c[3] == 2);
	for (k = 2; k <= 15; k++) {
		u8 t = t_of(k);

		if (!t)
			continue;
		CHECK(!ssc_gf_coeffs(k, c));
		for (j = 0; j < k; j++)
			CHECK(c[j] == ssc_gf_mul((u8)(j + 1), ssc_gf_inv(t)));
	}
	CHECK(ssc_gf_coeffs(0, c) == -EOPNOTSUPP);
	CHECK(ssc_gf_coeffs(16, c) == -EOPNOTSUPP);
}

/* symbol t of a chunk: bit t of each packet, LSB first in each byte */
static u8 sym(const u8 *chunk, unsigned int t)
{
	u8 s = 0;
	unsigned int b;

	for (b = 0; b < 4; b++)
		s |= ((chunk[b * 128 + t / 8] >> (t % 8)) & 1) << b;
	return s;
}

static void test_piece(void)
{
	u8 src[1024], dst[1024], acc[1024];
	unsigned int i, t, c;

	for (i = 0; i < sizeof(src); i++)
		src[i] = (u8)(i * 37 + 11);
	for (c = 0; c < 16; c++) {
		ssc_gf_mul_piece(dst, src, (u8)c, sizeof(src), false);
		for (i = 0; i < 2; i++)
			for (t = 0; t < 1024; t++)
				CHECK(sym(dst + 512 * i, t) ==
				      ssc_gf_mul((u8)c, sym(src + 512 * i, t)));
	}
	/* add: c*a + c*a = 0 */
	memset(acc, 0, sizeof(acc));
	ssc_gf_mul_piece(acc, src, 7, sizeof(src), true);
	ssc_gf_mul_piece(acc, src, 7, sizeof(src), true);
	for (i = 0; i < sizeof(acc); i++)
		CHECK(acc[i] == 0);
}

int main(void)
{
	RUN(test_field);
	RUN(test_coeffs);
	RUN(test_piece);
	TEST_DONE("gf_test");
}
