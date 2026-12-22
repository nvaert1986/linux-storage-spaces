// SPDX-License-Identifier: GPL-2.0-only
/*
 * build.c - synthetic member images for the unit tests (invented values).
 */
#include <stdlib.h>
#include <string.h>
#include "build.h"
#include "sspaces.h"

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = v >> 8;
	p[1] = v & 0xFF;
}

static void put_be32(uint8_t *p, uint32_t v)
{
	put_be16(p, v >> 16);
	put_be16(p + 2, v & 0xFFFF);
}

static void put_be64(uint8_t *p, uint64_t v)
{
	put_be32(p, v >> 32);
	put_be32(p + 4, v & 0xFFFFFFFF);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = v & 0xFF;
	p[1] = (v >> 8) & 0xFF;
	p[2] = (v >> 16) & 0xFF;
	p[3] = v >> 24;
}

static void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, v & 0xFFFFFFFF);
	put_le32(p + 4, v >> 32);
}

void bi_init(struct img *im, size_t size, uint64_t part)
{
	im->buf = calloc(1, size);
	im->size = size;
	im->part = part;
	im->next_slot = 8;
}

void bi_free(struct img *im)
{
	free(im->buf);
	im->buf = NULL;
}

/* a primary GPT (512-byte sectors) with one Storage Spaces partition */
void bi_gpt(struct img *im, uint64_t first_lba, uint64_t last_lba)
{
	static const uint8_t type[16] = {
		0x8F, 0xAF, 0x5C, 0xE7, 0x80, 0xF6, 0xEE, 0x4C,
		0xAF, 0xA3, 0xB0, 0x01, 0xE5, 0x6E, 0xFC, 0x2D,
	};
	uint8_t *h = im->buf + 512, *e = im->buf + 1024;

	memcpy(h, "EFI PART", 8);
	put_le32(h + 0x08, 0x00010000);
	put_le32(h + 0x0C, 92);
	put_le64(h + 0x18, 1);
	put_le64(h + 0x48, 2);
	put_le32(h + 0x50, 128);
	put_le32(h + 0x54, 128);
	memcpy(e, type, 16);
	e[16] = 0x42;
	put_le64(e + 0x20, first_lba);
	put_le64(e + 0x28, last_lba);
	put_le32(h + 0x58, sspaces_crc32(0, e, 128 * 128));
	put_le32(h + 0x10, sspaces_crc32(0, h, 92));
}

void bi_drive_hdr(struct img *im, uint16_t version, const uint8_t *pool,
		  const uint8_t *drive, uint16_t flags)
{
	uint8_t *h = im->buf + im->part;

	memset(h, 0, 512);
	memcpy(h, "SPACEDB ", 8);
	put_be16(h + 0x08, version);
	put_be16(h + 0x0A, 0x200);
	put_be64(h + 0x10, 1);
	memcpy(h + 0x20, pool, 16);
	memcpy(h + 0x30, drive, 16);
	put_be16(h + 0x40, flags);
	put_be32(h + 0x0C, sspaces_crc32(0, h, 512));
}

void bi_store_hdr(struct img *im, const uint8_t *pool, uint64_t seq)
{
	uint8_t *h = im->buf + im->part + 0x1000;

	memset(h, 0, 512);
	memcpy(h, "SDBC    ", 8);
	put_be16(h + 0x08, 1);
	put_be16(h + 0x0A, 0x200);
	memcpy(h + 0x10, pool, 16);
	put_be32(h + 0x20, 8388480);
	put_be32(h + 0x24, 64);
	put_be32(h + 0x28, 8);
	put_be16(h + 0x30, 1);
	put_be64(h + 0x38, seq);
	put_be64(h + 0x40, seq);
	put_be64(h + 0x48, 0x01DB000000000000ULL + seq);
	put_be32(h + 0x0C, sspaces_crc32(0, h, 512));
}

/*
 * set the store header's state (+0x30) and its two sequences (+0x38,
 * +0x40, F-DB-001, F-DB-009), and recompute the CRC
 */
