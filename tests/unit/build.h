/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * build.h - write synthetic member images (invented values only): a GPT
 * with the Storage Spaces partition, the drive header (F-DISK-002), the
 * store header (F-DB-001) and records in slots (F-DB-002, F-DB-003).
 */
#ifndef SSPACES_TEST_BUILD_H
#define SSPACES_TEST_BUILD_H

#include <stddef.h>
#include <stdint.h>

/**
 * struct img - an image in memory
 * @buf: the bytes (zeroed when made)
 * @size: its size
 * @part: byte offset of the Storage Spaces partition (0: the image is
 *	the partition)
 * @next_slot: the next free slot for bi_record()
 */
struct img {
	uint8_t *buf;
	size_t size;
	uint64_t part;
	uint32_t next_slot;
};

/**
 * struct body - a record body being written
 * @b: the bytes
 * @n: their number
 */
struct body {
	uint8_t b[8192];
	uint16_t n;
};

void bi_init(struct img *im, size_t size, uint64_t part);
void bi_free(struct img *im);
void bi_gpt(struct img *im, uint64_t first_lba, uint64_t last_lba);
void bi_drive_hdr(struct img *im, uint16_t version, const uint8_t *pool,
		  const uint8_t *drive, uint16_t flags);
void bi_store_hdr(struct img *im, const uint8_t *pool, uint64_t seq);
void bi_store_state(struct img *im, uint16_t state, uint64_t seq,
		    uint64_t seq_next);
uint32_t bi_record(struct img *im, uint8_t type, uint8_t version,
		   const struct body *b);
void bi_count(struct img *im, uint32_t count);
void bi_slot(struct img *im, uint32_t slot, uint32_t num, uint32_t first,
	     uint16_t index, uint16_t count);

void bb_varint(struct body *b, uint64_t v);
void bb_u8(struct body *b, uint8_t v);
void bb_u16(struct body *b, uint16_t v);
void bb_u64(struct body *b, uint64_t v);
void bb_guid(struct body *b, const uint8_t *g);
void bb_str(struct body *b, const char *ascii);
void bb_log2(struct body *b, uint8_t e);

/**
 * struct sp17 - the values of a space record version 17 (invented)
 * @id: record ID
 * @guid: GUID
 * @name: name
 * @kind: kind (2 user, 1/3/6/10/11 internal)
 * @size: size in bytes
 * @thin: thin provisioned
 * @col_extent: column extent size in bytes
 * @resiliency: 1 simple, 2 mirror, 3 parity
 * @redundancy: redundancy
 * @copies: copies
 * @groups: parity groups (0 means 1)
 * @columns: columns
 * @il_log2: interleave as a power of two
 * @parent: parent space record ID, or 0
 * @store: its metadata store's index in the kind 1 space (F-DB-012)
 */
struct sp17 {
	uint64_t id;
	const uint8_t *guid;
	const char *name;
	uint8_t kind;
	uint64_t size;
	int thin;
	uint64_t col_extent;
	uint8_t resiliency;
	uint64_t redundancy;
	uint64_t copies;
	uint64_t groups;
	uint64_t columns;
	uint8_t il_log2;
	uint64_t parent;
	uint64_t store;
};

void bb_space17(struct body *b, const struct sp17 *s);
void bb_extent6(struct body *b, uint64_t owner, uint64_t vunit,
		uint64_t column, uint64_t copy, uint64_t drive,
		uint64_t dunit);
void bb_extent6u(struct body *b, uint64_t owner, uint64_t vunit,
		 uint64_t column, uint64_t copy, uint64_t drive,
		 uint64_t dunit, uint64_t units);
void bi_drt_slot(struct img *im, uint64_t off, const uint64_t *e, uint32_t n,
		 uint64_t seq, const char *sig);
void bb_tier5(struct body *b, uint64_t id, uint64_t parent);
void bb_tier(struct body *b, int version, uint64_t id, uint64_t parent,
	     const uint64_t *pairs, unsigned int n);
void bi_space_store(uint8_t *buf, const uint8_t *space_guid, uint64_t seq,
		    const uint8_t *members, int n, const int *cols,
		    int ncol);
void bb_pool16(struct body *b, const uint8_t *pool, const char *name);
void bb_pool16v(struct body *b, const uint8_t *pool, const char *name,
		uint8_t version);
void bb_drive8(struct body *b, uint64_t id, const uint8_t *drive,
	       const char *name);

void bj_entry(uint8_t *buf, uint64_t sector, uint32_t nsect, uint32_t type,
	      uint64_t lsn, const uint8_t *guid, uint8_t *ent);
void bj_control(uint8_t *buf, uint64_t sector, const uint8_t *guid,
		uint64_t seq, uint64_t second, uint64_t first_live,
		uint64_t next);
uint32_t bj_write(uint8_t *buf, uint64_t sector, const uint8_t *guid,
		  uint32_t kind, const uint8_t *data, uint32_t len,
		  uint32_t column, uint64_t eoff, uint64_t gstart);

size_t bi_cache(uint8_t *buf, const uint8_t *guid, uint32_t line,
		uint16_t enc, uint8_t fill);

void guid_fill(uint8_t g[16], uint8_t seed);

#endif /* SSPACES_TEST_BUILD_H */
