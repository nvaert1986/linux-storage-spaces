// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_table.c - libFuzzer harness for the table parser the kernel target
 * runs (dm/sspaces_core.c ssc_parse, spec 003 T004): the input is a table
 * line's arguments (after "0 <sectors> sspaces"), split at spaces. A table
 * that parses must be readable without a crash: a few reads at offsets
 * taken from the input, over members whose bytes are a function of their
 * offset.
 */
#include <stdlib.h>
#include <string.h>
#include "sspaces_core.h"

#define SEP	" \t\r\n"	/* table fields are separated by white space */

/*
 * The members' bytes: ((offset * 31) >> 3) & 0xff, which repeats every
 * 2048 bytes (31 * 2048 / 8 = 31 * 256), so a read is copied from twice
 * that pattern instead of computed byte by byte (rows of parity spaces
 * are megabytes: the byte loop was most of the harness's time)
 */
#define PERIOD	2048
static u8 pattern[2 * PERIOD];

static int fake_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	u8 *p = buf;
	size_t n;

	(void)ctx;
	(void)member;
	if (len > (64U << 20))
		abort();	/* the engine reads at most a row at a time */
	if (!pattern[1]) {
		for (n = 0; n < sizeof(pattern); n++)
			pattern[n] = (u8)(n * 31 >> 3);
	}
	while (len) {
		n = len < PERIOD ? len : PERIOD;
		memcpy(p, pattern + off % PERIOD, n);
		p += n;
		off += n;
		len -= n;
	}
	return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct ssc_io io = { fake_read, NULL };
	struct ssc_space sp;
	struct ssc_scratch scr;
	char *text, *tok, *save = NULL, **argv, err[256];
	unsigned int argc = 0, i;
	u8 *buf;

	if (size > (1U << 20))
		return 0;
	text = malloc(size + 1);
	argv = malloc((size / 2 + 2) * sizeof(*argv));
	if (!text || !argv)
		goto out;
	memcpy(text, data, size);
	text[size] = 0;
	for (tok = strtok_r(text, SEP, &save); tok;
	     tok = strtok_r(NULL, SEP, &save))
		argv[argc++] = tok;
	if (ssc_parse(&sp, argc, argv, err, sizeof(err)))
		goto out;
	if (sp.size % 512 || sp.k > 15)
		abort();
	if (!ssc_scratch_init(&scr, &sp)) {
		buf = malloc(64 * 1024);
		for (i = 0; buf && i < 4; i++) {
			u64 off = (u64)(size * (i + 1) * 7919) % sp.size;
			size_t len = 64 * 1024;

			if (len > sp.size - off)
				len = (size_t)(sp.size - off);
			ssc_read(&sp, &io, &scr, off, buf, len, err,
				 sizeof(err));
		}
		free(buf);
		ssc_scratch_free(&scr);
	}
	ssc_free(&sp);
out:
	free(text);
	free(argv);
	return 0;
}
