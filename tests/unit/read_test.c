// SPDX-License-Identifier: GPL-2.0-only
/*
 * read_test.c - the read path (spec 002 phase 1) on synthetic pools in
 * sparse files (the data area starts 512 MiB into a member): simple and
 * mirror placement against a reference layout written here from F-MAP-003
 * and F-MAP-004, copies that differ, a missing member, a thin space's gap,
 * and the refusals.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "build.h"
#include "sspaces.h"
#include "sspaces_core.h"
#include "test.h"

#define UNIT		(256ULL << 20)
#define DATA_AREA	(512ULL << 20)
#define IL		(256 * 1024)
#define TEST_BYTES	(4 * IL * 4)	/* the part of each space tested */

static uint8_t pool_g[16], drv[8][16], sg[4][16];
static char dir[256];
static char path[8][300];

/* the reference content of virtual byte @x */
static uint8_t ref(uint64_t x)
{
	return (uint8_t)(x * 7 + (x >> 12) * 13 + 1);
}

static void put_record(struct img *im, uint8_t t, uint8_t v, struct body *b)
{
	bi_record(im, t, v, b);
}

/*
 * write member @i: metadata from the records of @layout, and the data of
 * its extents from the reference (simple and mirror placement)
 */
struct layout {
	struct sp17 sp;
	int n_drives;
	int n_ext;
	struct { uint64_t vunit, col, copy; int drive; uint64_t dunit; } e[8];
	int cache;		/* add a write-back cache space (id 101) */
	int journal;		/* a parity journal (kind 3) instead */
	int ncol;		/* column records in space 100's store */
	int cols[4];		/* their columns (group 0, copy 0) */
};

#define CACHE_DUNIT	2	/* the cache's extents, on members 0 and 1 */
#define K1_DUNIT	5	/* the kind 1 space's extent on every member */
#define DRT_DUNIT	4	/* a mirror's dirty region table, members 0, 1 */

static uint32_t drt_entries;	/* entries in the table (0: copies in step) */
static int drt_only = -1;	/* >= 0: the entries on this member's copy only */

static void write_member(const struct layout *L, int i, uint64_t seq)
{
	struct body b = { .n = 0 };
	struct img im;
	char name[16];
	uint8_t *piece = malloc(IL);
	int fd, k, d;

	bi_init(&im, 64 * 1024, 0);
	bi_drive_hdr(&im, 3, pool_g, drv[i], 1);
	bi_store_hdr(&im, pool_g, seq);
	bb_pool16(&b, pool_g, "examplepool");
	put_record(&im, 1, 16, &b);
	for (d = 0; d < L->n_drives; d++) {
		snprintf(name, sizeof(name), "disk-%d", d);
		bb_drive8(&b, 10 + d, drv[d], name);
		put_record(&im, 2, 8, &b);
	}
	bb_space17(&b, &L->sp);
	put_record(&im, 3, 17, &b);
	for (k = 0; k < L->n_ext; k++) {
		bb_extent6(&b, L->sp.id, L->e[k].vunit, L->e[k].col,
			   L->e[k].copy, 10 + L->e[k].drive, L->e[k].dunit);
		put_record(&im, 4, 6, &b);
	}
	{
		/* the kind 1 space: one copy per member, the stores (F-DB-012) */
		struct sp17 k1 = {
			.id = 102, .guid = sg[2], .name = "", .kind = 1,
			.size = UNIT, .col_extent = UNIT, .resiliency = 2,
			.redundancy = (uint64_t)L->n_drives - 1,
			.copies = (uint64_t)L->n_drives, .columns = 1,
			.il_log2 = 24, .store = 0xFFFFFFFF,
		};

		bb_space17(&b, &k1);
		put_record(&im, 3, 17, &b);
		for (k = 0; k < L->n_drives; k++) {
			bb_extent6(&b, 102, 0, 0, (uint64_t)k, 10 + k,
				   K1_DUNIT);
			put_record(&im, 4, 6, &b);
		}
	}
	if (L->sp.resiliency == 2) {
		/* the mirror's dirty region table (F-MAP-004), kind 6 */
		struct sp17 t = {
			.id = 103, .guid = sg[3], .name = "", .kind = 6,
			.size = UNIT, .col_extent = UNIT, .resiliency = 2,
			.redundancy = 1, .copies = 2, .columns = 1,
			.il_log2 = 18, .parent = 100, .store = 2,
		};

		bb_space17(&b, &t);
		put_record(&im, 3, 17, &b);
		for (k = 0; k < 2; k++) {
			bb_extent6(&b, 103, 0, 0, (uint64_t)k, 10 + k,
				   DRT_DUNIT);
			put_record(&im, 4, 6, &b);
		}
	}
	if (L->cache) {
		struct sp17 c = {
			.id = 101, .guid = sg[1], .name = "",
			.kind = L->journal ? 3 : 11,
			.size = UNIT, .col_extent = UNIT, .resiliency = 2,
			.redundancy = 1, .copies = 2, .columns = 1,
			.il_log2 = 18, .parent = 100, .store = 1,
		};

		bb_space17(&b, &c);
		put_record(&im, 3, 17, &b);
		for (k = 0; k < 2; k++) {
			bb_extent6(&b, 101, 0, 0, (uint64_t)k, 10 + k,
				   CACHE_DUNIT);
			put_record(&im, 4, 6, &b);
		}
	}
	fd = open(path[i], O_RDWR | O_CREAT | O_TRUNC, 0600);
	CHECK(fd >= 0);
	CHECK(pwrite(fd, im.buf, im.size, 0) == (ssize_t)im.size);
	/* the data of the tested rows (F-MAP-003): the first rows, the last */
	for (k = 0; k < L->n_ext; k++) {
		uint64_t last = L->sp.col_extent / IL - 1;
		uint64_t first_rows = TEST_BYTES / (L->sp.columns * IL);
		uint64_t row, x0, x;

		/* parity pools: write_parity() writes rows with their parity */
		if (L->e[k].drive != i || L->sp.resiliency == 3)
			continue;
		for (row = 0; row <= last; row++) {
			if (row >= first_rows && row != last)
				continue;
			x0 = L->e[k].vunit * UNIT +
			     (row * L->sp.columns + L->e[k].col) * IL;
			for (x = 0; x < IL; x++)
				piece[x] = ref(x0 + x);
			CHECK(pwrite(fd, piece, IL, (off_t)(DATA_AREA +
				     L->e[k].dunit * UNIT + row * IL)) == IL);
		}
	}
	/* the dirty region table, at the start and 8 KiB before the end */
	if (L->sp.resiliency == 2 && i < 2) {
		uint8_t t[0x18 + 8];
		uint64_t at[2] = { 0, UNIT - 8192 };
		int c;

		uint32_t n = drt_only < 0 || drt_only == i ? drt_entries : 0;

		memset(t, 0, sizeof(t));
		memcpy(t, "SPACEDRT", 8);
		t[0x10] = (uint8_t)n;
		if (n)
			t[0x18] = 7;	/* region 7 */
		{
			uint32_t crc = sspaces_crc32(0, t, 0x18 + 8 * n);

			t[0x14] = (uint8_t)crc;
			t[0x15] = (uint8_t)(crc >> 8);
			t[0x16] = (uint8_t)(crc >> 16);
			t[0x17] = (uint8_t)(crc >> 24);
		}
		for (c = 0; c < 2; c++)
			CHECK(pwrite(fd, t, sizeof(t), (off_t)(DATA_AREA +
				     DRT_DUNIT * UNIT + at[c])) ==
			      (ssize_t)sizeof(t));
	}
	/* the stores of space 100 (0), the cache (1) and the table (2) */
	{
		uint8_t *st = malloc(4U << 20);

		bi_space_store(st, sg[0], 2, (const uint8_t *)drv,
			       L->n_drives, L->cols, L->ncol);
		CHECK(pwrite(fd, st, 4U << 20, (off_t)(DATA_AREA +
			     K1_DUNIT * UNIT)) == (4 << 20));
		bi_space_store(st, sg[1], 2, (const uint8_t *)drv,
			       L->n_drives, NULL, 0);
		CHECK(pwrite(fd, st, 4U << 20, (off_t)(DATA_AREA +
			     K1_DUNIT * UNIT + (4U << 20))) == (4 << 20));
		/* the dirty region table space's store, index 2 */
		bi_space_store(st, sg[3], 2, (const uint8_t *)drv,
			       L->n_drives, NULL, 0);
		CHECK(pwrite(fd, st, 4U << 20, (off_t)(DATA_AREA +
			     K1_DUNIT * UNIT + (8U << 20))) == (4 << 20));
		free(st);
	}
	/* a whole member: 2 GiB, sparse */
	CHECK(ftruncate(fd, (off_t)(2048ULL << 20)) == 0);
	close(fd);
	bi_free(&im);
	free(piece);
}

