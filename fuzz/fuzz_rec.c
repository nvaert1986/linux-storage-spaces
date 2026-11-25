// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_rec.c - libFuzzer harness for the record field tables (spec 001
 * T011): byte 0 is the record type, byte 1 the version, the rest the body.
 * Every field a table keeps must lie inside the body.
 */
#include <stdlib.h>
#include "sspaces_int.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct sspaces_record r = { 0 };
	struct sspaces_err err;
	struct ss_fields f;
	unsigned int k;

	if (size < 2 || size > 2 + 65535)
		return 0;
	r.type = data[0];
	r.version = data[1];
	r.body = data + 2;
	r.body_len = (uint16_t)(size - 2);
	if (ss_rec_decode(&r, &f, &err))
		return 0;
	for (k = 0; k < SS_K_MAX; k++) {
		const struct ss_field *x = &f.k[k];

		if (!(f.set & (1ULL << k)) || !x->p)
			continue;
		if (x->p < r.body || x->len > r.body_len ||
		    (size_t)(x->p - r.body) > r.body_len - x->len)
			abort();
	}
	return 0;
}
