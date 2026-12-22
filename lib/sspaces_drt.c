// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_drt.c - the dirty region table of a mirror read slot by slot
 * (spec 005, FR-016, FR-040, FR-042): every slot of every copy of the
 * table space read on its own from its member, not through the compared
 * reader, checked (signature, count, CRC), its entries checked against
 * the mirror's existing groups; the union of the entries of the valid
 * slots, and per copy the slot Windows would take by the higher sequence.
 */
#include <stdlib.h>
#include "sspaces_int.h"
#include "sspaces_core.h"

/**
 * ss_drt_parse() - check one slot (FR-016, F-MAP-004, F-MAP-015)
 * @buf: the SSC_DRT_SLOT bytes of the slot
 * @s: its sequence, count and entries (allocated; when valid) and @why
 *
 * Return: 0, or -ENOMEM; an invalid slot is no error (@s->why).
 */
int ss_drt_parse(const u8 *buf, struct sspaces_drt_slot *s)
{
	u8 hdr[SSC_DRT_HDR];
	u32 crc, i;

	s->entries = NULL;
	s->count = 0;
	s->seq = 0;
	if (memcmp(buf, "SPACEDRT", 8)) {
		s->why = SSPACES_DRT_NO_SIG;
		return 0;
	}
	s->count = get_le32(buf + 0x10);
	if (s->count > SSC_DRT_MAX) {
		s->why = SSPACES_DRT_COUNT;
		return 0;
	}
	/* the CRC of the header with its CRC field zero and the entries */
	memcpy(hdr, buf, sizeof(hdr));
	memset(hdr + 0x14, 0, 4);
	crc = sspaces_crc32(0, hdr, sizeof(hdr));
	crc = sspaces_crc32(crc, buf + SSC_DRT_HDR, 8 * (size_t)s->count);
	if (crc != get_le32(buf + 0x14)) {
		s->why = SSPACES_DRT_CRC;
		return 0;
	}
	s->seq = get_le64(buf + 0x08);
	s->entries = calloc(s->count + 1, sizeof(*s->entries));
	if (!s->entries)
		return -ENOMEM;
	for (i = 0; i < s->count; i++)
		s->entries[i] = get_le64(buf + SSC_DRT_HDR + 8 * i);
	s->why = SSPACES_DRT_VALID;
	return 0;
}

static bool has_group(const struct sspaces_space *s, u64 vunit)
{
	unsigned int lo = 0, hi = s->n_extents;

	/* the extents are sorted by group */
	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;

		if (s->extents[mid].vunit < vunit)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < s->n_extents && s->extents[lo].vunit == vunit;
}

static int u64_cmp(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;

	return x < y ? -1 : x > y;
}

/* read and check one slot of one copy */
static int read_slot(const struct sspaces_set *set,
		     const struct sspaces_pool *p,
		     const struct sspaces_space *t,
		     const struct sspaces_extent *e, unsigned int slot,
		     struct sspaces_drt_slot *s, u8 *buf)
{
	const struct sspaces_member *m;
	struct sspaces_err e2;
	int mi = p->drives[e->drive].member;
	int ret;

	s->copy = e->copy;
	s->slot = slot;
	s->member = mi;
	s->why = SSPACES_DRT_UNREAD;
	if (mi < 0)
		return 0;
	m = &p->members[mi];
	s->off = m->part_start + SS_DATA_AREA + e->dunit * SSPACES_UNIT +
		 (slot ? t->size - SSC_DRT_SLOT : 0);
	/* the slot inside the extent and inside the partition */
	if (t->size < 2 * SSC_DRT_SLOT || t->size > t->col_extent ||
	    m->part_size < SS_DATA_AREA ||
	    e->dunit > (m->part_size - SS_DATA_AREA) / SSPACES_UNIT ||
	    m->part_size - SS_DATA_AREA - e->dunit * SSPACES_UNIT < t->size)
		return 0;
	/* past the page cache: a slot a dm target wrote (review m5) */
	ret = ss_dev_read_direct(&((const struct ss_dev *)set->devs)[m->dev],
				 s->off, buf, SSC_DRT_SLOT, &e2);
	if (ret)
		return 0;
	memcpy(s->sig, buf, sizeof(s->sig));
	s->kept = malloc(SSC_DRT_KEPT);
	if (!s->kept)
		return -ENOMEM;
	memcpy(s->kept, buf + SSC_DRT_HDR, SSC_DRT_KEPT);
	return ss_drt_parse(buf, s);
}

