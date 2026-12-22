// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_table.c - libFuzzer harness for the table parser the kernel target
 * runs (dm/sspaces_core.c ssc_parse, spec 003 T004): the input is a table
 * line's arguments (after "0 <sectors> sspaces"), split at spaces. A table
 * that parses must be readable without a crash: a few reads at offsets
 * taken from the input, over members whose bytes are a function of their
 * offset. A version 2 (read-write) table must also plan writes inside its
 * extents and, for a mirror, build table slots from its kept bytes (spec
 * 005 T023).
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

/* version 2: write plans and the table state over a parsed table */
static void check_v2(const struct ssc_space *sp, size_t size)
{
	static u8 slot[SSC_DRT_SLOT];
	struct ssc_wpiece *pc;
	struct ssc_drt drt;
	char err[256];
	u32 i, n;

	if ((sp->res != SSC_SIMPLE && sp->res != SSC_MIRROR) || sp->n_ov ||
	    sp->n_drt != (sp->res == SSC_MIRROR ? sp->copies : 0))
		abort();
	pc = malloc(ssc_write_plan_max(sp, 65536) * sizeof(*pc));
	for (i = 0; pc && i < 4; i++) {
		u64 off = (u64)(size * (i + 1) * 104729) % sp->size;
		size_t len = 65536;

		off -= off % 512;
		if (len > sp->size - off)
			len = (size_t)(sp->size - off);
		if (ssc_write_plan(sp, off, len, pc,
				   (u32)ssc_write_plan_max(sp, len), &n, err,
				   sizeof(err)))
			continue;
		while (n--)
			if (pc[n].member >= sp->n_members || !pc[n].len ||
			    pc[n].boff + pc[n].len > len)
				abort();
	}
	free(pc);
	if (sp->res != SSC_MIRROR || ssc_drt_init(&drt, sp))
		return;
	if (drt.n_groups && ssc_drt_want(&drt, 0) == 1 &&
	    !ssc_drt_select(&drt, SSC_DRT_MARK)) {
		if (drt.n_next < 2 || drt.n_next > SSC_DRT_MAX ||
		    ssc_drt_build(slot, drt.next, drt.n_next, sp->drt[0].kept[0]))
			abort();
		ssc_drt_done(&drt, 0);
	}
	ssc_drt_free(&drt);
}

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
	/* a per-copy view's table (FR-080): parsed alone, never read */
	{
		u8 id[SSC_ID_LEN];
		u32 copy;

		if (!ssc_parse_copy(argc, argv, id, &copy, err, sizeof(err)) &&
		    copy >= SSC_MAX_COPIES)
			abort();
	}
	if (ssc_parse(&sp, argc, argv, err, sizeof(err)))
		goto out;
	if (sp.size % 512 || sp.k > 15)
		abort();
	if (sp.version == SSC_TABLE_VERSION_RW)
		check_v2(&sp, size);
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