void bi_store_state(struct img *im, uint16_t state, uint64_t seq,
		    uint64_t seq_next)
{
	uint8_t *h = im->buf + im->part + 0x1000;

	put_be16(h + 0x30, state);
	put_be64(h + 0x38, seq);
	put_be64(h + 0x40, seq_next);
	put_be32(h + 0x0C, 0);
	put_be32(h + 0x0C, sspaces_crc32(0, h, 512));
}

/*
 * set the store header's slot count to @count, format every slot below it
 * that is still zero as a free slot, and recompute the CRC (F-DB-002)
 */
void bi_count(struct img *im, uint32_t count)
{
	uint8_t *h = im->buf + im->part + 0x1000;
	uint32_t i;

	for (i = 8; i < count; i++) {
		uint8_t *sl = h + 64ULL * i;

		if (im->part + 0x1000 + 64ULL * (i + 1) > im->size)
			break;	/* a count past the image, for a test */
		if (!memcmp(sl, "SDBB", 4))
			continue;
		memset(sl, 0, 64);
		memcpy(sl, "SDBB", 4);
		put_be32(sl + 4, i);
	}
	put_be32(h + 0x28, count);
	memset(h + 0x0C, 0, 4);
	put_be32(h + 0x0C, sspaces_crc32(0, h, 512));
}

/* write one slot header (the data is left as it is) */
void bi_slot(struct img *im, uint32_t slot, uint32_t num, uint32_t first,
	     uint16_t index, uint16_t count)
{
	uint8_t *s = im->buf + im->part + 0x1000 + 64ULL * slot;

	memcpy(s, "SDBB", 4);
	put_be32(s + 4, num);
	put_be32(s + 8, first);
	put_be16(s + 12, index);
	put_be16(s + 14, count);
}

/* write a record into consecutive free slots; return its first slot */
uint32_t bi_record(struct img *im, uint8_t type, uint8_t version,
		   const struct body *b)
{
	uint8_t rec[8 + sizeof(b->b)] = { 0 };
	uint32_t total = 8 + b->n, count = (total + 47) / 48, i;
	uint32_t first = im->next_slot;

	rec[0] = type;
	rec[1] = version;
	put_be16(rec + 6, b->n);
	memcpy(rec + 8, b->b, b->n);
	for (i = 0; i < count; i++) {
		uint32_t slot = first + i;

		bi_slot(im, slot, slot, first, i, count);
		memcpy(im->buf + im->part + 0x1000 + 64ULL * slot + 16,
		       rec + 48 * i, 48);
	}
	im->next_slot = first + count;
	bi_count(im, im->next_slot);
	return first;
}

void bb_varint(struct body *b, uint64_t v)
{
	uint8_t n = 0, i;
	uint64_t t = v;

	while (t) {
		n++;
		t >>= 8;
	}
	b->b[b->n++] = n;
	for (i = n; i > 0; i--)
		b->b[b->n++] = (v >> (8 * (i - 1))) & 0xFF;
}

void bb_u8(struct body *b, uint8_t v)
{
	b->b[b->n++] = v;
}

void bb_u16(struct body *b, uint16_t v)
{
	put_be16(b->b + b->n, v);
	b->n += 2;
}

void bb_u64(struct body *b, uint64_t v)
{
	put_be64(b->b + b->n, v);
	b->n += 8;
}

void bb_guid(struct body *b, const uint8_t *g)
{
	memcpy(b->b + b->n, g, 16);
	b->n += 16;
}

/* a string with its terminating zero unit counted (F-DB-003) */
void bb_str(struct body *b, const char *ascii)
{
	uint16_t n = (uint16_t)strlen(ascii) + 1, i;

	bb_u16(b, n);
	for (i = 0; i < n; i++)
		bb_u16(b, (uint8_t)ascii[i]);
}

void bb_log2(struct body *b, uint8_t e)
{
	b->b[b->n++] = e;
}

void guid_fill(uint8_t g[16], uint8_t seed)
{
	int i;

	for (i = 0; i < 16; i++)
		g[i] = (uint8_t)(seed * 17 + i * 3 + 1);
}

