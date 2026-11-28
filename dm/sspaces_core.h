/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * sspaces_core.h - the read engine shared by the kernel target dm-sspaces
 * and the userspace library (spec 003): a space's layout as a validated
 * table, and reads of it with every check of spec 002 (mirror copies
 * compared, parity rows checked against P and Q, missing pieces rebuilt,
 * the overlay of newer writes laid over the result).
 *
 * The engine never parses pool metadata: userspace (sspaces-setup, the
 * library) builds the table from the facts, and the engine checks every
 * value of the table it is given (Principle III).
 */
#ifndef SSPACES_CORE_H
#define SSPACES_CORE_H

#include "sspaces_env.h"

#define SSC_TABLE_VERSION	1
#define SSC_MAX_MEMBERS		64
#define SSC_MAX_COLUMNS		64
#define SSC_MAX_COPIES		3
#define SSC_MAX_EXTENTS		BIT(22)
/* arguments of one table line the kernel can split (review S11) */
#define SSC_TABLE_MAX_ARGS	524280U
#define SSC_MAX_OVERLAY		BIT(22)
#define SSC_MIN_INTERLEAVE	512
#define SSC_MAX_INTERLEAVE	(16U << 20)
#define SSC_SECTOR		512

enum ssc_res { SSC_SIMPLE = 1, SSC_MIRROR = 2, SSC_PARITY = 3 };
enum ssc_ext_state { SSC_IN_STEP = 0, SSC_NOT_IN_STEP = 1 };

/**
 * struct ssc_extent - one extent of one column of one copy
 * @vunit: virtual unit (256 MiB) of its group
 * @column: column
 * @copy: copy number
 * @member: index of its member, or SSC_NO_MEMBER when the member is
 *	missing
 * @off: byte offset of the extent's start on the member device
 * @state: SSC_IN_STEP, or SSC_NOT_IN_STEP (never read, F-MAP-014)
 */
struct ssc_extent {
	u64 vunit;
	u32 column;
	u32 copy;
	u32 member;
	u64 off;
	u32 state;
};

#define SSC_NO_MEMBER	0xFFFFFFFFU

/**
 * struct ssc_ov - one segment of newer bytes (the write-back cache or the
 *	journal, F-MAP-008, F-MAP-010), flattened by userspace: segments do
 *	not overlap and are sorted
 * @voff: virtual offset
 * @len: length (at most one interleave piece)
 * @nsrc: number of source copies
 * @member: the member of each source copy (SSC_NO_MEMBER: missing)
 * @off: the byte offset of each source copy on its member
 * @phase: journal: the offset of @voff's first byte within its 512-byte
 *	journal sector (the last two bytes of every journal sector are
 *	stamps whose real values are in @tails)
 * @tail: journal: index in the table's tails of the first tail pair this
 *	segment needs, or SSC_NO_TAILS
 */
struct ssc_ov {
	u64 voff;
	u32 len;
	u32 nsrc;
	u32 member[SSC_MAX_COPIES];
	u64 off[SSC_MAX_COPIES];
	u32 phase;
	u32 tail;
};

#define SSC_NO_TAILS	0xFFFFFFFFU

/**
 * struct ssc_space - a validated table: one space's layout
 * @res: enum ssc_res
 * @columns: columns
 * @redundancy: disk failures tolerated
 * @copies: data copies (mirror), else 1
 * @interleave: bytes per piece
 * @group_bytes: virtual bytes per extent group
 * @size: virtual size in bytes
 * @thin: unwritten groups read as zeros (F-MAP-002)
 * @k: data pieces per parity row
 * @coef: Q coefficients (F-MAP-013)
 * @n_members: members
 * @n_ext: extents, sorted by group, column, copy
 * @ext: the extents
 * @n_ov: overlay segments, sorted by offset, not overlapping
 * @ov: the overlay
 * @n_tails: tail pairs (two bytes each)
 * @tails: the journal's restored tail bytes
 */
struct ssc_space {
	u32 res;
	u32 columns;
	u32 redundancy;
	u32 copies;
	u64 interleave;
	u64 group_bytes;
	u64 size;
	u32 thin;
	u32 k;
	u8 coef[15];
	u32 n_members;
	u32 n_ext;
	struct ssc_extent *ext;
	u32 n_ov;
	struct ssc_ov *ov;
	u32 n_tails;
	u8 *tails;
};

/**
 * struct ssc_io - how the engine reads a member
 * @read: read @len bytes at byte @off of member @member into @buf;
 *	0, or a negative errno (the member then counts as missing for this
 *	read: rebuilt where the layout allows)
 * @ctx: passed to @read
 */
struct ssc_io {
	int (*read)(void *ctx, u32 member, u64 off, void *buf, size_t len);
	void *ctx;
};

/**
 * struct ssc_scratch - per-reader buffers (one reader at a time each)
 * @row: one row of pieces (columns x interleave)
 * @tmp: two pieces
 * @cmp: one piece, to compare copies
 * @missing: the pieces of @row with no readable copy
 * @row_vunit: group of @row
 * @row_num: row number of @row
 * @row_ok: @row holds a checked row
 */
struct ssc_scratch {
	u8 *row;
	u8 *tmp[2];
	u8 *cmp;
	u64 missing;
	u64 row_vunit;
	u64 row_num;
	bool row_ok;
};

int ssc_parse(struct ssc_space *sp, unsigned int argc, char **argv,
	      char *err, size_t errlen);
void ssc_free(struct ssc_space *sp);
int ssc_scratch_init(struct ssc_scratch *scr, const struct ssc_space *sp);
void ssc_scratch_free(struct ssc_scratch *scr);
int ssc_read(const struct ssc_space *sp, const struct ssc_io *io,
	     struct ssc_scratch *scr, u64 off, void *buf, size_t len,
	     char *err, size_t errlen);
int ssc_validate(struct ssc_space *sp, char *err, size_t errlen);
u64 ssc_table_args(const struct ssc_space *sp);

u8 ssc_gf_mul(u8 a, u8 b);
u8 ssc_gf_inv(u8 a);
int ssc_gf_coeffs(unsigned int k, u8 c[15]);
void ssc_gf_mul_piece(u8 *dst, const u8 *src, u8 c, size_t len, bool add);

#endif /* SSPACES_CORE_H */