static struct sspaces_set *scan(int n, const int *which)
{
	char *own[8] = { NULL };
	const char *p[8] = { NULL };
	struct sspaces_set *s;
	struct sspaces_err err;
	int i;

	/* the set keeps its own copies: the caller's strings may go (L19) */
	for (i = 0; i < n; i++) {
		own[i] = strdup(path[which[i]]);
		p[i] = own[i];
	}
	s = sspaces_scan(p, (unsigned int)n, &err);
	for (i = 0; i < n; i++) {
		memset(own[i], 'X', strlen(own[i]));
		free(own[i]);
	}
	return s;
}

static int open_user(struct sspaces_set *s, struct sspaces_reader **r,
		     struct sspaces_err *err)
{
	*r = NULL;
	int ret;

	if (!s || s->n_pools != 1 || s->pools[0].error.code)
		return -1;
	ret = sspaces_space_open(s, 0, 0, 0, r, err);
	if (ret && getenv("READ_TEST_VERBOSE"))
		fprintf(stderr, "     (%s)\n", err->msg);
	return ret;
}

/* read [off, off + len) and compare with the reference */
static int read_ref(struct sspaces_reader *r, uint64_t off, size_t len)
{
	struct sspaces_err err;
	uint8_t *buf = malloc(len);
	size_t i;
	int ret = sspaces_read(r, off, buf, len, &err);

	for (i = 0; !ret && i < len; i++)
		if (buf[i] != ref(off + i))
			ret = 1;
	free(buf);
	return ret;
}

static struct layout simple2(void)
{
	struct layout L = {
		.sp = { .id = 100, .guid = sg[0], .name = "space1", .kind = 2,
			.size = 4 * UNIT, .col_extent = UNIT,
			.resiliency = 1, .copies = 1, .columns = 2,
			.il_log2 = 18 },
		.n_drives = 2, .n_ext = 4,
		.e = { { 0, 0, 0, 0, 1 }, { 0, 1, 0, 1, 1 },
		       { 2, 0, 0, 1, 2 }, { 2, 1, 0, 0, 2 } },
	};
	return L;
}

static void test_simple(void)
{
	struct layout L = simple2();
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct sspaces_set *s;
	uint8_t b[16];
	int both[] = { 0, 1 }, one[] = { 0 };

	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r) {
		CHECK(sspaces_reader_size(r) == 4 * UNIT);
		CHECK(!read_ref(r, 0, TEST_BYTES));
		CHECK(!read_ref(r, 3, 100));			/* odd ranges */
		CHECK(!read_ref(r, IL - 5, 10));		/* across pieces */
		CHECK(!read_ref(r, 2 * UNIT, TEST_BYTES));	/* group 2 */
		CHECK(!read_ref(r, 2 * UNIT - 7, 14));		/* across groups */
		CHECK(sspaces_read(r, 4 * UNIT - 8, b, 16, &err) == -EINVAL);
		CHECK(sspaces_read(r, 4 * UNIT, b, 0, &err) == 0);
	}
	sspaces_space_close(r);
	sspaces_free(s);

	/* a column's member missing: a simple space cannot be read */
	s = scan(1, one);
	CHECK(open_user(s, &r, &err) == -EIO);
	sspaces_free(s);
}

/*
 * review L19: a device keeps its own copy of its path; after the caller's
 * strings are overwritten and freed, an error still names the path.
 * Member 1 is cut short after the scan: its copy of the space's store
 * then reads end of file when the space is opened, and that error names
 * the member's device.
 */
static void test_freed_paths(void)
{
	struct layout L = simple2();
	struct sspaces_reader *r = NULL;
	struct sspaces_err err;
	struct sspaces_set *s;
	char *q[2];
	int i;

	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	for (i = 0; i < 2; i++)
		q[i] = strdup(path[i]);
	s = sspaces_scan((const char *const *)q, 2, &err);
	for (i = 0; i < 2; i++) {
		memset(q[i], 'X', strlen(q[i]));
		free(q[i]);
	}
	CHECK(s && s->n_pools == 1);
	CHECK(truncate(path[1], (off_t)DATA_AREA) == 0);
	CHECK(open_user(s, &r, &err) < 0);
	CHECK(strstr(err.msg, "end of file") && strstr(err.msg, path[1]));
	sspaces_space_close(r);
	sspaces_free(s);
}

