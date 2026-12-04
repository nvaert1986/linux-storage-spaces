/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * sspaces.h - libsspaces: read the pool metadata of Storage Spaces member
 * disks (spec 001). Read-only: every device is opened O_RDONLY and nothing
 * is ever written (constitution Principle I).
 *
 * Format facts: the project's clean-room format specification (F-...
 * fact IDs; see docs/CLEAN-ROOM.md). Every value read from a disk is
 * checked before use (Principle III); a pool outside the verified facts is
 * refused as a whole (Principle II).
 */
#ifndef SSPACES_H
#define SSPACES_H

#include <stddef.h>
#include <stdint.h>

/* the release (the Makefile, the tools' --version and the packages read it) */
#define SSPACES_VERSION		"1.0.2"

#define SSPACES_GUID_LEN	16
#define SSPACES_GUID_STRLEN	39	/* "{8-4-4-4-12}" and the NUL */
#define SSPACES_MSG_LEN		256
#define SSPACES_MAX_DEVICES	256
#define SSPACES_MAX_MEMBERS	64
#define SSPACES_UNIT		(256ULL << 20)	/* F-MAP-001 */

/**
 * struct sspaces_err - why something was refused
 * @code: a negative errno: -EINVAL damaged or inconsistent metadata,
 *	-EOPNOTSUPP metadata outside the verified facts, -EIO a read error,
 *	-ENOMEM, -ENOENT not a Storage Spaces member
 * @msg: a one-line message naming the device and the offset
 */
struct sspaces_err {
	int code;
	char msg[SSPACES_MSG_LEN];
};

/**
 * struct sspaces_record - one record of the pool database (F-DB-003),
 *	assembled from its slot fragments (F-DB-002)
 * @type: record type (1 pool, 2 drive, 3 space, 4 extent, 5 column,
 *	6 tier, 7 metadata)
 * @version: record version
 * @hdr_word: the u16 at record header +4 (meaning open)
 * @first_slot: the slot the record starts in
 * @body_len: length of @body
 * @body: the fields after the 8-byte record header
 */
struct sspaces_record {
	uint8_t type;
	uint8_t version;
	uint16_t hdr_word;
	uint32_t first_slot;
	uint16_t body_len;
	const uint8_t *body;
};

/**
 * struct sspaces_member - one device that is a member of a pool
 * @path: the device or image as given
 * @pool_guid: pool GUID of its drive header (F-DISK-002)
 * @drive_guid: its drive GUID (matches a drive record, F-DB-005)
 * @part_start: byte offset of the Storage Spaces partition on the device
 * @part_size: size of that partition
 * @hdr_version: drive header version
 * @hdr_flags: drive header flags (bit 0: holds a database copy)
 * @has_db: it holds a database copy (F-DISK-003)
 * @db_seq: commit sequence of its copy (F-DB-001), when @has_db
 * @db_time: commit time of its copy (FILETIME), when @has_db
 * @db_old: its copy is older than the one chosen (F-DB-009): it was away
 *	while the pool changed
 * @db_err: @db_err.code is set when its copy failed its checks and was
 *	left out (F-DB-009: Windows then reads another copy); a warning
 * @drive: index of its drive record in the pool's @drives, or -1 when
 *	the database has no drive with its GUID (a retired member, stale)
 * @dev: index of its device in the set's device table (internal)
 * @stale: it was away while the pool changed: its database copy or its
 *	space metadata store is older, or column records name its extents
 *	(F-DB-009, F-MAP-014); only its extents in step are read
 */
struct sspaces_member {
	char *path;
	uint8_t pool_guid[SSPACES_GUID_LEN];
	uint8_t drive_guid[SSPACES_GUID_LEN];
	uint64_t part_start;
	uint64_t part_size;
	uint16_t hdr_version;
	uint16_t hdr_flags;
	int has_db;
	uint64_t db_seq;
	uint64_t db_time;
	int db_old;
	struct sspaces_err db_err;
	int drive;
	unsigned int dev;
	int stale;
};

/**
 * struct sspaces_drive - a drive record of the pool (F-DB-005)
 * @id: record ID
 * @guid: drive GUID
 * @name: name (UTF-8)
 * @model: model (UTF-8; empty for drive record version 5)
 * @serial: serial number (UTF-8; empty for drive record version 5)
 * @size: disk size in bytes
 * @data_size: size of the data area in bytes (F-MAP-001)
 * @member: index of the device in the pool's @members, or -1 when the
 *	drive is missing
 * @allocated: bytes of its data area used by extents
 * @stale_extents: its extents that column records name (F-MAP-014)
 * @flags: drive record flags (F-DB-005); SSPACES_DRIVE_HAS_DB: the member
 *	holds a pool database copy (known also for a missing member)
 */