/* a full pool record version 16 (F-DB-004, F-DB-011) with its tail */
void bb_pool16v(struct body *b, const uint8_t *pool, const char *name,
		uint8_t version)
{
	int i;

	b->n = 0;
	bb_varint(b, 1);		/* record ID */
	bb_varint(b, 1);
	bb_guid(b, pool);
	bb_str(b, name);
	bb_str(b, "");
	bb_u16(b, 0);
	bb_u8(b, version);		/* pool version */
	bb_log2(b, 9);
	bb_log2(b, 12);
	bb_u8(b, 70);
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_u64(b, 256ULL << 20);	/* unit size */
	bb_u8(b, 0);
	bb_varint(b, 0);
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_varint(b, 0);
	bb_varint(b, 0);
	bb_varint(b, 0);
	bb_u16(b, 0);			/* bytes, empty */
	for (i = 1; i <= 3; i++) {	/* default blocks */
		bb_u8(b, (uint8_t)i);
		bb_varint(b, 1);
		bb_varint(b, 1);
		bb_varint(b, 0);
		bb_varint(b, 0);
		bb_log2(b, 18);
	}
}

/* a pool record version 16 of pool version 29 (Server 2025) */
void bb_pool16(struct body *b, const uint8_t *pool, const char *name)
{
	bb_pool16v(b, pool, name, 29);
}

/* a full drive record version 8 (F-DB-005, F-DB-011) */
void bb_drive8(struct body *b, uint64_t id, const uint8_t *drive,
	       const char *name)
{
	static const uint8_t zero[16];

	b->n = 0;
	bb_varint(b, id);
	bb_varint(b, 1);
	bb_guid(b, drive);
	bb_str(b, name);
	bb_str(b, "");
	bb_u16(b, 2);
	bb_u8(b, 1);
	bb_str(b, "");
	bb_str(b, "EXAMPLE DISK");
	bb_str(b, "SN-0001");
	bb_str(b, "");
	bb_u8(b, 11);
	bb_u8(b, 0);
	bb_guid(b, zero);
	bb_guid(b, zero);
	bb_varint(b, 8ULL << 30);
	bb_varint(b, (8ULL << 30) - (530ULL << 20));
	bb_varint(b, ~0ULL);
}

/* a full space record version 17 (F-DB-006, F-DB-011), no GUID list */
void bb_space17(struct body *b, const struct sp17 *s)
{
	b->n = 0;
	bb_varint(b, s->id);
	bb_varint(b, 0);		/* 0 */
	bb_guid(b, s->guid);		/* 1 */
	bb_str(b, s->name);		/* 2 */
	bb_str(b, "");			/* 3 */
	bb_u16(b, s->kind == 2 ? 0 : 1);	/* 4 */
	bb_u8(b, s->kind);		/* 5 */
	bb_varint(b, s->size);		/* 6 */
	bb_varint(b, s->store);		/* 7 store index (F-DB-012) */
	bb_u8(b, s->thin ? 1 : 2);	/* 8 provisioning */
	bb_varint(b, s->col_extent);	/* 9 */
	bb_u8(b, 0);			/* 10 to 14 */
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_u8(b, 0);
	bb_varint(b, 0);		/* 15 GUID count */
	bb_u8(b, s->resiliency);	/* 16 */
	bb_varint(b, s->redundancy);	/* 17 */
	bb_varint(b, s->copies);	/* 18 */
	bb_varint(b, s->groups ? s->groups : 1);	/* 19 parity groups */
	bb_varint(b, s->columns);	/* 20 */
	bb_log2(b, s->il_log2);		/* 21 interleave */
	bb_varint(b, 0);		/* 22 */
	bb_varint(b, 0);		/* 23 */
	bb_varint(b, 0);		/* 24 */
	bb_u16(b, 0);			/* 25 bytes */
	bb_varint(b, 0);		/* 26 */
	bb_varint(b, s->parent);	/* 27 */
	bb_varint(b, 0);		/* 28 to 31 */
	bb_varint(b, 0);
	bb_varint(b, 0);
	bb_varint(b, 0);
}

/* a full extent record version 6 (F-DB-007, F-DB-011) */
void bb_extent6(struct body *b, uint64_t owner, uint64_t vunit,
		uint64_t column, uint64_t copy, uint64_t drive, uint64_t dunit)
{
	bb_extent6u(b, owner, vunit, column, copy, drive, dunit, 0);
}