/* Review S11: the table's argument count, and the kernel's limit */
static void test_table_args(void)
{
	struct layout L = simple2();
	struct ssc_space sp = { 0 };
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct sspaces_set *s;
	int both[] = { 0, 1 };
	char *table = NULL, *t;
	u64 n = 0;

	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r && !sspaces_table(r, &table, &err)) {
		/* every word, "0 <sectors> sspaces" included */
		for (t = strtok(table, " "); t; t = strtok(NULL, " "))
			n++;
		/* 10 fixed, 2 members, 1 + 4 x 6 extents, 3 counts/tails */
		CHECK(n - 3 == 40);
	}
	free(table);
	sspaces_space_close(r);
	sspaces_free(s);

	/*
	 * review L27: a member path with a space or a backslash: no table;
	 * nor with byte 0xA0, white space to the kernel's isspace(), here
	 * inside the UTF-8 "a with grave" (C3 A0). The paths given to the
	 * scan are freed (overwritten first) before the table is asked for:
	 * the refusal still names the path (the members' own copies)
	 */
	{
		char link[320];
		const char *const names[] = { " x", "x\\y", "x\ty",
					      "x\xC3\xA0y" };
		int k;

		for (k = 0; k < 4; k++) {
			char *q[2];

			snprintf(link, sizeof(link), "%s%s", path[1], names[k]);
			unlink(link);
			CHECK(!symlink(path[1], link));
			q[0] = strdup(path[0]);
			q[1] = strdup(link);
			s = sspaces_scan((const char *const *)q, 2, &err);
			memset(q[0], 'X', strlen(q[0]));
			memset(q[1], 'X', strlen(q[1]));
			free(q[0]);
			free(q[1]);
			table = NULL;
			CHECK(!open_user(s, &r, &err));
			if (r) {
				CHECK(sspaces_table(r, &table, &err) == -EINVAL);
				CHECK(!table);
				CHECK(strstr(err.msg, link));
				sspaces_space_close(r);
			}
			sspaces_free(s);
			unlink(link);
		}
	}

	sp.n_members = 2;	/* the same layout through the formula */
	sp.n_ext = 4;
	CHECK(ssc_table_args(&sp) == 40);
	sp.n_members = 3;
	sp.n_ext = 87000;
	CHECK(ssc_table_args(&sp) <= SSC_TABLE_MAX_ARGS);
	sp.n_ext = 88000;
	CHECK(ssc_table_args(&sp) > SSC_TABLE_MAX_ARGS);
}

/*
 * Review S4 (copies per column), S3 (a huge thin space validated without
 * a loop per group) through the real ssc_validate()
 */
static void test_validate_copies(void)
{
	struct ssc_extent three[] = {
		{ 0, 0, 0, 0, 0, 0 }, { 0, 0, 1, 1, 0, 0 },
		{ 0, 0, 2, 1, 0, 0 }, { 0, 1, 0, 1, 0, 0 },
	};
	struct ssc_extent short_mirror[] = {
		{ 0, 0, 0, 0, 0, 0 }, { 0, 0, 1, 1, 0, 0 },
		{ 0, 1, 0, 1, 0, 0 },		/* column 1: copy 0 only */
	};
	struct ssc_extent midrepair[] = {
		{ 0, 0, 0, 0, 0, 0 }, { 0, 0, 1, 1, 0, 0 },
		{ 0, 0, 2, 0, 0, 0 }, { 0, 1, 0, 1, 0, 0 },
		{ 0, 1, 1, 0, 0, 0 },
	};
	struct ssc_extent toomany[] = {
		{ 0, 0, 0, 0, 0, 0 }, { 0, 0, 1, 1, 0, 0 },
		{ 0, 0, 2, 0, 0, 0 }, { 0, 0, 3, 1, 0, 0 },
		{ 0, 0, 4, 0, 0, 0 }, { 0, 1, 0, 1, 0, 0 },
		{ 0, 1, 1, 0, 0, 0 },
	};
	struct ssc_extent gaps[] = {		/* F-MAP-012: after a repair */
		{ 0, 0, 1, 0, 0, 0 }, { 0, 0, 2, 1, 0, 0 },
		{ 0, 1, 0, 1, 0, 0 }, { 0, 1, 2, 0, 0, 0 },
	};
	struct ssc_space sp = {
		.res = SSC_SIMPLE, .columns = 2, .redundancy = 0,
		.copies = 1, .interleave = 1 << 18,
		.group_bytes = 2ULL * (256 << 20), .size = 2ULL * (256 << 20),
		.n_members = 2, .n_ext = 4, .ext = three,
	};
	struct timespec t0, t1;
	char err[128];

	CHECK(ssc_validate(&sp, err, sizeof(err)) == -EINVAL);

	sp.res = SSC_MIRROR;
	sp.copies = 2;
	sp.redundancy = 1;
	sp.n_ext = 3;
	sp.ext = short_mirror;
	CHECK(ssc_validate(&sp, err, sizeof(err)) == -EINVAL);
	sp.n_ext = 4;
	sp.ext = gaps;
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	/* F-MAP-011, POOL-030: a repair caught halfway (3 of 2); 5 is too many */
	sp.n_ext = 5;
	sp.ext = midrepair;
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	sp.n_ext = 7;
	sp.ext = toomany;
	CHECK(ssc_validate(&sp, err, sizeof(err)) == -EINVAL);

	/* thin, 2^60 bytes, no extents: valid, and fast */
	sp.res = SSC_SIMPLE;
	sp.copies = 1;
	sp.redundancy = 0;
	sp.thin = 1;
	sp.size = 1ULL << 60;
	sp.n_ext = 0;
	sp.ext = NULL;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK((t1.tv_sec - t0.tv_sec) * 1000000000L +
	      (t1.tv_nsec - t0.tv_nsec) < 500000000L);
}

/*
 * A repair caught halfway (F-MAP-011, POOL-030): a two-way mirror whose
 * column lists three copies. All three are read and compared: equal
 * copies read the reference; when the extra copy differs, that piece is
 * an I/O error, never other data
 */
static void test_mirror_midrepair(void)
{
	struct layout L = {
		.sp = { .id = 100, .guid = sg[0], .name = "space1", .kind = 2,
			.size = UNIT, .col_extent = UNIT, .resiliency = 2,
			.redundancy = 1, .copies = 2, .columns = 1,
			.il_log2 = 18 },
		.n_drives = 2, .n_ext = 3,
		.e = { { 0, 0, 0, 0, 1 }, { 0, 0, 1, 1, 3 },
		       { 0, 0, 2, 0, 3 } },
	};
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct sspaces_set *s;
	int both[] = { 0, 1 };
	uint8_t x = 0x55, b[32];
	int fd;

	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r)
		CHECK(!read_ref(r, 0, TEST_BYTES));
	sspaces_space_close(r);
	sspaces_free(s);

	/* the extra copy (copy 2, member 0, unit 3) differs in one byte */
	fd = open(path[0], O_RDWR);
	CHECK(pwrite(fd, &x, 1, (off_t)(DATA_AREA + 3 * UNIT + IL + 9)) == 1);
	close(fd);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r) {
		CHECK(!read_ref(r, 0, IL));
		CHECK(sspaces_read(r, IL, b, 32, &err) == -EIO);
		CHECK(!read_ref(r, 2 * IL, IL));
	}
	sspaces_space_close(r);
	sspaces_free(s);
}