struct sspaces_drive {
	uint64_t id;
	uint8_t guid[SSPACES_GUID_LEN];
	char *name;
	char *model;
	char *serial;
	uint64_t size;
	uint64_t data_size;
	int member;
	uint64_t allocated;
	unsigned int stale_extents;
	uint32_t flags;
};

#define SSPACES_DRIVE_HAS_DB	0x2

/**
 * struct sspaces_extent - one extent of one column of one copy (F-DB-007)
 * @vunit: virtual unit of its group (F-MAP-002)
 * @column: column
 * @copy: copy number (not renumbered after a repair, F-MAP-012)
 * @drive: index of its drive in the pool's @drives
 * @dunit: drive unit: the extent is at data area + @dunit x 256 MiB
 */
struct sspaces_extent {
	uint64_t vunit;
	uint32_t column;
	uint32_t copy;
	unsigned int drive;
	uint64_t dunit;
};

enum sspaces_resiliency {
	SSPACES_SIMPLE = 1,
	SSPACES_MIRROR = 2,
	SSPACES_PARITY = 3,
};

enum sspaces_health {
	SSPACES_HEALTHY,	/* every extent's drive is present */
	SSPACES_DEGRADED,	/* readable from the remaining copies or parity */
	SSPACES_FAILED,		/* more missing than the layout tolerates */
};

/**
 * struct sspaces_space - a space record (F-DB-006, F-DB-010, F-DB-011)
 * @id: record ID
 * @guid: GUID (the virtual disk's UniqueId)
 * @name: name (UTF-8)
 * @kind: 2 for a user's virtual disk; 1, 3, 6, 10, 11 internal (F-MAP-009)
 * @size: size in bytes
 * @thin: thin provisioned (provisioning 1; 2 is fixed)
 * @col_extent: size of one column extent in bytes
 * @resiliency: enum sspaces_resiliency
 * @redundancy: disk failures tolerated
 * @copies: data copies
 * @columns: columns
 * @interleave: interleave in bytes
 * @parent: index in the pool's @spaces of the space an internal space
 *	serves, or -1
 * @store_index: its metadata store in the kind 1 space (F-DB-012)
 * @group_units: 256 MiB units of virtual disk per extent group
 * @n_groups: number of extent groups present
 * @allocated: bytes of the virtual disk backed by present groups
 * @health: enum sspaces_health
 * @n_extents: number of extents
 * @extents: its extents, sorted by group, column and copy
 */
struct sspaces_space {
	uint64_t id;
	uint8_t guid[SSPACES_GUID_LEN];
	char *name;
	uint32_t kind;
	uint64_t size;
	int thin;
	uint64_t col_extent;
	uint32_t resiliency;
	uint32_t redundancy;
	uint32_t copies;
	uint32_t columns;
	uint64_t interleave;
	int parent;
	uint64_t store_index;
	uint64_t group_units;
	unsigned int n_groups;
	uint64_t allocated;
	int health;
	unsigned int n_extents;
	struct sspaces_extent *extents;
};

/**
 * struct sspaces_pool - the members of one pool and its database
 * @guid: the pool GUID
 * @n_members: number of devices found for this pool
 * @members: those devices
 * @db_member: index in @members of the copy that was read
 * @seq: commit sequence of that copy
 * @time: its commit time (FILETIME)
 * @n_records: number of records
 * @records: the records of that copy, in slot order
 * @rec_data: the bytes @records point into (internal)
 * @name: pool name (UTF-8)
 * @version: pool version (F-DB-004)
 * @logical_sector: logical sector size in bytes
 * @physical_sector: physical sector size in bytes
 * @n_drives: number of drive records
 * @drives: the drive records, in record order
 * @n_spaces: number of space records
 * @spaces: the space records, in record order
 * @health: as Windows reports the pool (F-DB-005): Warning when a member
 *	that holds a database copy is missing or stale, else Healthy
 * @error: @error.code is 0, or why the pool is refused (then @records,
 *	@drives and @spaces are empty)
 */
struct sspaces_pool {
	uint8_t guid[SSPACES_GUID_LEN];
	unsigned int n_members;
	struct sspaces_member *members;
	unsigned int db_member;
	uint64_t seq;
	uint64_t time;
	unsigned int n_records;
	struct sspaces_record *records;
	uint8_t *rec_data;
	char *name;
	uint32_t version;
	uint64_t logical_sector;
	uint64_t physical_sector;
	unsigned int n_drives;
	struct sspaces_drive *drives;
	unsigned int n_spaces;
	struct sspaces_space *spaces;
	int health;
	struct sspaces_err error;
};

/**
 * struct sspaces_devfail - a device that is not a usable member
 * @path: the device or image as given
 * @err: why
 */
struct sspaces_devfail {
	char *path;
	struct sspaces_err err;
};

/**
 * struct sspaces_set - the result of a scan
 * @n_pools: number of pools found
 * @pools: the pools, in the order their first member was given
 * @n_failed: number of devices that were not read as members
 * @failed: those devices
 * @devs: the devices, kept open read-only for reading (internal)
 * @n_devs: their number
 * @mem_names: names of buffer devices (internal)
 */
