// SPDX-License-Identifier: GPL-2.0-only
/*
 * make-seeds.c - write the seed inputs of the fuzz harnesses from the
 * unit test builder (invented values): fuzz/corpus/<harness>/seed-*.
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "sspaces.h"
#include "build.h"

static void save(const char *path, const uint8_t *lead, size_t nlead,
		 const uint8_t *buf, size_t len)
{
	FILE *f = fopen(path, "wb");

	if (!f) {
		perror(path);
		return;
	}
	fwrite(lead, 1, nlead, f);
	fwrite(buf, 1, len, f);
	fclose(f);
}

static struct body pool_body, extent_body;

static void member(struct img *im, uint8_t seed, uint64_t seq)
{
	uint8_t pool[16], drv[16];
	struct body b = { .n = 0 };

	guid_fill(pool, 1);
	guid_fill(drv, seed);
	bi_init(im, 8192, 0);
	bi_drive_hdr(im, 3, pool, drv, 1);
	bi_store_hdr(im, pool, seq);
	bb_pool16(&b, pool, "examplepool");
	bi_record(im, 1, 16, &b);
	pool_body = b;
	bb_drive8(&b, 5, drv, "disk-a");
	bi_record(im, 2, 8, &b);
	b.n = 0;
	bb_varint(&b, 0);
	bb_varint(&b, 1);
	bb_u16(&b, 0);
	bb_varint(&b, 0);
	bb_varint(&b, 12);
	bb_varint(&b, 0);
	bb_varint(&b, 0);
	bb_varint(&b, 0);
	bb_varint(&b, ~0ULL);
	bb_varint(&b, 5);
	bb_varint(&b, 3);
	bi_record(im, 4, 6, &b);
	extent_body = b;
}

/* a whole simple pool of two members, one 512 MiB space */
static void pool_member(struct img *im, uint8_t seed, uint64_t seq)
{
	uint8_t pool[16], d0[16], d1[16], sgu[16];
	struct body b = { .n = 0 };
	struct sp17 s = {
		.id = 100, .guid = sgu, .name = "space1", .kind = 2,
		.size = 512ULL << 20, .col_extent = 256ULL << 20,
		.resiliency = 1, .copies = 1, .columns = 2, .il_log2 = 18,
	};

	guid_fill(pool, 1);
	guid_fill(d0, 10);
	guid_fill(d1, 11);
	guid_fill(sgu, 40);
	bi_init(im, 16384, 0);
	bi_drive_hdr(im, 3, pool, seed == 10 ? d0 : d1, 1);
	bi_store_hdr(im, pool, seq);
	bb_pool16(&b, pool, "examplepool");
	bi_record(im, 1, 16, &b);
	bb_drive8(&b, 10, d0, "disk-0");
	bi_record(im, 2, 8, &b);
	bb_drive8(&b, 11, d1, "disk-1");
	bi_record(im, 2, 8, &b);
	bb_space17(&b, &s);
	bi_record(im, 3, 17, &b);
	bb_extent6(&b, 100, 0, 0, 0, 10, 1);
	bi_record(im, 4, 6, &b);
	bb_extent6(&b, 100, 0, 1, 0, 11, 1);
	bi_record(im, 4, 6, &b);
}