static void test_mirror(void)
{
	struct layout L = {
		.sp = { .id = 100, .guid = sg[0], .name = "space1", .kind = 2,
			.size = UNIT, .col_extent = UNIT, .resiliency = 2,
			.redundancy = 1, .copies = 2, .columns = 1,
			.il_log2 = 18 },
		.n_drives = 2, .n_ext = 2,
		.e = { { 0, 0, 0, 0, 1 }, { 0, 0, 1, 1, 3 } },
	};
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct sspaces_set *s;
	int both[] = { 0, 1 }, one[] = { 1 };
	uint8_t x = 0x55;
	int fd;

	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r)
		CHECK(!read_ref(r, 0, TEST_BYTES));
	sspaces_space_close(r);
	sspaces_free(s);

	/* dirty regions in the table: the copies may differ, refused */
	drt_entries = 1;
	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(open_user(s, &r, &err) == -EOPNOTSUPP);
	sspaces_free(s);
	/*
	 * after a power cut the table's copies may differ (F-MAP-004): copy
	 * 1 marks group 7, copy 0 is clean; still refused for reading (its
	 * copies may differ); sspaces-check: test_check_drt
	 */
	drt_only = 1;
	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(open_user(s, &r, &err) == -EOPNOTSUPP &&
	      strstr(err.msg, "dirty regions"));
	sspaces_free(s);
	drt_only = -1;
	drt_entries = 0;
	write_member(&L, 0, 5);
	write_member(&L, 1, 5);

	/* one copy missing: read from the other (it holds a database copy) */
	s = scan(1, one);
	CHECK(!open_user(s, &r, &err));
	if (r)
		CHECK(!read_ref(r, 0, TEST_BYTES));
	sspaces_space_close(r);
	sspaces_free(s);

	/* the copies differ in one byte: that piece is EIO, others read */
	fd = open(path[1], O_RDWR);
	CHECK(pwrite(fd, &x, 1, (off_t)(DATA_AREA + 3 * UNIT + IL + 9)) == 1);
	close(fd);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r) {
		uint8_t b[32];

		CHECK(!read_ref(r, 0, IL));
		CHECK(sspaces_read(r, IL, b, 32, &err) == -EIO);
		CHECK(!read_ref(r, 2 * IL, IL));
	}
	sspaces_space_close(r);
	/*
	 * a per-copy view (spec 002 clarification 3): copy 0 reads the
	 * reference, copy 1 its own byte, neither compares (no EIO)
	 */
	{
		struct sspaces_open_opts o0 = { 0, 0 }, o1 = { 0, 1 };
		struct sspaces_open_opts o2 = { 0, 2 };
		uint8_t b[32];

		CHECK(!sspaces_space_open2(s, 0, 0, &o0, &r, &err));
		if (r)
			CHECK(!read_ref(r, 0, 3 * IL));
		sspaces_space_close(r);
		CHECK(!sspaces_space_open2(s, 0, 0, &o1, &r, &err));
		if (r) {
			CHECK(!sspaces_read(r, IL, b, 32, &err));
			CHECK(b[9] == x && b[8] == ref(IL + 8));
		}
		sspaces_space_close(r);
		CHECK(sspaces_space_open2(s, 0, 0, &o2, &r, &err) == -EINVAL);
	}
	sspaces_free(s);
}

/*
 * F-MAP-012: two groups on the same two drives, with copy numbers
 * {0, 2} and {1, 2}. Selecting a copy can leave a gap even when both
 * drives are present and both groups have two readable extents.
 */
static void test_mirror_copy_gaps(void)
{
	struct layout L = {
		.sp = { .id = 100, .guid = sg[0], .name = "space1", .kind = 2,
			.size = 2 * UNIT, .col_extent = UNIT, .resiliency = 2,
			.redundancy = 1, .copies = 2, .columns = 1,
			.il_log2 = 18 },
		.n_drives = 2, .n_ext = 4,
		.e = { { 0, 0, 0, 0, 1 }, { 0, 0, 2, 1, 1 },
		       { 1, 0, 1, 0, 3 }, { 1, 0, 2, 1, 3 } },
	};
	struct sspaces_open_opts opts = { 0, 0 };
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct sspaces_set *s;
	int both[] = { 0, 1 };

	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r)
		CHECK(!read_ref(r, UNIT - 16, 32));
	sspaces_space_close(r);

	for (opts.copy = 0; opts.copy <= 2; opts.copy++) {
		r = NULL;
		CHECK(!sspaces_space_open2(s, 0, 0, &opts, &r, &err));
		if (!r)
			continue;
		CHECK(read_ref(r, 0, 32) == (opts.copy == 1 ? -EIO : 0));
		CHECK(read_ref(r, UNIT, 32) == (opts.copy == 0 ? -EIO : 0));
		sspaces_space_close(r);
	}
	sspaces_free(s);
}

static void test_thin(void)
{
	struct layout L = simple2();
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct sspaces_set *s;
	int both[] = { 0, 1 };
	uint8_t b[16];

	/* thin, group 2 never written: zeros there (F-MAP-002), group 0 reads */
	L.sp.thin = 1;
	L.n_ext = 2;
	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	s = scan(2, both);
	CHECK(!open_user(s, &r, &err));
	if (r) {
		CHECK(!read_ref(r, 0, TEST_BYTES));
		memset(b, 0x77, sizeof(b));
		CHECK(sspaces_read(r, 2 * UNIT, b, 16, &err) == 0);
		CHECK(b[0] == 0 && b[15] == 0);
	}
	sspaces_space_close(r);
	sspaces_free(s);
}

/* --- parity (F-MAP-005, F-MAP-011, F-MAP-013), written independently --- */

#define PIL	4096		/* parity tests: 4 KiB interleave */
#define PROWS	8		/* rows written and tested per extent */

static uint8_t t_mul(uint8_t a, uint8_t b)	/* GF(16), x^4 + x + 1 */
{
	uint8_t r = 0;
	int i;

	for (i = 0; i < 4; i++) {
		if (b & (1 << i))
			r ^= a;
		a = (uint8_t)(a << 1);
		if (a & 0x10)
			a ^= 0x13;
	}
	return r & 0xF;
}

