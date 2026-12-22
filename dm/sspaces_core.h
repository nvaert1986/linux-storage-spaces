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
#define SSC_TABLE_VERSION_RW	2	/* read-write (spec 005, FR-062) */
#define SSC_ID_LEN		16	/* the instance id: 128 bits, 32 hex */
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

struct ssc_drt_copy;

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
 * @version: the table version (1 read-only, 2 read-write)
 * @lss: version 2: the pool's logical sector size, 512 or 4096 (FR-019);
 *	every write and table slot is whole sectors of it
 * @id: version 2: the instance id the per-copy views name (FR-062)
 * @n_drt: version 2 mirror: copies of the dirty region table space
 * @drt: version 2 mirror: per copy its member, slot offsets and kept
 *	bytes (struct ssc_drt_copy)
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
	u32 version;
	u32 lss;
	u8 id[SSC_ID_LEN];
	u32 n_drt;
	struct ssc_drt_copy *drt;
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

/* --- writes (spec 005) --- */

/**
 * struct ssc_wpiece - one piece of a write, from ssc_write_plan()
 * @vunit: virtual unit (256 MiB) of the piece's extent group
 * @column: column
 * @copy: copy number of the extent
 * @member: member index
 * @off: byte offset on the member
 * @len: length in bytes (at most one interleave)
 * @boff: offset of the piece's bytes in the caller's buffer
 */
struct ssc_wpiece {
	u64 vunit;
	u32 column;
	u32 copy;
	u32 member;
	u64 off;
	u32 len;
	u64 boff;
};

u64 ssc_write_plan_max(const struct ssc_space *sp, size_t len);
int ssc_write_plan(const struct ssc_space *sp, u64 off, size_t len,
		   struct ssc_wpiece *pc, u32 max, u32 *n, char *err,
		   size_t errlen);

/*
 * The dirty region table of a mirror (FR-016, F-MAP-004, F-MAP-015): two
 * 8 KiB slots per copy of the table space, each "SPACEDRT", a u64
 * sequence, a u32 count, a u32 CRC-32 (zlib) of the first 0x18 + 8 x count
 * bytes with the CRC field zero, then count u64 entries (extent group
 * numbers, in 256 MiB units); every field little-endian.
 */
#define SSC_DRT_SLOT		8192U
#define SSC_DRT_HDR		0x18U
#define SSC_DRT_KEPT		(SSC_DRT_SLOT - SSC_DRT_HDR)
#define SSC_DRT_MAX		1021U
/* plan decision 5 (b): candidates are removed after this idle time */
#define SSC_DRT_IDLE_MS		5000U

/**
 * struct ssc_drt_copy - one copy of the table space
 * @member: member index
 * @slot: byte offsets of slot A and slot B on the member
 * @kept: per slot the SSC_DRT_KEPT bytes after the header as found at
 *	setup (FR-035), or NULL for zeros; freed by ssc_drt_free()
 */
struct ssc_drt_copy {
	u32 member;
	u64 slot[2];
	u8 *kept[2];
};

/**
 * struct ssc_drt_group - the table state of one existing extent group
 * @vunit: the group's number (its virtual unit), the value of an entry
 * @last_end: the drt's flush count when the group's last write completed
 * @inflight: writes into the group issued and not yet completed
 * @marked: the group is in the durable table (both slots, every copy)
 * @want: the group must be marked before a write may be issued to it
 * @pending: a completed write that no completed flush covers yet
 * @next: the group is in the table being written
 * @suspect: a request that touched the group failed: its copies may
 *	differ for the rest of the instance's life (FR-084)
 */
struct ssc_drt_group {
	u64 vunit;
	u64 last_end;
	u32 inflight;
	u8 marked;
	u8 want;
	u8 pending;
	u8 next;
	u8 suspect;
};

/**
 * struct ssc_drt - the dirty region table of one mirror space
 * @n_copies: copies of the table space (the mirror's copies)
 * @copy: the copies
 * @n_groups: existing extent groups (at most SSC_DRT_MAX, FR-017)
 * @grp: the groups, sorted by number
 * @n_entries: entries of the durable table
 * @entries: the durable table's entries
 * @n_next: entries of the table being written
 * @next: the entries of the table being written (from ssc_drt_select())
 * @fseq: flushes started
 * @busy: a table write is in progress (one at a time)
 * @failed: a write or table write failed: no more writes, the table is
 *	never cleared by this instance (FR-037)
 */
struct ssc_drt {
	u32 n_copies;
	struct ssc_drt_copy copy[SSC_MAX_COPIES];
	u32 n_groups;
	struct ssc_drt_group *grp;
	u32 n_entries;
	u64 *entries;
	u32 n_next;
	u64 *next;
	u64 fseq;
	u32 busy;
	u32 failed;
};

/* what ssc_drt_select() puts in the next table */
enum ssc_drt_mode {
	SSC_DRT_MARK = 1,	/* the marked groups and the wanted ones */
	SSC_DRT_REMOVE = 2,	/* the marked groups minus the candidates */
	SSC_DRT_CLEAR = 3,	/* nothing: the clean table (FR-034) */
};

u32 ssc_crc32(const void *buf, size_t len);
int ssc_drt_build(u8 *slot, const u64 *entries, u32 n, const u8 *kept);
int ssc_drt_init(struct ssc_drt *drt, const struct ssc_space *sp);
void ssc_drt_free(struct ssc_drt *drt);
int ssc_drt_find(const struct ssc_drt *drt, u64 vunit);
int ssc_drt_want(struct ssc_drt *drt, u32 g);
int ssc_drt_select(struct ssc_drt *drt, enum ssc_drt_mode mode);
void ssc_drt_done(struct ssc_drt *drt, int err);
int ssc_drt_write_begin(struct ssc_drt *drt, u32 g);
void ssc_drt_write_end(struct ssc_drt *drt, u32 g, int err);
u64 ssc_drt_flush_begin(struct ssc_drt *drt);
void ssc_drt_flush_end(struct ssc_drt *drt, u64 id, int err);
bool ssc_drt_cand(const struct ssc_drt *drt, u32 g);
void ssc_drt_set_suspect(struct ssc_drt *drt, u32 g);
bool ssc_drt_suspect(const struct ssc_drt *drt, const struct ssc_space *sp,
		     u64 off, u64 len);
u32 ssc_drt_n_suspect(const struct ssc_drt *drt);
int ssc_read_copy(const struct ssc_space *sp, const struct ssc_io *io,
		  u32 copy, u64 off, void *buf, size_t len, char *err,
		  size_t errlen);

int ssc_parse_copy(unsigned int argc, char **argv, u8 id[SSC_ID_LEN],
		   u32 *copy, char *err, size_t errlen);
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
