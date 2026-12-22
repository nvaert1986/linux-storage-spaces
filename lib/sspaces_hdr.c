// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_hdr.c - the drive header at the start of the Storage Spaces
 * partition (F-DISK-002) and the store header of the pool database
 * (F-DB-001). Both are 512 bytes with a CRC-32 over the 512 bytes taken
 * with the CRC field zero; their integers are big-endian.
 */
#include "sspaces_int.h"

#define HDR_SIG		"SPACEDB "
#define STORE_SIG	"SDBC    "

/* drive header versions 2 and 3 share one layout (F-DISK-002, V) */
#define HDR_VERSION_MIN	2
#define HDR_VERSION_MAX	3

static bool crc_ok(const u8 *buf)
{
	u8 tmp[SS_HDR_SIZE];

	memcpy(tmp, buf, SS_HDR_SIZE);
	memset(tmp + 0x0C, 0, 4);
	return sspaces_crc32(0, tmp, SS_HDR_SIZE) == get_be32(buf + 0x0C);
}

static bool guid_zero(const u8 *g)
{
	int i;

	for (i = 0; i < SSPACES_GUID_LEN; i++)
		if (g[i])
			return false;
	return true;
}

/**
 * ss_hdr_sig() - does a buffer start with the drive header signature
 * @buf: at least 8 bytes
 *
 * Return: true if it does.
 */
bool ss_hdr_sig(const u8 *buf)
{
	return !memcmp(buf, HDR_SIG, 8);
}

/**
 * ss_hdr_parse() - check and read a drive header (F-DISK-002)
 * @buf: the 512 bytes at the start of the partition
 * @h: the result
 * @err: error (its message has no device name; the caller adds it)
 *
 * Versions 2 and 3 are read; version 1 has another field order known only
 * from the driver (D) and is refused. A zero pool or drive GUID, or a flag
 * other than bit 0, is damage (F-DISK-002).
 *
 * Return: 0; -ENOENT without the signature; -EINVAL for a damaged header;
 * -EOPNOTSUPP for version 1 or an unknown version.
 */
int ss_hdr_parse(const u8 *buf, struct ss_drive_hdr *h,
		 struct sspaces_err *err)
{
	if (!ss_hdr_sig(buf))
		return ss_fail(err, -ENOENT, "no drive header");
	if (get_be16(buf + 0x0A) != SS_HDR_SIZE)
		return ss_fail(err, -EINVAL, "drive header size %u",
			       get_be16(buf + 0x0A));
	if (!crc_ok(buf))
		return ss_fail(err, -EINVAL, "drive header CRC mismatch");
	h->version = get_be16(buf + 0x08);
	if (h->version < HDR_VERSION_MIN || h->version > HDR_VERSION_MAX)
		return ss_fail(err, -EOPNOTSUPP,
			       "drive header version %u not supported",
			       h->version);
	memcpy(h->pool_guid, buf + 0x20, SSPACES_GUID_LEN);
	memcpy(h->drive_guid, buf + 0x30, SSPACES_GUID_LEN);
	h->flags = get_be16(buf + 0x40);
	if (guid_zero(h->pool_guid) || guid_zero(h->drive_guid))
		return ss_fail(err, -EINVAL, "drive header has a zero GUID");
	if (h->flags & ~SS_HDR_FLAG_DB)
		return ss_fail(err, -EINVAL, "drive header flags 0x%x",
			       h->flags);
	return 0;
}

/**
 * ss_store_parse() - check and read the store header (F-DB-001)
 * @buf: the 512 bytes at partition offset 0x1000
 * @pool_guid: the pool GUID of the member's drive header
 * @st: commit sequence, time, slot count and capacity of this copy
 * @err: error (without the device name)
 *
 * The slot size must be 64 and the slot count, which bounds the database
 * (F-DB-002), must cover the header slots and stay within the capacity.
 *
 * The state at +0x30 must be 1 or 2, the states seen on lab pools; the
 * sequence that counts is +0x38 in both.
 *
 * Return: 0, -EINVAL, or -EOPNOTSUPP for another state.
 */
int ss_store_parse(const u8 *buf, const u8 pool_guid[SSPACES_GUID_LEN],
		   struct ss_store *st, struct sspaces_err *err)
{
	if (memcmp(buf, STORE_SIG, 8))
		return ss_fail(err, -EINVAL, "no store header at 0x1000");
	if (get_be16(buf + 0x08) != 1 || get_be16(buf + 0x0A) != SS_STORE_SIZE)
		return ss_fail(err, -EINVAL,
			       "store header version %u size %u",
			       get_be16(buf + 0x08), get_be16(buf + 0x0A));
	if (!crc_ok(buf))
		return ss_fail(err, -EINVAL, "store header CRC mismatch");
	if (memcmp(buf + 0x10, pool_guid, SSPACES_GUID_LEN))
		return ss_fail(err, -EINVAL,
			       "store header names another pool");
	/*
	 * the state (F-DB-001, F-DB-009): 1 committed, both sequences equal;
	 * 2 a commit that wrote its header but did not finish, +0x40 one
	 * above +0x38, which is the sequence that counts and whose slots are
	 * used as they are (seen on a space store, POOL-013). States 3 and 4
	 * are known only from the driver, 0 and 5 are never used: refused.
	 */
	switch (get_be16(buf + 0x30)) {
	case 1:
		if (get_be64(buf + 0x38) != get_be64(buf + 0x40))
			return ss_fail(err, -EINVAL,
				       "store header sequences differ (%llu, %llu)",
				       (unsigned long long)get_be64(buf + 0x38),
				       (unsigned long long)get_be64(buf + 0x40));
		break;
	case 2:
		if (get_be64(buf + 0x40) != get_be64(buf + 0x38) + 1)
			return ss_fail(err, -EINVAL,
				       "store header in state 2 with sequences %llu, %llu",
				       (unsigned long long)get_be64(buf + 0x38),
				       (unsigned long long)get_be64(buf + 0x40));
		break;
	default:
		return ss_fail(err, -EOPNOTSUPP, "store state %u",
			       get_be16(buf + 0x30));
	}
	if (get_be32(buf + 0x24) != SS_SLOT_SIZE)
		return ss_fail(err, -EINVAL, "store slot size %u",
			       get_be32(buf + 0x24));
	st->capacity = get_be32(buf + 0x20);
	st->count = get_be32(buf + 0x28);
	if (st->count < SS_STORE_SLOTS || st->count > st->capacity)
		return ss_fail(err, -EINVAL,
			       "store slot count %u (capacity %u)", st->count,
			       st->capacity);
	st->seq = get_be64(buf + 0x38);
	st->seq_next = get_be64(buf + 0x40);
	st->state = get_be16(buf + 0x30);
	st->time = get_be64(buf + 0x48);
	return 0;
}
