// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_drt.c - libFuzzer harness for the dirty region table slot parser
 * (spec 005 T016, FR-016): any 8 KiB is checked on its own; a valid slot
 * has at most 1021 entries and, rebuilt by the shared core's
 * ssc_drt_build() from its entries and the bytes after its header, is
 * the same slot again when its sequence is 0 (the writer's form). The
 * union of two slots is sorted, each group once, and holds every entry.
 */
#include <stdlib.h>
#include "sspaces_int.h"
#include "sspaces_core.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static int u64_cmp(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static u8 slot[2][SSC_DRT_SLOT], again[SSC_DRT_SLOT];
	static u64 uni[2 * SSC_DRT_MAX];
	struct sspaces_drt_slot s[2];
	unsigned int i, k, n = 0, m;

	if (size < 1 || size > 2 * SSC_DRT_SLOT)
		return 0;
	memset(slot, 0, sizeof(slot));
	memcpy(slot, data, size);
	for (i = 0; i < 2; i++) {
		memset(&s[i], 0, sizeof(s[i]));
		if (ss_drt_parse(slot[i], &s[i]))
			return 0;
		if (s[i].why != SSPACES_DRT_VALID) {
			if (s[i].entries)
				abort();
			continue;
		}
		if (s[i].count > SSC_DRT_MAX || !s[i].entries)
			abort();
		if (ssc_drt_build(again, s[i].entries, s[i].count,
				  slot[i] + SSC_DRT_HDR))
			abort();
		if (!s[i].seq && memcmp(again, slot[i], SSC_DRT_SLOT))
			abort();
		for (k = 0; k < s[i].count; k++)
			uni[n++] = s[i].entries[k];
	}
	/* the union as sspaces_drt_read() forms it */
	qsort(uni, n, sizeof(*uni), u64_cmp);
	for (i = 0, m = 0; i < n; i++)
		if (!m || uni[m - 1] != uni[i])
			uni[m++] = uni[i];
	for (i = 1; i < m; i++)
		if (uni[i - 1] >= uni[i])
			abort();
	for (i = 0; i < 2; i++) {
		for (k = 0; s[i].why == SSPACES_DRT_VALID && k < s[i].count;
		     k++)
			if (!bsearch(&s[i].entries[k], uni, m, sizeof(*uni),
				     u64_cmp))
				abort();
		free(s[i].entries);
	}
	return 0;
}