struct sspaces_set {
	unsigned int n_pools;
	struct sspaces_pool *pools;
	unsigned int n_failed;
	struct sspaces_devfail *failed;
	void *devs;
	unsigned int n_devs;
	void *mem_names;
};

struct sspaces_set *sspaces_scan(const char *const *paths, unsigned int n,
				 struct sspaces_err *err);
struct sspaces_set *sspaces_scan_mem(const uint8_t *const *bufs,
				     const size_t *lens, unsigned int n,
				     struct sspaces_err *err);
void sspaces_free(struct sspaces_set *set);

/* reading a space (spec 002) */
struct sspaces_reader;

/*
 * SSPACES_OPEN_INTERNAL: open an internal space (cache, journal, dirty
 * region table) as its parent reads it.
 * SSPACES_OPEN_CHECK: open a mirror even when its dirty region table has
 * entries (its copies are compared on every read anyway): for checking.
 */
#define SSPACES_OPEN_INTERNAL	0x1
#define SSPACES_OPEN_CHECK	0x2

int sspaces_space_open(const struct sspaces_set *set, unsigned int pool,
		       unsigned int space, unsigned int flags,
		       struct sspaces_reader **out, struct sspaces_err *err);

/**
 * struct sspaces_open_opts - how sspaces_space_open2() opens a space
 * @flags: SSPACES_OPEN_*
 * @copy: -1 to read every copy (compared); or a copy number of a mirror
 *	space to read that copy alone, without comparing (a per-copy view,
 *	spec 002 clarification 3): for a range where the copies differ
 */
struct sspaces_open_opts {
	unsigned int flags;
	int copy;
};

int sspaces_space_open2(const struct sspaces_set *set, unsigned int pool,
			unsigned int space, const struct sspaces_open_opts *o,
			struct sspaces_reader **out, struct sspaces_err *err);
int sspaces_read(struct sspaces_reader *r, uint64_t off, void *buf,
		 size_t len, struct sspaces_err *err);
uint64_t sspaces_reader_size(const struct sspaces_reader *r);
void sspaces_space_close(struct sspaces_reader *r);
int sspaces_table(const struct sspaces_reader *r, char **out,
		  struct sspaces_err *err);

/* checking a pool (spec 004) */
enum sspaces_severity {
	SSPACES_INFO,
	SSPACES_WARNING,	/* a state to act on: degraded, stale, dirty */
	SSPACES_ERROR,		/* an inconsistency: damage, copies or parity differ */
	SSPACES_UNCHECKED,	/* could not be checked (read error, outside the facts) */
};

/**
 * struct sspaces_finding - one result of sspaces_check()
 * @severity: enum sspaces_severity
 * @pool: index of the pool, or -1 (a device that is no member)
 * @space: index of the space in the pool, or -1
 * @member: index of the member in the pool, or -1
 * @off: start of the byte range of the space it applies to
 * @len: length of that range, 0 for none
 * @msg: what was found
 */
struct sspaces_finding {
	int severity;
	int pool;
	int space;
	int member;
	uint64_t off;
	uint64_t len;
	const char *msg;
};

/**
 * struct sspaces_check_opts - what sspaces_check() does
 * @sample: check one row in @sample (0 or 1: every row); the first and
 *	last row of every group are always checked
 * @space: only the space with this name or GUID, or NULL for all
 */
struct sspaces_check_opts {
	unsigned int sample;
	const char *space;
};

typedef void (*sspaces_check_cb)(const struct sspaces_finding *f,
				 void *ctx);

int sspaces_check(const struct sspaces_set *set,
		  const struct sspaces_check_opts *opts, sspaces_check_cb cb,
		  void *ctx);
/**
 * sspaces_text() - a name or message for text output: control characters
 *	(C0, DEL and the UTF-8 C1 range) as \\xHH per byte, so that a name
 *	stored on disk cannot move the cursor, retitle the terminal or forge
 *	lines (review S6); JSON output escapes on its own
 * @s: the text (UTF-8)
 *
 * Return: @s itself when it holds no control character, else one of four
 * rotating static buffers (not thread-safe; for the tools).
 */
const char *sspaces_text(const char *s);

/**
 * sspaces_parse_uint() - a decimal option value: digits only, nothing
 *	after them, at most @max (review L12: atoi() took "3x" and wrapped)
 * @s: the text
 * @max: the largest value allowed
 * @out: the value
 *
 * Return: 0, or -EINVAL.
 */
int sspaces_parse_uint(const char *s, unsigned long max, unsigned long *out);
void sspaces_guid_str(const uint8_t guid[SSPACES_GUID_LEN],
		      char out[SSPACES_GUID_STRLEN]);
uint32_t sspaces_crc32(uint32_t crc, const void *buf, size_t len);

#endif /* SSPACES_H */
