// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_gpt.c - find the Storage Spaces partition (F-DISK-001) in a GPT
 * (UEFI specification, chapter 5). Only the primary GPT is read; a damaged
 * one is refused rather than repaired from the backup. The MBR form of the
 * partition is known only from the driver (D), so it is refused.
 */
#include <stdlib.h>
#include "sspaces_int.h"

#define GPT_SIG			"EFI PART"
#define GPT_HDR_MIN		92
#define GPT_MAX_ENTRIES		1024
#define GPT_MAX_ENTRY_SIZE	4096

/* E75CAF8F-F680-4CEE-AFA3-B001E56EFC2D in the mixed-endian GPT order */
static const u8 ss_part_type[16] = {
	0x8F, 0xAF, 0x5C, 0xE7, 0x80, 0xF6, 0xEE, 0x4C,
	0xAF, 0xA3, 0xB0, 0x01, 0xE5, 0x6E, 0xFC, 0x2D,
};

static int gpt_header(const struct ss_dev *d, u32 lbs, u8 *hdr,
		      struct sspaces_err *err)
{
	u32 hsize, crc;
	u8 tmp[GPT_MAX_ENTRY_SIZE];
	int ret;

	ret = ss_dev_read(d, lbs, hdr, lbs, err);
	if (ret)
		return ret;
	if (memcmp(hdr, GPT_SIG, 8))
		return -ENOENT;
	hsize = get_le32(hdr + 0x0C);
	if (hsize < GPT_HDR_MIN || hsize > lbs)
		return ss_fail(err, -EINVAL, "%s: GPT header size %u",
			       d->path, hsize);
	memcpy(tmp, hdr, hsize);
	memset(tmp + 0x10, 0, 4);
	crc = sspaces_crc32(0, tmp, hsize);
	if (crc != get_le32(hdr + 0x10))
		return ss_fail(err, -EINVAL, "%s: GPT header CRC mismatch",
			       d->path);
	if (get_le64(hdr + 0x18) != 1)
		return ss_fail(err, -EINVAL, "%s: GPT header not at LBA 1",
			       d->path);
	return 0;
}

/**
 * ss_gpt_find() - the Storage Spaces partition of a GPT disk
 * @d: the device
 * @part: its start and size
 * @err: error
 *
 * Return: 0; -ENOENT when the device has no GPT or no such partition;
 * -EINVAL for a damaged GPT; -EOPNOTSUPP for more than one.
 */
int ss_gpt_find(const struct ss_dev *d, struct ss_part *part,
		struct sspaces_err *err)
{
	static const u32 sizes[] = { 512, 4096 };
	u8 hdr[GPT_MAX_ENTRY_SIZE];
	u64 elba, start, end, found = 0;
	u32 lbs = 0, n, esize, i;
	u8 *ents;
	size_t total;
	int ret = -ENOENT;

	for (i = 0; i < 2; i++) {
		if (d->size < 2ULL * sizes[i])
			continue;
		ret = gpt_header(d, sizes[i], hdr, err);
		if (ret != -ENOENT) {
			lbs = sizes[i];
			break;
		}
	}
	if (ret == -ENOENT)
		return ss_fail(err, -ENOENT, "%s: no GPT and no drive header",
			       d->path);
	if (ret)
		return ret;
	elba = get_le64(hdr + 0x48);
	n = get_le32(hdr + 0x50);
	esize = get_le32(hdr + 0x54);
	if (esize < 128 || esize > GPT_MAX_ENTRY_SIZE || esize % 8 ||
	    n == 0 || n > GPT_MAX_ENTRIES)
		return ss_fail(err, -EINVAL,
			       "%s: GPT entry array %u x %u not supported",
			       d->path, n, esize);
	if (elba < 2 || elba > d->size / lbs)
		return ss_fail(err, -EINVAL, "%s: GPT entry LBA %llu",
			       d->path, (unsigned long long)elba);
	total = (size_t)n * esize;
	ents = malloc(total);
	if (!ents)
		return ss_fail(err, -ENOMEM, "%s: out of memory", d->path);
	ret = ss_dev_read(d, elba * lbs, ents, total, err);
	if (ret)
		goto out;
	if (sspaces_crc32(0, ents, total) != get_le32(hdr + 0x58)) {
		ret = ss_fail(err, -EINVAL, "%s: GPT entry array CRC mismatch",
			      d->path);
		goto out;
	}
	for (i = 0; i < n; i++) {
		const u8 *e = ents + (size_t)i * esize;

		if (memcmp(e, ss_part_type, 16))
			continue;
		start = get_le64(e + 0x20);
		end = get_le64(e + 0x28);
		if (start == 0 || end < start ||
		    end >= d->size / lbs) {
			ret = ss_fail(err, -EINVAL,
				      "%s: Storage Spaces partition %u has LBAs %llu to %llu",
				      d->path, i, (unsigned long long)start,
				      (unsigned long long)end);
			goto out;
		}
		if (found++) {
			ret = ss_fail(err, -EOPNOTSUPP,
				      "%s: more than one Storage Spaces partition",
				      d->path);
			goto out;
		}
		part->start = start * lbs;
		part->size = (end - start + 1) * lbs;
	}
	ret = found ? 0 : ss_fail(err, -ENOENT,
				  "%s: no Storage Spaces partition", d->path);
out:
	free(ents);
	return ret;
}