static uint8_t t_sym(const uint8_t *c, unsigned int t)
{
	uint8_t s = 0;
	int b;

	for (b = 0; b < 4; b++)
		s |= (uint8_t)(((c[b * 128 + t / 8] >> (t % 8)) & 1) << b);
	return s;
}

static void t_put(uint8_t *c, unsigned int t, uint8_t s)
{
	int b;

	for (b = 0; b < 4; b++)
		if (s & (1 << b))
			c[b * 128 + t / 8] |= (uint8_t)(1 << (t % 8));
}

/* a second pattern: what the columns hold where the cache is newer */
static uint8_t alt(uint64_t x)
{
	return (uint8_t)(ref(x) ^ 0xA5);
}

static void put_le(uint8_t *p, uint64_t v, int n)
{
	int i;

	for (i = 0; i < n; i++)
		p[i] = (uint8_t)(v >> (8 * i));
}

/* the space GUID with its first three fields little-endian (F-MAP-008) */
static void guid_le(uint8_t *d, const uint8_t *g)
{
	static const int o[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12,
				   13, 14, 15 };
	int i;

	for (i = 0; i < 16; i++)
		d[i] = g[o[i]];
}

/*
 * the write-back cache of the parity space (F-MAP-008), written into the
 * cache space's two copies: a checkpoint without entries and one type 0
 * log page caching line 0 (virtual row 0) in full with encoding @enc; the
 * line holds the reference data
 */
static uint64_t cache_ck_seq = 3;	/* the checkpoint's own sequence */

static void write_cache(int k, uint16_t enc)
{
	uint64_t line = (uint64_t)k * PIL;
	uint8_t *c = calloc(1, 0x20000 + line);
	uint64_t x;
	int m;

	memcpy(c, "SPCACHE", 8);
	guid_le(c + 8, sg[0]);
	put_le(c + 0x18, 1, 4);
	put_le(c + 0x1C, 0x60, 4);
	put_le(c + 0x28, 1, 8);
	put_le(c + 0x30, 0x2000, 8);	/* log pages */
	put_le(c + 0x38, 0x1000, 4);
	put_le(c + 0x3C, 4, 4);
	put_le(c + 0x40, 0x10000, 8);	/* map copies */
	put_le(c + 0x48, 0x1000, 4);
	put_le(c + 0x4C, 2, 4);
	put_le(c + 0x50, 0x20000, 8);	/* line data */
	put_le(c + 0x58, line, 4);
	put_le(c + 0x5C, 16, 4);
	/* checkpoint copy 0: sequence 3, last log sequence 7, no entries */
	memcpy(c + 0x10000, "SPCHECK", 8);
	guid_le(c + 0x10008, sg[0]);
	put_le(c + 0x10018, 1, 4);
	put_le(c + 0x1001C, 0x50, 4);
	put_le(c + 0x10028, cache_ck_seq, 8);
	put_le(c + 0x10038, 7, 8);
	put_le(c + 0x10040, 0x50, 8);
	/* log page 1: type 0, sequence 8, one entry for line 0 */
	memcpy(c + 0x3000, "SPSLOT", 6);
	guid_le(c + 0x3008, sg[0]);
	put_le(c + 0x3018, 1, 4);
	put_le(c + 0x301C, 0x1000, 4);
	put_le(c + 0x3028, 8, 8);
	put_le(c + 0x3030, 1, 8);
	put_le(c + 0x3038, 0, 8);		/* virtual offset 0 */
	put_le(c + 0x3040, 0, 4);		/* line 0 */
	put_le(c + 0x3044, enc, 2);
	if (enc == 2) {			/* one run: every sector cached */
		put_le(c + 0x3046, 2, 2);
		put_le(c + 0x3048, 0x8000 | (line / 512), 2);
	} else if (enc == 1) {		/* a plain bitmap, all set */
		put_le(c + 0x3046, (uint16_t)(line / 512 / 8), 2);
		memset(c + 0x3048, 0xFF, line / 512 / 8);
	}
	for (x = 0; x < line; x++)
		c[0x20000 + x] = ref(x);
	/* a one-column mirror: cache byte x is extent byte x, both copies */
	for (m = 0; m < 2; m++) {
		int fd = open(path[m], O_RDWR);

		CHECK(pwrite(fd, c, 0x20000 + line, (off_t)(DATA_AREA +
			     CACHE_DUNIT * UNIT)) == (ssize_t)(0x20000 + line));
		close(fd);
	}
	free(c);
}

/*
 * a write-back cache that has never written a checkpoint (F-MAP-008,
 * Q-015): both map copies zero, log pages from sequence 1 in slots 0 on.
 * Page 1 is of type 1 (a new state; its constant body is no line entry,
 * so it fails as one: never applied); page 2 caches row 0 in line 5,
 * page 3 drops it, page 4 caches row 0 in line 0 (the reference data;
 * the columns hold older data), page 5 gives line 5 to row 1 (allowed
 * only after the drop). Replayed in sequence order over an empty map,
 * row 0 reads from line 0. FRESH_T1LATE adds a second type 1 page (not
 * seen, but skipped wherever it is: F-MAP-008, "the log of a cache without
 * a checkpoint" (3)); the other variants break one stated rule each.
 */
enum fresh_variant {
	FRESH_NONE,
	FRESH_OK,
	FRESH_GAP,		/* page 3 missing: sequences 1, 2, 4, 5 */
	FRESH_CRC,		/* one byte of page 5 changed, CRC kept */
	FRESH_NOLOG,		/* zero map copies and no log page */
	FRESH_FROM2,		/* the log starts at sequence 2 */
	FRESH_MAPJUNK,		/* map copy 1 not zero (no checkpoint either) */
	FRESH_TYPE,		/* page 1 has type 2 */
	FRESH_T1LATE,		/* a type 1 page as sequence 6, slot 5: read */
};

static enum fresh_variant cache_fresh;

static void fresh_page(uint8_t *p, uint64_t seq, uint32_t type,
		       uint64_t voff, uint32_t cline, int n)
{
	memcpy(p, "SPSLOT", 6);
	guid_le(p + 8, sg[0]);
	put_le(p + 0x18, 1, 4);
	put_le(p + 0x1C, 0x1000, 4);
	put_le(p + 0x20, type, 4);
	put_le(p + 0x28, seq, 8);
	put_le(p + 0x30, (uint64_t)n, 8);
	if (type == 1) {		/* the type 1 body: u32 8, u32 1 */
		put_le(p + 0x38, 8, 4);
		put_le(p + 0x3C, 1, 4);
	} else if (n) {			/* one entry, every sector cached */
		put_le(p + 0x38, voff, 8);
		put_le(p + 0x40, cline, 4);
		put_le(p + 0x44, 3, 2);
	}
	put_le(p + 0x24, sspaces_crc32(0, p, 0x1000), 4);
}

