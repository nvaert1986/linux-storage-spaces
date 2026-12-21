/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * sspaces_int.h - internal declarations of libsspaces.
 */
#ifndef SSPACES_INT_H
#define SSPACES_INT_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sspaces.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n)		(1UL << (n))
#define ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))
#define __printf(a, b)	__attribute__((format(printf, a, b)))

/* F-DISK-002, F-DB-001, F-DB-002, F-MAP-001 */
#define SS_HDR_SIZE		512
#define SS_STORE_OFF		0x1000
#define SS_STORE_SIZE		512
#define SS_SLOT_SIZE		64
#define SS_SLOT_DATA		48
#define SS_STORE_SLOTS		8	/* slots 0 to 7 are the store header */
#define SS_DATA_AREA		(512ULL << 20)
#define SS_REC_HDR		8

/* limits of the reader (plan.md), never values from the disk */
#define SS_MAX_USED_SLOTS	BIT(20)
#define SS_MAX_FRAGMENTS	((SS_REC_HDR + 65535 + SS_SLOT_DATA - 1) / \
				 SS_SLOT_DATA)
#define SS_READ_CHUNK		BIT(20)

static inline u16 get_be16(const u8 *p)
{
	return (u16)(p[0] << 8 | p[1]);
}

static inline u32 get_be32(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

static inline u64 get_be64(const u8 *p)
{
	return (u64)get_be32(p) << 32 | get_be32(p + 4);
}

static inline u32 get_le32(const u8 *p)
{
	return (u32)p[3] << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0];
}

static inline u64 get_le64(const u8 *p)
{
	return (u64)get_le32(p + 4) << 32 | get_le32(p);
}

/**
 * struct ss_dev - a device or image, or a buffer (tests and fuzzing)
 * @path: name for messages
 * @own: the copy of the path made by ss_dev_open() (@path points to it)
 * @fd: open file descriptor, or -1 for a buffer
 * @mem: the buffer, when @fd is -1
 * @size: size in bytes
 */
struct ss_dev {
	const char *path;
	char *own;		/* the copy @path points to, if any */
	int fd;
	const u8 *mem;
	u64 size;
};

__printf(3, 4)
int ss_fail(struct sspaces_err *err, int code, const char *fmt, ...);

/*
 * one slot of a mirror's dirty region table (F-MAP-004), as one copy of
 * the table space holds it: @valid when its signature, count and CRC
 * hold; @groups the first entries (marked extent groups)
 */
#define SS_DRT_SHOWN	8
struct ss_drt_slot {
	bool valid;
	u32 count;
	u64 groups[SS_DRT_SHOWN];
};

int ss_drt_read_copy(const struct sspaces_set *set, unsigned int pool,
		     unsigned int table, int copy, struct ss_drt_slot slot[2],
		     struct sspaces_err *err);

int ss_dev_open(struct ss_dev *d, const char *path, struct sspaces_err *err);
void ss_dev_mem(struct ss_dev *d, const char *name, const u8 *buf,
		size_t len);
int ss_dev_read(const struct ss_dev *d, u64 off, void *buf, size_t len,
		struct sspaces_err *err);
void ss_dev_close(struct ss_dev *d);

/**
 * struct ss_part - where the Storage Spaces partition lies
 * @start: byte offset on the device
 * @size: size in bytes
 */
struct ss_part {
	u64 start;
	u64 size;
};

int ss_gpt_find(const struct ss_dev *d, struct ss_part *part,
		struct sspaces_err *err);

/**
 * struct ss_drive_hdr - the checked drive header (F-DISK-002)
 * @version: header version
 * @flags: flags (bit 0: database copy)
 * @pool_guid: pool GUID
 * @drive_guid: this member's drive GUID
 */
struct ss_drive_hdr {
	u16 version;
	u16 flags;
	u8 pool_guid[SSPACES_GUID_LEN];
	u8 drive_guid[SSPACES_GUID_LEN];
};

#define SS_HDR_FLAG_DB	0x0001

int ss_hdr_parse(const u8 *buf, struct ss_drive_hdr *h,
		 struct sspaces_err *err);
bool ss_hdr_sig(const u8 *buf);

/**
 * struct ss_db - one copy of the pool database (F-DB-001, F-DB-002)
 * @seq: commit sequence
 * @time: commit time (FILETIME)
 * @n_records: number of records
 * @records: records in slot order; their bodies point into @data
 * @data: the assembled record bytes
 * @hdr_ok: the store header passed its checks (@seq and @time are valid
 *	even when the rest of the copy failed)
 */
struct ss_db {
	bool hdr_ok;
	u64 seq;
	u64 time;
	unsigned int n_records;
	struct sspaces_record *records;
	u8 *data;
};

/**
 * struct ss_store - the checked store header (F-DB-001)
 * @seq: commit sequence
 * @time: commit time (FILETIME)
 * @count: slot count: the database is slots 8 to @count - 1 (F-DB-002)
 * @capacity: capacity of the store in slots
 */
struct ss_store {
	u64 seq;
	u64 time;
	u32 count;
	u32 capacity;
};

int ss_store_parse(const u8 *buf, const u8 pool_guid[SSPACES_GUID_LEN],
		   struct ss_store *st, struct sspaces_err *err);
int ss_db_read(const struct ss_dev *d, const struct ss_part *part,
	       const u8 pool_guid[SSPACES_GUID_LEN], struct ss_db *db,
	       struct sspaces_err *err);
void ss_db_free(struct ss_db *db);
bool ss_db_equal(const struct ss_db *a, const struct ss_db *b);

struct sspaces_set *ss_scan(struct ss_dev *devs, unsigned int n,
			    struct sspaces_err *err);

