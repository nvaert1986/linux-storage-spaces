// SPDX-License-Identifier: GPL-2.0-only
/*
 * synth-pool.c - a small synthetic two-way mirror for the kernel replay
 * test (spec 005 T034): two sparse member images MEMBER0.raw and
 * MEMBER1.raw in OUTDIR (invented values: pool version 27, one group of
 * 256 MiB at drive unit 1, the kind 3 dirty region table at unit 0 with
 * clean slots). Each image is the data area plus two units; only the
 * headers, the records and the table slots hold data.
 *
 * Usage: synth-pool OUTDIR
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "build.h"
#include "sspaces.h"

#define UNIT	(256ULL << 20)
#define DATA	(512ULL << 20)
#define IMG	(DATA + 2 * UNIT)

static struct body b[16];
static uint8_t type[16], ver[16];
static int n;
static uint8_t pool_g[16], drv[2][16], sg[8][16];

static void add(uint8_t t, uint8_t v)
{
	type[n] = t;
	ver[n++] = v;
}

static void space(uint64_t id, uint8_t kind, uint64_t parent)
{
	struct sp17 s = {
		.id = id, .guid = sg[id % 8], .name = kind == 2 ? "space1" : "",
		.kind = kind, .size = UNIT, .col_extent = UNIT, .resiliency = 2,
		.redundancy = 1, .copies = 2, .columns = 1, .il_log2 = 18,
		.parent = parent,
	};

	bb_space17(&b[n], &s);
	add(3, 17);
}

int main(int argc, char **argv)
{
	static uint8_t slot[2 * 8192];
	struct img s2 = { slot, sizeof(slot), 0, 8 };
	int i, k, fd;

	if (argc != 2) {
		fprintf(stderr, "usage: synth-pool OUTDIR\n");
		return 2;
	}
	guid_fill(pool_g, 1);
	for (i = 0; i < 2; i++)
		guid_fill(drv[i], (uint8_t)(10 + i));
	for (i = 0; i < 8; i++)
		guid_fill(sg[i], (uint8_t)(40 + i));
	bb_pool16v(&b[n], pool_g, "examplepool", 27);
	add(1, 16);
	for (i = 0; i < 2; i++) {
		char nm[24];

		snprintf(nm, sizeof(nm), "disk-%d", i);
		bb_drive8(&b[n], 10 + i, drv[i], nm);
		add(2, 8);
	}
	space(100, 2, 0);
	space(101, 3, 100);
	for (i = 0; i < 2; i++) {
		bb_extent6u(&b[n], 100, 0, 0, (uint64_t)i, 10 + i, 1, 1);
		add(4, 6);
		bb_extent6u(&b[n], 101, 0, 0, (uint64_t)i, 10 + i, 0, 1);
		add(4, 6);
	}
	bi_drt_slot(&s2, 0, NULL, 0, 0, NULL);
	bi_drt_slot(&s2, 8192, NULL, 0, 0, NULL);
	for (i = 0; i < 2; i++) {
		struct img im;
		char path[512];

		bi_init(&im, 1 << 20, 0);
		bi_drive_hdr(&im, 3, pool_g, drv[i], 1);
		bi_store_hdr(&im, pool_g, 5);
		for (k = 0; k < n; k++)
			bi_record(&im, type[k], ver[k], &b[k]);
		snprintf(path, sizeof(path), "%s/MEMBER%d.raw", argv[1], i);
		fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		if (fd < 0 || pwrite(fd, im.buf, 1 << 20, 0) != 1 << 20 ||
		    pwrite(fd, slot, 8192, (off_t)DATA) != 8192 ||
		    pwrite(fd, slot + 8192, 8192, (off_t)(DATA + UNIT - 8192)) !=
		    8192 || ftruncate(fd, (off_t)IMG)) {
			perror(path);
			return 1;
		}
		close(fd);
		bi_free(&im);
	}
	return 0;
}