static void write_cache_fresh(int k, enum fresh_variant v)
{
	uint64_t line = (uint64_t)k * PIL, base = v == FRESH_FROM2;
	uint8_t *c = calloc(1, 0x20000 + 16 * line);
	uint64_t x;
	int m;

	memcpy(c, "SPCACHE", 8);
	guid_le(c + 8, sg[0]);
	put_le(c + 0x18, 1, 4);
	put_le(c + 0x1C, 0x60, 4);
	put_le(c + 0x28, 1, 8);
	put_le(c + 0x30, 0x2000, 8);	/* log pages: 8 slots */
	put_le(c + 0x38, 0x1000, 4);
	put_le(c + 0x3C, 8, 4);
	put_le(c + 0x40, 0x10000, 8);	/* map copies: both zero */
	put_le(c + 0x48, 0x1000, 4);
	put_le(c + 0x4C, 2, 4);
	put_le(c + 0x50, 0x20000, 8);	/* line data */
	put_le(c + 0x58, line, 4);
	put_le(c + 0x5C, 16, 4);
	if (v != FRESH_NOLOG) {
		fresh_page(c + 0x2000, base + 1, v == FRESH_TYPE ? 2 : 1, 0, 0,
			   1);
		fresh_page(c + 0x3000, base + 2, 0, 0, 5, 1);
		if (v != FRESH_GAP)
			fresh_page(c + 0x4000, base + 3, 0, 0, 0xFFFFFFFF, 1);
		fresh_page(c + 0x5000, base + 4, 0, 0, 0, 1);
		fresh_page(c + 0x6000, base + 5, 0, line, 5, 1);
		if (v == FRESH_T1LATE)
			fresh_page(c + 0x7000, base + 6, 1, 0, 0, 1);
	}
	if (v == FRESH_CRC)
		c[0x6000 + 0x800] ^= 1;
	if (v == FRESH_MAPJUNK)
		c[0x11000 + 0x100] = 1;
	/* line 0: row 0's reference data; line 5: row 1's */
	for (x = 0; x < line; x++) {
		c[0x20000 + x] = ref(x);
		c[0x20000 + 5 * line + x] = ref(line + x);
	}
	for (m = 0; m < 2; m++) {
		int fd = open(path[m], O_RDWR);

		CHECK(pwrite(fd, c, 0x20000 + 16 * line, (off_t)(DATA_AREA +
			     CACHE_DUNIT * UNIT)) ==
		      (ssize_t)(0x20000 + 16 * line));
		close(fd);
	}
	free(c);
}

/*
 * a parity pool of @n members (one column each, group 0 only): row r has
 * data pieces D_j = ref((r k + j) PIL + x), P their XOR, Q = sum c_j D_j
 * symbol by symbol; logical piece i of row r is in column (k r + i) mod n
 */
static int stale_col = -1;	/* a column record for this column, or -1 */
static int use_journal;		/* parity pools carry a journal, not a cache */

#define JLOG_SECT	128	/* log 1: 64 KiB; its second control copy */

/*
 * the parity journal (F-MAP-010) in the journal space's two copies: log 1
 * of 64 KiB; its current control entry (the second copy, sequence 2)
 * names the live range: one write per data piece of row 0 holding the
 * reference data (the columns hold older data), a kind 3 record between
 * them that carries nothing for the space; after the live range a write
 * of older data that must not be applied; the first control copy is
 * older and names a shorter range
 */
static void write_journal(int k)
{
	uint8_t *j = calloc(1, JLOG_SECT * 512), g[16], piece[PIL];
	uint64_t sect = 8, first = 8, mid = 0;
	uint32_t x;
	int i, m;

	guid_fill(g, 77);
	for (i = 0; i < k; i++) {
		for (x = 0; x < PIL; x++)
			piece[x] = ref((uint64_t)i * PIL + x);
		/* logical piece i of row 0 is in column i (k x 0 + i) */
		sect += bj_write(j, sect, g, 6, piece, PIL, (uint32_t)i, 0, 0);
		if (i == 0) {
			sect += bj_write(j, sect, g, 3, piece, 512, 0, 0, 0);
			mid = sect;
		}
	}
	for (x = 0; x < PIL; x++)
		piece[x] = alt(x);
	bj_write(j, sect, g, 6, piece, PIL, 0, 0, 0);	/* not live */
	bj_control(j, 0, g, 1, JLOG_SECT - 8, first, mid);
	bj_control(j, JLOG_SECT - 8, g, 2, JLOG_SECT - 8, first, sect);
	for (m = 0; m < 2; m++) {
		int fd = open(path[m], O_RDWR);

		CHECK(pwrite(fd, j, JLOG_SECT * 512, (off_t)(DATA_AREA +
			     CACHE_DUNIT * UNIT)) == JLOG_SECT * 512);
		close(fd);
	}
	free(j);
}

static void write_parity(int n, int m, const uint8_t *coef, uint16_t enc)
{
	int k = n - m, i, j, r;
	struct layout L = {
		.sp = { .id = 100, .guid = sg[0], .name = "space1", .kind = 2,
			.size = (uint64_t)k * UNIT, .col_extent = UNIT,
			.resiliency = 3, .redundancy = (uint64_t)m,
			.copies = 1, .columns = (uint64_t)n, .il_log2 = 12 },
		.n_drives = n, .n_ext = n, .cache = 1, .journal = use_journal,
		.ncol = stale_col >= 0, .cols = { stale_col },
	};
	uint8_t row[8][PIL];

	for (i = 0; i < n; i++) {
		L.e[i].vunit = 0;
		L.e[i].col = (uint64_t)i;
		L.e[i].copy = 0;
		L.e[i].drive = i;
		L.e[i].dunit = 1;
	}
	for (i = 0; i < n; i++)
		write_member(&L, i, 5);		/* metadata (no data) */
	for (r = 0; r < PROWS; r++) {
		unsigned int t, x;

		memset(row, 0, sizeof(row));
		/* row 0 is newer in the cache: the columns hold older data */
		for (j = 0; j < k; j++)
			for (x = 0; x < PIL; x++) {
				uint64_t v = (uint64_t)(r * k + j) * PIL + x;

				row[j][x] = r == 0 ? alt(v) : ref(v);
			}
		for (j = 0; j < k; j++)
			for (x = 0; x < PIL; x++)
				row[k][x] ^= row[j][x];
		for (x = 0; m == 2 && x < PIL; x += 512)
			for (t = 0; t < 1024; t++) {
				uint8_t q = 0;

				for (j = 0; j < k; j++)
					q ^= t_mul(coef[j], t_sym(row[j] + x, t));
				t_put(row[k + 1] + x, t, q);
			}
		for (i = 0; i < n; i++) {
			int col = (k * r + i) % n, fd = open(path[col], O_RDWR);

			CHECK(pwrite(fd, row[i], PIL, (off_t)(DATA_AREA + UNIT +
				     (uint64_t)r * PIL)) == PIL);
			close(fd);
		}
	}
	if (use_journal)
		write_journal(k);
	else if (cache_fresh)
		write_cache_fresh(k, cache_fresh);
	else
		write_cache(k, enc);
}

