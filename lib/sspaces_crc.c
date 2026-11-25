// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_crc.c - CRC-32 with the common zlib polynomial (reflected
 * 0xEDB88320, initial value and final XOR all ones), as the drive header
 * (F-DISK-002), the store header (F-DB-001) and GPT use it.
 */
#include "sspaces_int.h"

static u32 crc_table[256];
static bool crc_ready;

static void crc_init(void)
{
	u32 i, j, c;

	for (i = 0; i < 256; i++) {
		c = i;
		for (j = 0; j < 8; j++)
			c = (c & 1) ? 0xEDB88320U ^ (c >> 1) : c >> 1;
		crc_table[i] = c;
	}
	crc_ready = true;
}

/**
 * sspaces_crc32() - CRC-32 (zlib) of a buffer
 * @crc: 0 to start, or the result of the previous part to continue
 * @buf: the data
 * @len: its length
 *
 * Return: the CRC-32 of everything so far.
 */
uint32_t sspaces_crc32(uint32_t crc, const void *buf, size_t len)
{
	const u8 *p = buf;

	if (!crc_ready)
		crc_init();
	crc = ~crc;
	while (len--)
		crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return ~crc;
}
