// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_db.c - libFuzzer harness for the container layer (spec 001 T008):
 * GPT, drive header, store header, slots, record assembly and the choice
 * of the database copy. The first byte picks one member or two (the rest
 * split in halves); a refused pool hands out nothing, and in an accepted
 * one every index (members, drives, spaces, extents) is in range.
 */
#include <stdlib.h>
#include "sspaces_int.h"

static void check(const struct sspaces_set *s)
{
	unsigned int i, j;
	struct ss_fields f;
	struct sspaces_err e;

	for (i = 0; i < s->n_pools; i++) {
		const struct sspaces_pool *p = &s->pools[i];

		if (p->error.code) {
			if (p->n_records || p->records)
				abort();
			continue;
		}
		if (p->db_member >= p->n_members || !p->name)
			abort();
		for (j = 0; j < p->n_members; j++)
			if (p->members[j].drive >= (int)p->n_drives)
				abort();
		for (j = 0; j < p->n_drives; j++)
			if (p->drives[j].member >= (int)p->n_members ||
			    !p->drives[j].name || !p->drives[j].model)
				abort();
		for (j = 0; j < p->n_spaces; j++) {
			const struct sspaces_space *sp = &p->spaces[j];
			unsigned int k;

			if (sp->parent >= (int)p->n_spaces || !sp->columns ||
			    sp->health > SSPACES_FAILED || !sp->name)
				abort();
			for (k = 0; k < sp->n_extents; k++)
				if (sp->extents[k].drive >= p->n_drives ||
				    sp->extents[k].column >= sp->columns ||
				    (k && sp->extents[k].vunit <
				     sp->extents[k - 1].vunit))
					abort();
		}
		for (j = 0; j < p->n_records; j++) {
			const struct sspaces_record *r = &p->records[j];

			if (r->first_slot < SS_STORE_SLOTS)
				abort();
			if (ss_rec_known(r->type, r->version))
				(void)ss_rec_decode(r, &f, &e);
		}
	}
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	const uint8_t *bufs[2];
	struct sspaces_set *s;
	struct sspaces_err err;
	size_t lens[2];
	unsigned int n = 1;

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
	if (s) {
		check(s);
		sspaces_free(s);
	}
	return 0;
}