/* read the tested rows with the members in @mask */
static int read_parity(int n, unsigned int mask)
{
	struct sspaces_reader *r = NULL;
	struct sspaces_err err;
	struct sspaces_set *s;
	int which[8], cnt = 0, i, ret;

	for (i = 0; i < n; i++)
		if (mask & (1U << i))
			which[cnt++] = i;
	s = scan(cnt, which);
	ret = open_user(s, &r, &err);
	if (!ret)
		ret = read_ref(r, 0, (size_t)PROWS * (n - 1) * PIL / 2);
	sspaces_space_close(r);
	sspaces_free(s);
	return ret;
}

static void corrupt(int member, uint64_t row, unsigned int at)
{
	int fd = open(path[member], O_RDWR);
	uint8_t x;

	CHECK(pread(fd, &x, 1, (off_t)(DATA_AREA + UNIT + row * PIL + at)) ==
	      1);
	x ^= 0x10;
	CHECK(pwrite(fd, &x, 1, (off_t)(DATA_AREA + UNIT + row * PIL + at)) ==
	      1);
	close(fd);
}

static void test_single_parity(void)
{
	static const uint8_t none[1];
	int i;

	write_parity(3, 1, none, 3);
	CHECK(read_parity(3, 7) == 0);
	/*
	 * F-MAP-008 (Q-013): log pages are replayed after the checkpoint's
	 * own sequence (+0x28), not after its +0x38 (a page slot): with the
	 * checkpoint at 10, the page of sequence 8 is older and not applied,
	 * so row 0 reads the columns' older data
	 */
	cache_ck_seq = 10;
	write_parity(3, 1, none, 3);
	CHECK(read_parity(3, 7) != 0);
	cache_ck_seq = 3;
	write_parity(3, 1, none, 3);
	for (i = 0; i < 3; i++)			/* any one missing: XOR */
		CHECK(read_parity(3, 7 & ~(1U << i)) == 0);
	CHECK(read_parity(3, 1) == -EIO);	/* two missing */
	corrupt(1, 2, 100);			/* a healthy row must match P */
	CHECK(read_parity(3, 7) == -EIO);

	/*
	 * F-MAP-014: a column record marks column 1 not in step; its member
	 * is present but its stale data is never read, the column is rebuilt
	 */
	stale_col = 1;
	write_parity(3, 1, none, 3);
	corrupt(1, 2, 100);
	CHECK(read_parity(3, 7) == 0);
	CHECK(read_parity(3, 5) == 0);		/* the stale member not given */
	CHECK(read_parity(3, 3) == -EIO);	/* stale column + one missing */
	stale_col = -1;
}

/*
 * F-MAP-008, Q-015: a cache without a checkpoint is an empty map plus the
 * replay of every type 0 log page from sequence 1, not damage; a log that
 * is not that (a gap, a bad page CRC, no log, another start, a map copy
 * that is not zero, an unknown page type) is still refused
 */
static void test_cache_no_checkpoint(void)
{
	static const uint8_t none[1];
	static const enum fresh_variant bad[] = {
		FRESH_GAP, FRESH_CRC, FRESH_NOLOG, FRESH_FROM2, FRESH_MAPJUNK,
		FRESH_TYPE, FRESH_NONE
	};
	unsigned int i;

	cache_fresh = FRESH_OK;
	write_parity(3, 1, none, 3);
	CHECK(read_parity(3, 7) == 0);
	for (i = 0; i < 3; i++)			/* any one missing: XOR */
		CHECK(read_parity(3, 7 & ~(1U << i)) == 0);
	cache_fresh = FRESH_T1LATE;
	write_parity(3, 1, none, 3);
	CHECK(read_parity(3, 7) == 0);
	for (i = 0; bad[i] != FRESH_NONE; i++) {
		cache_fresh = bad[i];
		write_parity(3, 1, none, 3);
		CHECK(read_parity(3, 7) == -EINVAL);
	}
	cache_fresh = FRESH_NONE;
}

static void test_dual_parity(void)
{
	static const uint8_t c4[] = { 9, 1, 8, 2 };	/* F-MAP-013, k = 4 */
	static const uint8_t c2[] = { 1, 2 };		/* t = 1 for k = 2 */
	int a, b;

	/*
	 * any two members missing, except members 0 and 1 together: they hold
	 * both copies of the cache, whose newer writes are then lost (EIO)
	 */
	write_parity(4, 2, c2, 2);
	CHECK(read_parity(4, 0xF) == 0);
	for (a = 0; a < 4; a++)
		for (b = a + 1; b < 4; b++)
			CHECK(read_parity(4, 0xF & ~(1U << a) & ~(1U << b)) ==
			      (a == 0 && b == 1 ? -EIO : 0));

	write_parity(6, 2, c4, 1);
	CHECK(read_parity(6, 0x3F) == 0);
	for (a = 0; a < 6; a++) {
		CHECK(read_parity(6, 0x3F & ~(1U << a)) == 0);
		for (b = a + 1; b < 6; b++)
			CHECK(read_parity(6, 0x3F & ~(1U << a) & ~(1U << b)) ==
			      (a == 0 && b == 1 ? -EIO : 0));
	}
	CHECK(read_parity(6, 0x7) == -EIO);	/* three missing */
	corrupt(4, 3, 7);			/* a healthy row must match Q */
	CHECK(read_parity(6, 0x3F) == -EIO);
}

/* --- the checker (spec 004) --- */

struct found {
	int n[4];
	uint64_t err_off, err_len;
	int col_records;
	int drt_differ, drt_groups;
};

static void on_find(const struct sspaces_finding *f, void *ctx)
{
	struct found *x = ctx;

	if (getenv("READ_TEST_VERBOSE"))
		fprintf(stderr, "     finding %d: %s\n", f->severity, f->msg);
	x->n[f->severity]++;
	if (f->severity == SSPACES_ERROR && !x->err_len) {
		x->err_off = f->off;
		x->err_len = f->len;
	}
	if (strstr(f->msg, "column record"))
		x->col_records++;
	x->drt_differ += !!strstr(f->msg, "copies of the dirty region table differ");
	x->drt_groups += !!strstr(f->msg, "marked groups 7");
}