/**
 * sspaces_drt_read() - read every slot of every copy of a mirror's table
 * @set: the scan result
 * @pool: index of the pool in @set
 * @mirror: index of the mirror space in the pool's @spaces
 * @table: index of its table space (one column, one group, a copy per
 *	copy of the mirror, FR-016)
 * @out: the slots, the union and the picks; free with sspaces_drt_free()
 * @err: error
 *
 * A slot that cannot be read (missing member, outside the member) is
 * SSPACES_DRT_UNREAD; torn or invalid slots are reported, not refused
 * (FR-016: they lead to the full resync of FR-040a). An entry that names
 * no group of @mirror counts in @n_unknown and is left out of the union.
 *
 * Return: 0; -EINVAL for indices that do not name a mirror and a child
 * space of it with one column and one group; -ENOMEM.
 */
int sspaces_drt_read(const struct sspaces_set *set, unsigned int pool,
		     unsigned int mirror, unsigned int table,
		     struct sspaces_drt *out, struct sspaces_err *err)
{
	const struct sspaces_pool *p;
	const struct sspaces_space *s, *t;
	unsigned int i, j, n = 0, k;
	u8 *buf = NULL;
	int ret = 0;

	memset(out, 0, sizeof(*out));
	if (pool >= set->n_pools)
		return ss_fail(err, -EINVAL, "no pool %u", pool);
	p = &set->pools[pool];
	if (mirror >= p->n_spaces || table >= p->n_spaces)
		return ss_fail(err, -EINVAL, "no such space");
	s = &p->spaces[mirror];
	t = &p->spaces[table];
	if (s->resiliency != SSPACES_MIRROR || t->parent < 0 ||
	    (unsigned int)t->parent != mirror || t->columns != 1 ||
	    !t->n_extents || t->n_extents > SSC_MAX_COPIES ||
	    t->extents[t->n_extents - 1].vunit != t->extents[0].vunit)
		return ss_fail(err, -EINVAL,
			       "space %s: not a table space of mirror %s",
			       t->name, s->name);
	out->slots = calloc(2 * t->n_extents, sizeof(*out->slots));
	buf = malloc(SSC_DRT_SLOT);
	if (!out->slots || !buf)
		goto nomem;
	for (i = 0; i < t->n_extents; i++)
		for (j = 0; j < 2; j++) {
			struct sspaces_drt_slot *d = &out->slots[out->n_slots++];

			ret = read_slot(set, p, t, &t->extents[i], j, d, buf);
			if (ret)
				goto nomem;
			if (d->why != SSPACES_DRT_VALID) {
				out->n_invalid++;
				continue;
			}
			for (k = 0; k < d->count; k++)
				if (!has_group(s, d->entries[k]))
					d->n_unknown++;
			out->n_unknown += d->n_unknown;
			n += d->count - d->n_unknown;
		}
	/* Windows' pick per copy: the valid slot with the higher sequence */
	for (i = 0; i < out->n_slots; i += 2) {
		struct sspaces_drt_slot *a = &out->slots[i], *b = a + 1;
		bool va = a->why == SSPACES_DRT_VALID;
		bool vb = b->why == SSPACES_DRT_VALID;

		a->picked = va && (!vb || a->seq > b->seq);
		b->picked = vb && (!va || b->seq > a->seq);
		if (va && vb && a->seq == b->seq) {
			a->picked = -1;		/* H: either */
			b->picked = -1;
		}
	}
	/* the union of the valid slots' entries that name a group (FR-040) */
	out->uni = calloc(n + 1, sizeof(*out->uni));
	if (!out->uni)
		goto nomem;
	for (i = 0; i < out->n_slots; i++) {
		const struct sspaces_drt_slot *d = &out->slots[i];

		for (k = 0; d->why == SSPACES_DRT_VALID && k < d->count; k++)
			if (has_group(s, d->entries[k]))
				out->uni[out->n_union++] = d->entries[k];
	}
	qsort(out->uni, out->n_union, sizeof(*out->uni), u64_cmp);
	for (i = 0, j = 0; i < out->n_union; i++)
		if (!j || out->uni[j - 1] != out->uni[i])
			out->uni[j++] = out->uni[i];
	out->n_union = j;
	free(buf);
	return 0;
nomem:
	free(buf);
	sspaces_drt_free(out);
	return ss_fail(err, -ENOMEM, "out of memory");
}

/**
 * sspaces_drt_free() - free what sspaces_drt_read() filled in
 * @d: the table
 */
void sspaces_drt_free(struct sspaces_drt *d)
{
	unsigned int i;

	for (i = 0; d->slots && i < d->n_slots; i++) {
		free(d->slots[i].entries);
		free(d->slots[i].kept);
	}
	free(d->slots);
	free(d->uni);
	memset(d, 0, sizeof(*d));
}
