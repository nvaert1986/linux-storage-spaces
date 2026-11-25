// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_overlay.c - libFuzzer harness for the write-back cache (F-MAP-008)
 * and parity journal (F-MAP-010) parsers (spec 002 T012). Byte 0 picks
 * the parser (even: cache, odd: journal); the rest is the internal
 * space's content. The parity space they serve is fixed: 3 columns,
 * single parity, 4 KiB interleave, 1 GiB, GUID of guid_fill(40) (the
 * seeds use the same). Every overlay entry must lie inside the space and,
 * for the cache, inside the cache space.
 */
#include <stdlib.h>
#include "sspaces_int.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct sspaces_space s = { 0 };
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct ss_overlay o;
	u32 i;
	int ret, k;

	if (size < 1 || size > (4U << 20))
		return 0;
	for (k = 0; k < 16; k++)
		s.guid[k] = (u8)(40 * 17 + k * 3 + 1);
	s.name = "fuzz";
	s.size = 1ULL << 30;
	s.columns = 3;
	s.redundancy = 1;
	s.copies = 1;
	s.interleave = 4096;
	s.col_extent = 256ULL << 20;
	s.group_units = 2;
	s.resiliency = SSPACES_PARITY;
	r = ss_reader_mem(data + 1, size - 1);
	if (!r)
		return 0;
	ret = data[0] & 1 ? ss_journal_load(r, &s, &o, &err) :
	      ss_cache_load(r, &s, &o, &err);
	if (!ret) {
		for (i = 0; i < o.n; i++) {
			const struct ss_ov_entry *e = &o.e[i];

			if (!e->len || e->voff > s.size ||
			    e->len > s.size - e->voff || e->len > o.maxlen)
				abort();
			if (!o.journal && (e->src > size - 1 ||
					   e->len > size - 1 - e->src))
				abort();
			if (o.journal && (e->src < e->jentry ||
					  e->src + e->len >
					  e->jentry + (u64)e->jsect * 512))
				abort();
			if (i && e->voff < o.e[i - 1].voff)
				abort();
		}
	}
	ss_overlay_free(&o);
	sspaces_space_close(r);
	return 0;
}