static int check_members(int n, unsigned int mask, unsigned int sample,
			 struct found *x)
{
	struct sspaces_check_opts o = { sample, NULL };
	struct sspaces_set *s;
	int which[8], cnt = 0, i, rc;

	memset(x, 0, sizeof(*x));
	for (i = 0; i < n; i++)
		if (mask & (1U << i))
			which[cnt++] = i;
	s = scan(cnt, which);
	if (!s)
		return -1;
	rc = sspaces_check(s, &o, on_find, x);
	sspaces_free(s);
	return rc;
}

static void test_check(void)
{
	static const uint8_t none[1];
	struct found x;

	/* a clean single parity pool: consistent, nothing reported */
	write_parity(3, 1, none, 3);
	CHECK(check_members(3, 7, 1, &x) == 0);
	CHECK(x.n[SSPACES_WARNING] == 0 && x.n[SSPACES_ERROR] == 0 &&
	      x.n[SSPACES_UNCHECKED] == 0);

	/* one byte of row 2 changed on member 1: an error over that row */
	corrupt(1, 2, 100);
	CHECK(check_members(3, 7, 1, &x) == 4);
	CHECK(x.n[SSPACES_ERROR] == 1);
	CHECK(x.err_off == 2 * 2 * PIL && x.err_len == 2 * PIL);
	/* sampled: one row in 1000; row 2 is not looked at, row 0 is */
	CHECK(check_members(3, 7, 1000, &x) == 0);
	corrupt(0, 0, 9);
	CHECK(check_members(3, 7, 1000, &x) == 4 && x.err_off == 0);

	/* a missing member: a warning (degraded), no error */
	write_parity(3, 1, none, 3);
	CHECK(check_members(3, 5, 1, &x) == 4);
	CHECK(x.n[SSPACES_WARNING] >= 1 && x.n[SSPACES_ERROR] == 0);

	/* a column record: reported, and its stale data is not an error */
	stale_col = 1;
	write_parity(3, 1, none, 3);
	corrupt(1, 2, 100);
	CHECK(check_members(3, 7, 1, &x) == 4);
	CHECK(x.col_records == 1 && x.n[SSPACES_ERROR] == 0);
	stale_col = -1;
}

/*
 * 1.0.3: the dirty region table's copies differ after a power cut
 * (F-MAP-004): each copy checked on its own, the difference a note with
 * the marked groups, not damage; a slot that fails its CRC is a warning
 */
static void test_check_drt(void)
{
	struct layout L = {
		.sp = { .id = 100, .guid = sg[0], .name = "space1", .kind = 2,
			.size = UNIT, .col_extent = UNIT, .resiliency = 2,
			.redundancy = 1, .copies = 2, .columns = 1,
			.il_log2 = 18 },
		.n_drives = 2, .n_ext = 2,
		.e = { { 0, 0, 0, 0, 1 }, { 0, 0, 1, 1, 3 } },
	};
	struct found x;
	uint8_t bad = 0xee;
	int fd;

	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	CHECK(check_members(2, 3, 1, &x) == 0 && !x.drt_differ);
	drt_entries = 1;
	drt_only = 1;
	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	CHECK(check_members(2, 3, 1, &x) == 4);
	CHECK(x.n[SSPACES_ERROR] == 0 && x.n[SSPACES_UNCHECKED] == 0 &&
	      x.drt_differ == 1 && x.drt_groups == 1);
	/* slot A of copy 0 damaged (its CRC field): a warning, no error */
	fd = open(path[0], O_RDWR);
	CHECK(fd >= 0 && pwrite(fd, &bad, 1, (off_t)(DATA_AREA +
	      DRT_DUNIT * UNIT + 0x14)) == 1);
	close(fd);
	CHECK(check_members(2, 3, 1, &x) == 4);
	CHECK(x.n[SSPACES_ERROR] == 0 && x.n[SSPACES_UNCHECKED] == 0 &&
	      x.n[SSPACES_WARNING] >= 1);
	drt_only = -1;
	drt_entries = 0;
}

/*
 * Review S2: sspaces-check on a thin space of 64 GiB with one group
 * written reads the written group only, not 64 GiB of zeros row by row
 */
static void test_check_thin(void)
{
	struct layout L = simple2();
	struct timespec t0, t1;
	struct found x;
	int rc;

	L.sp.thin = 1;
	L.sp.size = 1ULL << 42;
	L.n_ext = 2;
	write_member(&L, 0, 5);
	write_member(&L, 1, 5);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	rc = check_members(2, 3, 1, &x);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	CHECK(rc == 0 && x.n[SSPACES_ERROR] == 0);
	CHECK(t1.tv_sec - t0.tv_sec < 2);
}

static void test_journal(void)
{
	static const uint8_t none[1];
	static const uint8_t c2[] = { 1, 2 };
	int i;

	use_journal = 1;
	write_parity(3, 1, none, 0);
	CHECK(read_parity(3, 7) == 0);
	for (i = 0; i < 3; i++)		/* one member missing */
		CHECK(read_parity(3, 7 & ~(1U << i)) == 0);
	write_parity(4, 2, c2, 0);
	CHECK(read_parity(4, 0xF) == 0);
	CHECK(read_parity(4, 0xC) == -EIO);	/* both journal copies gone */
	CHECK(read_parity(4, 0x9) == 0);	/* one journal copy left */
	use_journal = 0;
}

int main(void)
{
	int i;

	guid_fill(pool_g, 1);
	for (i = 0; i < 8; i++)
		guid_fill(drv[i], (uint8_t)(10 + i));
	for (i = 0; i < 4; i++)
		guid_fill(sg[i], (uint8_t)(40 + i));
	snprintf(dir, sizeof(dir), "%s/sspaces-read-XXXXXX",
		 getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
	if (!mkdtemp(dir)) {
		perror(dir);
		return 1;
	}
	for (i = 0; i < 8; i++)
		snprintf(path[i], sizeof(path[i]), "%s/m%d.img", dir, i);
	RUN(test_simple);
	RUN(test_freed_paths);
	RUN(test_table_args);
	RUN(test_validate_copies);
	RUN(test_mirror);
	RUN(test_mirror_midrepair);
	RUN(test_mirror_copy_gaps);
	RUN(test_thin);
	RUN(test_single_parity);
	RUN(test_cache_no_checkpoint);
	RUN(test_dual_parity);
	RUN(test_journal);
	RUN(test_check);
	RUN(test_check_thin);
	RUN(test_check_drt);
	for (i = 0; i < 8; i++)
		unlink(path[i]);
	rmdir(dir);
	TEST_DONE("read_test");
}