/* record types (F-DB-003) */
enum {
	SS_REC_POOL = 1,
	SS_REC_DRIVE = 2,
	SS_REC_SPACE = 3,
	SS_REC_EXTENT = 4,
	SS_REC_COLUMN = 5,
	SS_REC_TIER = 6,
	SS_REC_METADATA = 7,
};

/* the fields a record table can keep (sspaces_rec.c) */
enum {
	SS_K_NONE,
	SS_K_GUID,
	SS_K_NAME,
	SS_K_DESC,
	SS_K_POOL_VERSION,
	SS_K_LSS,
	SS_K_PSS,
	SS_K_UNIT,
	SS_K_MODEL,
	SS_K_SERIAL,
	SS_K_SIZE,
	SS_K_DATA_SIZE,
	SS_K_KIND,
	SS_K_COL_EXTENT,
	SS_K_RESILIENCY,
	SS_K_REDUNDANCY,
	SS_K_COPIES,
	SS_K_COLUMNS,
	SS_K_INTERLEAVE,
	SS_K_PARENT,
	SS_K_OWNER,
	SS_K_VUNIT,
	SS_K_COLUMN,
	SS_K_COPY,
	SS_K_DRIVE,
	SS_K_DUNIT,
	SS_K_PROVISIONING,
	SS_K_PARITY_GROUPS,
	SS_K_GUID_COUNT,
	SS_K_PAIR_COUNT,
	SS_K_STORE_INDEX,
	SS_K_GROUP,
	SS_K_STATE,
	SS_K_DRIVE_FLAGS,
	SS_K_MAX,	/* at most 64: ss_fields.set is a u64 */
};

/**
 * struct ss_field - one decoded field
 * @v: the integer (or the code unit count of a string)
 * @p: the bytes of a GUID, string or byte field (big-endian UTF-16 for
 *	a string), pointing into the record
 * @len: their length in bytes
 */
struct ss_field {
	u64 v;
	const u8 *p;
	u32 len;
};

/**
 * struct ss_fields - the decoded fields of a record
 * @id: the record ID
 * @set: bit k set when field k was decoded
 * @k: the fields, by SS_K_*
 */
struct ss_fields {
	u64 id;
	u64 set;
	struct ss_field k[SS_K_MAX];
};

int ss_rec_decode(const struct sspaces_record *r, struct ss_fields *out,
		  struct sspaces_err *err);
bool ss_rec_known(u8 type, u8 version);
int ss_rec_self_check(void);

/**
 * struct ss_ov_entry - newer bytes of a parity space (sspaces_overlay.c)
 * @voff: virtual offset
 * @len: length
 * @src: offset of the bytes in the journal or cache space
 * @seq: apply order among entries that overlap (journal LSN; 0 cache)
 * @jentry: journal: offset of the entry holding them (its sector tails
 *	must be restored before the bytes are used)
 * @jsect: journal: sectors of that entry
 */
struct ss_ov_entry {
	u64 voff;
	u32 len;
	u64 src;
	u64 seq;
	u64 jentry;
	u32 jsect;
};

/**
 * struct ss_overlay - the newer bytes of a parity space, sorted by offset
 * @e: entries
 * @n: their number
 * @cap: allocated entries
 * @maxlen: the longest entry
 * @journal: from a journal (else a cache)
 */
struct ss_overlay {
	struct ss_ov_entry *e;
	u32 n;
	u32 cap;
	u32 maxlen;
	bool journal;
};

int ss_journal_load(struct sspaces_reader *jr, const struct sspaces_space *s,
		    struct ss_overlay *o, struct sspaces_err *err);
int ss_cache_load(struct sspaces_reader *cr, const struct sspaces_space *s,
		  struct ss_overlay *o, struct sspaces_err *err);
void ss_overlay_free(struct ss_overlay *o);
struct sspaces_reader *ss_reader_mem(const u8 *buf, u64 len);

struct ss_stale_ext {
	u64 vunit;
	u32 column;
	u32 copy;
};

/**
 * struct ss_stale - extents not in step (F-DB-012, F-MAP-014)
 * @used: the space's store was read (Server 2025 pools)
 * @n: number of extents
 * @alloc: room in @e
 * @e: group, column and copy of each, sorted
 */
struct ss_stale {
	bool used;
	bool failed;	/* the column records could not be loaded (L3) */
	u32 n;
	u32 alloc;	/* room in @e */
	struct ss_stale_ext *e;	/* sorted */
};

int ss_stale_load(const struct sspaces_set *set,
		  const struct sspaces_pool *p, const struct sspaces_space *s,
		  struct ss_stale *st, struct sspaces_err *err);
int ss_stale_load2(const struct sspaces_set *set,
		   const struct sspaces_pool *p, const struct sspaces_space *s,
		   struct ss_stale *st, u8 *old, int k1,
		   struct sspaces_err *err);
int ss_find_kind1(const struct sspaces_pool *p);
bool ss_stale_has(const struct ss_stale *st, const struct sspaces_extent *e);
bool ss_copies_ok(const struct sspaces_space *s);
bool ss_copies_ok_tree(const struct sspaces_pool *p,
		       const struct sspaces_space *s);
void ss_space_health(const struct sspaces_pool *p, struct sspaces_space *s,
		     const struct ss_stale *st);
void ss_needed_health(struct sspaces_pool *p);
void ss_pool_health(struct sspaces_pool *p);
void ss_health_refresh(struct sspaces_set *set);
void ss_stale_free(struct ss_stale *st);

int ss_pool_build(struct sspaces_pool *p);
void ss_pool_clear(struct sspaces_pool *p);

#endif /* SSPACES_INT_H */