int main(void)
{
	struct img a, b;
	uint8_t one = 0, two = 1, rec[2];
	uint8_t both[2 * 8192];

	member(&a, 10, 6);
	member(&b, 11, 2);
	save("fuzz/corpus/fuzz_db/seed-one", &one, 1, a.buf, a.size);
	memcpy(both, a.buf, a.size);
	memcpy(both + a.size, b.buf, b.size);
	save("fuzz/corpus/fuzz_db/seed-two", &two, 1, both, sizeof(both));
	/* the record bodies, for fuzz_rec */
	rec[0] = 1;
	rec[1] = 16;
	save("fuzz/corpus/fuzz_rec/seed-pool16", rec, 2, pool_body.b,
	     pool_body.n);
	rec[0] = 4;
	rec[1] = 6;
	save("fuzz/corpus/fuzz_rec/seed-extent6", rec, 2, extent_body.b,
	     extent_body.n);
	bi_free(&a);
	bi_free(&b);
	{
		uint8_t pair[2 * 16384];

		pool_member(&a, 10, 5);
		pool_member(&b, 11, 5);
		memcpy(pair, a.buf, a.size);
		memcpy(pair + a.size, b.buf, b.size);
		save("fuzz/corpus/fuzz_db/seed-pool", &two, 1, pair,
		     sizeof(pair));
		/* fuzz_rwcheck: the same pool (spec 005 T016) */
		save("fuzz/corpus/fuzz_rwcheck/seed-pool", &two, 1, pair,
		     sizeof(pair));
		bi_free(&a);
		bi_free(&b);
	}
	/*
	 * fuzz_drt: two slots, as the T009 builder writes them: clean and
	 * marked (sequence 0, the writer's form), marked with a sequence
	 * and torn (spec 005 T016)
	 */
	{
		static uint8_t s2[2 * 8192 + 1];
		static const uint64_t e[3] = { 0, 4, 1500 };
		struct img t = { s2, sizeof(s2), 0, 8 };

		bi_drt_slot(&t, 0, NULL, 0, 0, NULL);
		bi_drt_slot(&t, 8192, e, 2, 0, NULL);
		save("fuzz/corpus/fuzz_drt/seed-clean-marks", NULL, 0, s2,
		     2 * 8192);
		bi_drt_slot(&t, 0, e, 3, 7, NULL);
		bi_drt_slot(&t, 8192, e, 2, 0, "\0\0\0\0\0\0\0\0");
		save("fuzz/corpus/fuzz_drt/seed-seq-torn", NULL, 0, s2,
		     2 * 8192);
	}
	/* fuzz_table: version 2 tables (spec 005 T023), neutral names */
#define T2_ID		"00112233445566778899aabbccddeeff"
#define T2_MIRROR	"2 2 1 1 2 262144 268435456 536870912 0 512 " T2_ID " 2 a b 4"
#define T2_M_EXT	"0 0 0 0 536870912 0 0 0 1 1 536870912 0 " \
			"1 0 0 0 805306368 0 1 0 1 1 805306368 0"
#define T2_M_DRT	"2 0 0 268427264 z z 1 0 268427264 z z"
#define T2_SIMPLE	"2 1 2 0 1 262144 536870912 536870912 0 4096 " T2_ID " 2 a b 2"
#define T2_S_EXT	"0 0 0 0 536870912 0 0 1 0 1 536870912 0"
#define T2_O_EXT	"0 0 0 0 536870912 0 0 1 0 0 536870912 0"
	{
		static const char m2[] = T2_MIRROR " " T2_M_EXT " " T2_M_DRT;
		static const char s2[] = T2_SIMPLE " " T2_S_EXT " 0";
		static const char o2[] = T2_SIMPLE " " T2_O_EXT " 0";
		static const char c2[] = "1 " T2_ID " 1";

		save("fuzz/corpus/fuzz_table/seed-v2-mirror", NULL, 0,
		     (const uint8_t *)m2, sizeof(m2) - 1);
		save("fuzz/corpus/fuzz_table/seed-v2-simple", NULL, 0,
		     (const uint8_t *)s2, sizeof(s2) - 1);
		/* refused: both columns' extents at one place (review m4) */
		save("fuzz/corpus/fuzz_table/seed-v2-overlap", NULL, 0,
		     (const uint8_t *)o2, sizeof(o2) - 1);
		/* a per-copy view's table (FR-080) */
		save("fuzz/corpus/fuzz_table/seed-copy", NULL, 0,
		     (const uint8_t *)c2, sizeof(c2) - 1);
	}
	/* fuzz_overlay: a cache (byte 0 even) and a journal (byte 0 odd) */
	{
		static uint8_t c[1 + 0x20000 + 8192], j[1 + 64 * 1024];
		uint8_t g[16], lg[16], piece[4096];
		uint64_t sect = 8;
		int e;

		guid_fill(g, 40);
		for (e = 1; e <= 3; e++) {
			char name[64];

			c[0] = 0;
			bi_cache(c + 1, g, 8192, (uint16_t)e, 0x5A);
			snprintf(name, sizeof(name),
				 "fuzz/corpus/fuzz_overlay/seed-cache%d", e);
			save(name, c, 1, c + 1, sizeof(c) - 1);
		}
		/*
		 * a cache that never wrote a checkpoint (F-MAP-008, Q-015):
		 * both map copies zero, the page as sequence 1 in slot 0
		 */
		bi_cache(c + 1, g, 8192, 3, 0x5A);
		memset(c + 1 + 0x10000, 0, 0x50);
		memcpy(c + 1 + 0x2000, c + 1 + 0x3000, 0x1000);
		memset(c + 1 + 0x3000, 0, 0x1000);
		c[1 + 0x2028] = 1;
		{
			uint32_t crc = sspaces_crc32(0, c + 1 + 0x2000, 0x1000);

			for (e = 0; e < 4; e++)
				c[1 + 0x2024 + e] = (uint8_t)(crc >> (8 * e));
		}
		save("fuzz/corpus/fuzz_overlay/seed-cache-fresh", c, 1, c + 1,
		     sizeof(c) - 1);
		guid_fill(lg, 77);
		memset(piece, 0x3C, sizeof(piece));
		j[0] = 1;
		sect += bj_write(j + 1, sect, lg, 6, piece, 4096, 0, 0, 0);
		sect += bj_write(j + 1, sect, lg, 3, piece, 512, 0, 0, 0);
		sect += bj_write(j + 1, sect, lg, 6, piece, 4096, 1, 0, 0);
		bj_control(j + 1, 0, lg, 1, 120, 8, sect);
		bj_control(j + 1, 120, lg, 2, 120, 8, sect);
		save("fuzz/corpus/fuzz_overlay/seed-journal", j, 1, j + 1,
		     sizeof(j) - 1);
	}
	return 0;
}
