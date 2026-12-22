// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_rwcheck.c - libFuzzer harness for the read-write decision (spec
 * 005 T016, FR-005 to FR-018): crafted member images (the first byte
 * picks one member or two, as fuzz_db) are scanned, and every space of
 * every pool goes through sspaces_rw_check(). A refusal names its
 * requirement in its message; a grant of a mirror names its table space
 * and a table state; nothing reads out of bounds.
 */
#include <stdlib.h>
#include "sspaces_int.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	const uint8_t *bufs[2];
	struct sspaces_set *s;
	struct sspaces_err err;
	size_t lens[2];
	unsigned int n = 1, i, j;

	if (size < 1 || size > (1U << 20))
		return 0;
	if (data[0] & 1) {
		n = 2;
		lens[0] = (size - 1) / 2;
		lens[1] = size - 1 - lens[0];
		bufs[0] = data + 1;
		bufs[1] = data + 1 + lens[0];
	} else {
		lens[0] = size - 1;
		bufs[0] = data + 1;
	}
	s = sspaces_scan_mem(bufs, lens, n, &err);
	if (!s)
		return 0;
	for (i = 0; i < s->n_pools; i++)
		for (j = 0; j < s->pools[i].n_spaces + 1; j++) {
			struct sspaces_rw_verdict v;
			int ret = sspaces_rw_check(s, i, j, &v);

			if (ret == -EROFS &&
			    (v.granted || !v.req || !strstr(v.msg, v.req) ||
			     strncmp(v.msg, "read-write refused: ", 20)))
				abort();
			if (!ret && (!v.granted ||
				     (s->pools[i].spaces[j].resiliency ==
				      SSPACES_MIRROR &&
				      (v.table < 0 ||
				       v.table_state == SSPACES_TABLE_NONE))))
				abort();
			if (ret && ret != -EROFS && ret != -ENOMEM)
				abort();
			sspaces_rw_verdict_free(&v);
		}
	sspaces_free(s);
	return 0;
}