/* the same with field 2, the extent's length in 256 MiB units (F-DB-007) */
void bb_extent6u(struct body *b, uint64_t owner, uint64_t vunit,
		 uint64_t column, uint64_t copy, uint64_t drive,
		 uint64_t dunit, uint64_t units)
{
	b->n = 0;
	bb_varint(b, 0);		/* an extent's record ID is 0 */
	bb_varint(b, 1);
	bb_u16(b, 0);
	bb_varint(b, units);
	bb_varint(b, owner);
	bb_varint(b, vunit);
	bb_varint(b, column);
	bb_varint(b, copy);
	bb_varint(b, ~0ULL);
	bb_varint(b, drive);
	bb_varint(b, dunit);
}

/* a full tier record version 5 (F-DB-008, F-DB-011) with one pair */
void bb_tier5(struct body *b, uint64_t id, uint64_t parent)
{
	uint8_t g[16];
	int i;

	guid_fill(g, 99);
	b->n = 0;
	bb_varint(b, id);
	bb_varint(b, 0);		/* 0 */
	bb_guid(b, g);			/* 1 */
	bb_str(b, "");			/* 2 */
	bb_str(b, "");			/* 3 */
	bb_u16(b, 0);			/* 4 */
	for (i = 5; i <= 12; i++)	/* 5 to 12: 1 1 V 1 1 1 1 1 */
		if (i == 7)
			bb_varint(b, 0);
		else
			bb_u8(b, 0);
	bb_varint(b, 0);		/* 13 GUID count */
	bb_u8(b, 0);			/* 14 */
	bb_varint(b, 0);		/* 15 to 18 */
	bb_varint(b, 0);
	bb_varint(b, 0);
	bb_varint(b, 0);
	bb_log2(b, 18);			/* 19 */
	bb_varint(b, 0);		/* 20 */
	bb_varint(b, parent);		/* 21 */
	bb_u16(b, 0);			/* 22 pair count (u32) */
	bb_u16(b, 1);
	bb_u64(b, 0);			/* the pair */
	bb_u64(b, 1ULL << 30);
}

/*
 * a tier record of version 4 or 5 (F-DB-008, F-DB-011) with @n pairs
 * (start, length) from @pairs; every other field zero
 */
void bb_tier(struct body *b, int version, uint64_t id, uint64_t parent,
	     const uint64_t *pairs, unsigned int n)
{
	/* the positions after the record ID, as F-DB-011's tables */
	const char *enc = version == 4 ? "VGSS211V1111V1VVVVLVV4" :
					 "VGSS211V11111V1VVVVLVV4";
	unsigned int ppos = version == 4 ? 20 : 21, i;
	uint8_t g[16];

	guid_fill(g, 98);
	b->n = 0;
	bb_varint(b, id);
	for (i = 0; enc[i]; i++) {
		switch (enc[i]) {
		case 'V':
			bb_varint(b, i == ppos ? parent : 0);
			break;
		case 'G':
			bb_guid(b, g);
			break;
		case 'S':
			bb_str(b, "");
			break;
		case 'L':
			bb_log2(b, 18);
			break;
		case '1':
			bb_u8(b, 0);
			break;
		case '2':
			bb_u16(b, 0);
			break;
		case '4':
			bb_u16(b, 0);
			bb_u16(b, (uint16_t)n);
			break;
		}
	}
	/* GUID count 0: no GUIDs in the tail, then the pairs */
	for (i = 0; i < 2 * n; i++)
		bb_u64(b, pairs[i]);
}

/*
 * a space metadata store (F-DB-012) at @at of @buf: store header with the
 * space's GUID, a type 7 list of the @n member GUIDs in @members (16
 * bytes each), and @ncol column records
 * (group 0, column cols[i], copy 0)
 */
void bi_space_store(uint8_t *buf, const uint8_t *space_guid, uint64_t seq,
		    const uint8_t *members, int n, const int *cols,
		    int ncol)
{
	struct img st;
	struct body b = { .n = 0 };
	int i;

	bi_init(&st, 0x1000 + (4U << 20), 0);
	bi_store_hdr(&st, space_guid, seq);
	bb_varint(&b, 1);		/* record ID */
	bb_varint(&b, 3);		/* update counter */
	bb_varint(&b, (uint64_t)n);
	for (i = 0; i < n; i++)
		bb_guid(&b, members + 16 * i);
	bi_record(&st, 7, 1, &b);
	for (i = 0; i < ncol; i++) {
		b.n = 0;
		bb_varint(&b, (uint64_t)(2 + i));
		bb_varint(&b, 4);	/* update counter */
		bb_varint(&b, 0);	/* group */
		bb_varint(&b, (uint64_t)cols[i]);
		bb_varint(&b, 0);	/* copy */
		bb_varint(&b, 2);
		bb_u8(&b, 3);
		bb_u8(&b, 1);		/* state */
		bi_record(&st, 5, 5, &b);
	}
	memcpy(buf, st.buf + 0x1000, 4U << 20);
	bi_free(&st);
}

static void put_le32b(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static void put_le64b(uint8_t *p, uint64_t v)
{
	put_le32b(p, (uint32_t)v);
	put_le32b(p + 4, (uint32_t)(v >> 32));
}

/*
 * a journal entry (F-MAP-010) at @sector of @buf: @ent holds the entry as
 * a reader sees it after restoring the sector tails (its first 0x60
 * bytes and the tail array are filled in here); on disk the last two
 * bytes of every sector become a stamp and their real value goes into
 * the tail array (which must stay inside sector 0 here)
 */
void bj_entry(uint8_t *buf, uint64_t sector, uint32_t nsect, uint32_t type,
	      uint64_t lsn, const uint8_t *guid, uint8_t *ent)
{
	uint32_t i, hdr = (0x60 + 2 * nsect + 7) & ~7U;
	uint8_t *d = buf + sector * 512;

	memcpy(ent, "SPACELOG", 8);
	put_le32b(ent + 0x08, 1);
	put_le32b(ent + 0x0C, 512);
	memcpy(ent + 0x10, guid, 16);
	put_le64b(ent + 0x28, lsn);
	put_le32b(ent + 0x30, nsect);
	put_le32b(ent + 0x38, type);
	put_le32b(ent + 0x3C, 0x60);
	put_le32b(ent + 0x40, hdr);
	for (i = 0; i < nsect; i++) {
		ent[0x60 + 2 * i] = ent[(i + 1) * 512 - 2];
		ent[0x60 + 2 * i + 1] = ent[(i + 1) * 512 - 1];
	}
	memcpy(d, ent, (size_t)nsect * 512);
	for (i = 0; i < nsect; i++) {
		d[(i + 1) * 512 - 2] = 0xAB;	/* the stamp */
		d[(i + 1) * 512 - 1] = 0xCD;
	}
}

/* a control entry (type 2, 8 sectors) of log 1 at @sector */
void bj_control(uint8_t *buf, uint64_t sector, const uint8_t *guid,
		uint64_t seq, uint64_t second, uint64_t first_live,
		uint64_t next)
{
	uint8_t ent[4096] = { 0 };

	put_le64b(ent + 0xA0, seq);
	put_le64b(ent + 0xB0, second);
	put_le64b(ent + 0xB8, first_live);
	put_le64b(ent + 0xC0, next);
	bj_entry(buf, sector, 8, 2, sector, guid, ent);
}

/*
 * a record entry (type 3) at @sector: kind @kind, @len bytes of @data
 * for @column at @eoff in its extent, group starting at @gstart; returns
 * its sector count
 */
uint32_t bj_write(uint8_t *buf, uint64_t sector, const uint8_t *guid,
		  uint32_t kind, const uint8_t *data, uint32_t len,
		  uint32_t column, uint64_t eoff, uint64_t gstart)
{
	uint32_t nsect = 1 + (len + 511) / 512;
	uint32_t hdr = (0x60 + 2 * nsect + 7) & ~7U;
	uint8_t *ent = calloc(nsect, 512);

	put_le64b(ent + hdr, sector);		/* LSN (no wrap) */
	put_le32b(ent + hdr + 0x30, kind);
	put_le32b(ent + hdr + 0x34, 512);	/* the data: sector 1 on */
	put_le32b(ent + hdr + 0x38, len);
	put_le32b(ent + hdr + 0x3C, column);
	put_le64b(ent + hdr + 0x40, eoff);
	put_le64b(ent + hdr + 0x48, gstart);
	memcpy(ent + 512, data, len);
	bj_entry(buf, sector, nsect, 3, sector, guid, ent);
	free(ent);
	return nsect;
}

/*
 * a write-back cache (F-MAP-008) for the parity space @guid (RFC order;
 * written little-endian) with lines of @line bytes: a checkpoint without
 * entries and one type 0 log page caching line 0 at virtual offset 0 in
 * full with bitmap encoding @enc; the line holds @fill; @buf must have
 * 0x20000 + @line bytes; returns that size
 */
size_t bi_cache(uint8_t *buf, const uint8_t *guid, uint32_t line,
		uint16_t enc, uint8_t fill)
{
	static const int o[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12,
				   13, 14, 15 };
	uint8_t le[16];
	int i;

	for (i = 0; i < 16; i++)
		le[i] = guid[o[i]];
	memset(buf, 0, 0x20000 + line);
	memcpy(buf, "SPCACHE", 8);
	memcpy(buf + 8, le, 16);
	put_le32b(buf + 0x18, 1);
	put_le32b(buf + 0x1C, 0x60);
	put_le64b(buf + 0x28, 1);
	put_le64b(buf + 0x30, 0x2000);
	put_le32b(buf + 0x38, 0x1000);
	put_le32b(buf + 0x3C, 4);
	put_le64b(buf + 0x40, 0x10000);
	put_le32b(buf + 0x48, 0x1000);
	put_le32b(buf + 0x4C, 2);
	put_le64b(buf + 0x50, 0x20000);
	put_le32b(buf + 0x58, line);
	put_le32b(buf + 0x5C, 1);		/* one line: the buffer holds one */
	memcpy(buf + 0x10000, "SPCHECK", 8);
	memcpy(buf + 0x10008, le, 16);
	put_le32b(buf + 0x10018, 1);
	put_le32b(buf + 0x1001C, 0x50);
	put_le64b(buf + 0x10028, 3);
	put_le64b(buf + 0x10038, 7);
	put_le64b(buf + 0x10040, 0x50);
	memcpy(buf + 0x3000, "SPSLOT", 6);
	memcpy(buf + 0x3008, le, 16);
	put_le32b(buf + 0x3018, 1);
	put_le32b(buf + 0x301C, 0x1000);
	put_le64b(buf + 0x3028, 8);
	put_le64b(buf + 0x3030, 1);
	put_le32b(buf + 0x3040, 0);
	buf[0x3044] = (uint8_t)enc;
	if (enc == 2) {
		buf[0x3046] = 2;
		buf[0x3048] = (uint8_t)(line / 512);
		buf[0x3049] = (uint8_t)(0x80 | (line / 512) >> 8);
	} else if (enc == 1) {
		buf[0x3046] = (uint8_t)(line / 512 / 8);
		memset(buf + 0x3048, 0xFF, line / 512 / 8);
	}
	memset(buf + 0x20000, fill, line);
	return 0x20000 + line;
}

/*
 * a dirty region table slot (FR-016, F-MAP-004) at byte @off of the image:
 * @n entries from @e, sequence @seq, the CRC-32 over the first 0x18 + 8 x
 * @n bytes; then @sig, when not NULL, over the signature (a torn slot,
 * "SPACELOG")
 */
void bi_drt_slot(struct img *im, uint64_t off, const uint64_t *e, uint32_t n,
		 uint64_t seq, const char *sig)
{
	uint8_t *s = im->buf + im->part + off;
	uint32_t i;

	memset(s, 0, 8192);
	memcpy(s, "SPACEDRT", 8);
	put_le64b(s + 0x08, seq);
	put_le32b(s + 0x10, n);
	for (i = 0; i < n; i++)
		put_le64b(s + 0x18 + 8 * i, e[i]);
	put_le32b(s + 0x14, sspaces_crc32(0, s, 0x18 + 8 * (size_t)n));
	if (sig)
		memcpy(s, sig, 8);
}
