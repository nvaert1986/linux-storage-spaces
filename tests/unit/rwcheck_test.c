// SPDX-License-Identifier: GPL-2.0-only
/*
 * rwcheck_test.c - the read-write decision (spec 005 T010, TR-003): one
 * synthetic pool per row of the plan's refusal matrix, each refused with
 * the requirement that names it, while the same pool still opens
 * read-only as in 1.0.2 (FR-002); the granted forms with the table state
 * found. Invented values only; the images are calloc'd and only their
 * headers and table slots are touched.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "build.h"
#include "sspaces_int.h"
#include "sspaces_core.h"
#include "test.h"

#define UNIT		(256ULL << 20)
#define DATA		(512ULL << 20)
#define IMG		(DATA + 3 * UNIT)
#define SLOT_A		(DATA)			/* table copies at unit 0 */
#define SLOT_B		(DATA + UNIT - 8192)
#define MAXREC		24

static uint8_t pool_g[16], drv[4][16], sg[8][16];

struct recs {
	struct body b[MAXREC];
	uint8_t type[MAXREC];
	uint8_t ver[MAXREC];
	int n;
};

static struct recs R;
/* a neutral instance id: 00 11 22 ... ff */
static const uint8_t test_id[SSPACES_ID_LEN] = {
	0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
	0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
};

static struct img im[3];
static uint64_t mseq[3] = { 5, 5, 5 };

static void add(uint8_t type, uint8_t ver)
{
	R.type[R.n] = type;
	R.ver[R.n++] = ver;
}

static struct sp17 sp(uint64_t id, uint8_t kind, uint8_t res, uint64_t copies,
		      uint64_t cols, uint64_t size, uint64_t parent)
{
	struct sp17 s = {
		.id = id, .guid = sg[id % 8], .name = kind == 2 ? "space1" : "",
		.kind = kind, .size = size, .col_extent = UNIT,
		.resiliency = res,
		.redundancy = res == 3 ? 1 : res == 2 ? copies - 1 : 0,
		.copies = res == 2 ? copies : 1, .columns = cols,
		.il_log2 = 18, .parent = parent,
	};
	return s;
}

static void r_space(struct sp17 s)
{
	bb_space17(&R.b[R.n], &s);
	add(3, 17);
}

static void r_ext(uint64_t owner, uint64_t vunit, uint64_t col, uint64_t copy,
		  int drive, uint64_t dunit, uint64_t units)
{
	bb_extent6u(&R.b[R.n], owner, vunit, col, copy, 10 + drive, dunit,
		    units);
	add(4, 6);
}

static void r_tier(int version, uint64_t id, uint64_t parent,
		   const uint64_t *pairs, unsigned int n)
{
	bb_tier(&R.b[R.n], version, id, parent, pairs, n);
	add(6, (uint8_t)version);
}

/* the pool record of @version and three drives */
static void r_base(uint8_t version)
{
	int i;

	R.n = 0;
	bb_pool16v(&R.b[R.n], pool_g, "examplepool", version);
	add(1, 16);
	for (i = 0; i < 3; i++) {
		char name[24];

		snprintf(name, sizeof(name), "disk-%d", i);
		bb_drive8(&R.b[R.n], 10 + i, drv[i], name);
		add(2, 8);
	}
}

/*
 * a two-way mirror (one group, unit 1 of drives 0 and 1) with its table
 * space 101 of @kind at unit 0 of the same drives
 */
static void r_mirror(uint8_t version, uint8_t kind)
{
	r_base(version);
	r_space(sp(100, 2, 2, 2, 1, UNIT, 0));
	r_space(sp(101, kind, 2, 2, 1, UNIT, 100));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 0, 1, 1, 1, 1);
}

static void r_table_ext(uint64_t owner)
{
	r_ext(owner, 0, 0, 0, 0, 0, 1);
	r_ext(owner, 0, 0, 1, 1, 0, 1);
}

/* the images of members 0 to 2: headers, records, clean table slots */
static void images(void)
{
	int i, k;

	for (i = 0; i < 3; i++) {
		bi_init(&im[i], IMG, 0);
		bi_drive_hdr(&im[i], 3, pool_g, drv[i], 1);
		bi_store_hdr(&im[i], pool_g, mseq[i]);
		for (k = 0; k < R.n; k++)
			bi_record(&im[i], R.type[k], R.ver[k], &R.b[k]);
		bi_drt_slot(&im[i], SLOT_A, NULL, 0, 0, NULL);
		bi_drt_slot(&im[i], SLOT_B, NULL, 0, 0, NULL);
	}
}

static void free_images(void)
{
	int i;

	for (i = 0; i < 3; i++)
		bi_free(&im[i]);
	mseq[0] = 5;
	mseq[1] = 5;
	mseq[2] = 5;
}

/*
 * the verdict for the user space of the members in @mask; 0 granted,
 * -EROFS refused (@req set), 1 when the pool does not even scan; also
 * whether the space opens read-only (FR-002)
 */
static int verdict(unsigned int mask, const char **req, int *state,
		   int *ro_ok)
{
	const uint8_t *bufs[3];
	size_t lens[3];
	struct sspaces_rw_verdict v;
	struct sspaces_reader *r;
	struct sspaces_err err;
	struct sspaces_set *s;
	unsigned int i, n = 0, sp_ix = 0;
	int ret;

	for (i = 0; i < 3; i++)
		if (mask & (1U << i)) {
			bufs[n] = im[i].buf;
			lens[n++] = im[i].size;
		}
	s = sspaces_scan_mem(bufs, lens, n, &err);
	if (!s || s->n_pools != 1 || s->pools[0].error.code) {
		if (s && s->n_pools == 1)
			fprintf(stderr, "     (scan: %s)\n",
				s->pools[0].error.msg);
		sspaces_free(s);
		return 1;
	}
	for (i = 0; i < s->pools[0].n_spaces; i++)
		if (s->pools[0].spaces[i].kind == 2)
			sp_ix = i;
	ret = sspaces_rw_check(s, 0, sp_ix, &v);
	*req = v.req;
	*state = v.table_state;
	if (ret)
		fprintf(stderr, "     (%s)\n", v.msg);
	if (ret)
		CHECK(!strncmp(v.msg, "read-write refused: ", 20) &&
		      strstr(v.msg, v.req));
	else
		CHECK(v.granted);
	sspaces_rw_verdict_free(&v);
	*ro_ok = !sspaces_space_open(s, 0, sp_ix, 0, &r, &err);
	if (*ro_ok)
		sspaces_space_close(r);
	sspaces_free(s);
	return ret;
}

/* refused by @want; read-only still opens unless @ro is 0 */
static void expect(unsigned int mask, const char *want, int ro)
{
	const char *req = NULL;
	int state = -1, ro_ok = 0, ret;

	images();
	ret = verdict(mask, &req, &state, &ro_ok);
	CHECK(ret == -EROFS);
	CHECK(req && !strcmp(req, want));
	if (!req || strcmp(req, want))
		fprintf(stderr, "     wanted %s, got %s\n", want,
			req ? req : "(none)");
	if (ro)
		CHECK(ro_ok);
	free_images();
}

static void grant(unsigned int mask, int want_state)
{
	const char *req = NULL;
	int state = -1, ro_ok = 0;

	images();
	CHECK(verdict(mask, &req, &state, &ro_ok) == 0);
	CHECK(state == want_state && ro_ok);
	free_images();
}

static void test_granted(void)
{
	static const uint64_t one[] = { 0, UNIT };
	const char *req;
	int state, ro;
	uint64_t e[2] = { 0, 0 };

	/* Server 2022: kind 3 table, clean */
	r_mirror(27, 3);
	r_table_ext(101);
	grant(7, SSPACES_TABLE_CLEAN);
	/* a missing member that holds nothing of the space (FR-013) */
	grant(3, SSPACES_TABLE_CLEAN);
	/* marks, also with sequence 0 (FR-040); a torn slot (FR-040a) */
	images();
	bi_drt_slot(&im[1], SLOT_B, e, 2, 0, NULL);
	CHECK(verdict(7, &req, &state, &ro) == 0 &&
	      state == SSPACES_TABLE_MARKS);
	bi_drt_slot(&im[0], SLOT_A, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	CHECK(verdict(7, &req, &state, &ro) == 0 &&
	      state == SSPACES_TABLE_TORN);
	free_images();
	/* Windows 11: kind 6 through a version 4 tier (0, 256 MiB) */
	r_mirror(28, 6);
	r_tier(4, 200, 101, one, 1);
	r_table_ext(200);
	grant(7, SSPACES_TABLE_CLEAN);
	/* a three-way mirror */
	r_base(27);
	r_space(sp(100, 2, 2, 3, 1, UNIT, 0));
	r_space(sp(101, 3, 2, 3, 1, UNIT, 100));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 0, 1, 1, 1, 1);
	r_ext(100, 0, 0, 2, 2, 1, 1);
	r_ext(101, 0, 0, 0, 0, 0, 1);
	r_ext(101, 0, 0, 1, 1, 0, 1);
	r_ext(101, 0, 0, 2, 2, 0, 1);
	grant(7, SSPACES_TABLE_CLEAN);
	/* a simple space of two columns, no table */
	r_base(25);
	r_space(sp(100, 2, 1, 1, 2, 2 * UNIT, 0));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 1, 0, 1, 1, 1);
	grant(7, SSPACES_TABLE_NONE);
}

static void test_layout(void)
{
	/* FR-005: a pool version the facts do not list */
	r_mirror(26, 3);
	r_table_ext(101);
	images();
	{
		const char *req = NULL;
		int state, ro, ret = verdict(7, &req, &state, &ro);

		/* 1.x may refuse it for reading already (FR-018) */
		CHECK(ret == 1 || (ret == -EROFS && req &&
				   !strcmp(req, "FR-005")));
	}
	free_images();
	/* FR-019: a logical sector size other than 512 or 4096 (log2 10) */
	r_mirror(27, 3);
	r_table_ext(101);
	{
		/* the log2 bytes after the pool version: 27, 9 (512), 12 */
		unsigned int i;

		for (i = 0; i + 2 < R.b[0].n; i++)
			if (R.b[0].b[i] == 27 && R.b[0].b[i + 1] == 9 &&
			    R.b[0].b[i + 2] == 12)
				break;
		CHECK(i + 2 < R.b[0].n);
		R.b[0].b[i + 1] = 10;
	}
	images();
	{
		const char *req = NULL;
		int state, ro, ret = verdict(7, &req, &state, &ro);

		CHECK(ret == 1 || (ret == -EROFS && req &&
				   !strcmp(req, "FR-019")));
	}
	free_images();
	/* FR-041: parity */
	r_base(27);
	r_space(sp(100, 2, 3, 1, 3, 2 * UNIT, 0));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 1, 0, 1, 1, 1);
	r_ext(100, 0, 2, 0, 2, 1, 1);
	expect(7, "FR-041", 0);
	/* FR-010a: a mirror of two columns */
	r_base(27);
	r_space(sp(100, 2, 2, 2, 2, 2 * UNIT, 0));
	r_space(sp(101, 3, 2, 2, 1, UNIT, 100));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 0, 1, 1, 1, 1);
	r_ext(100, 0, 1, 0, 2, 1, 1);
	r_ext(100, 0, 1, 1, 0, 2, 1);
	r_table_ext(101);
	expect(7, "FR-010a", 1);
}

static void test_children(void)
{
	static const uint64_t one[] = { 0, UNIT }, bad[] = { 0, 2 * UNIT };

	/* FR-011: a tier whose parent is the space */
	r_mirror(27, 3);
	r_table_ext(101);
	r_tier(5, 200, 100, one, 1);
	expect(7, "FR-011", 1);
	/* FR-011: a write-back cache (kind 11) */
	r_mirror(27, 3);
	r_table_ext(101);
	r_space(sp(102, 11, 2, 2, 1, UNIT, 100));
	r_ext(102, 0, 0, 0, 0, 2, 1);
	r_ext(102, 0, 0, 1, 1, 2, 1);
	expect(7, "FR-011", 0);
	/* FR-016: no table space; two; the wrong kind; no tier for kind 6 */
	r_base(27);
	r_space(sp(100, 2, 2, 2, 1, UNIT, 0));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 0, 1, 1, 1, 1);
	expect(7, "FR-016", 0);		/* 1.x refuses to read it too */
	r_mirror(27, 3);
	r_table_ext(101);
	r_space(sp(102, 3, 2, 2, 1, UNIT, 100));
	r_ext(102, 0, 0, 0, 0, 2, 1);
	r_ext(102, 0, 0, 1, 1, 2, 1);
	expect(7, "FR-016", 0);
	r_mirror(27, 6);
	r_table_ext(101);
	expect(7, "FR-016", 1);
	r_mirror(28, 6);
	r_table_ext(101);
	expect(7, "FR-016", 1);
	r_mirror(28, 6);
	r_tier(4, 200, 101, bad, 1);
	r_table_ext(200);
	expect(7, "FR-016", 1);
	r_mirror(28, 6);
	r_tier(5, 200, 101, one, 1);	/* version 5 on pool version 28 */
	r_table_ext(200);
	expect(7, "FR-016", 1);
	/* FR-016: the extents' length not the table size */
	r_mirror(27, 3);
	r_ext(101, 0, 0, 0, 0, 0, 1);
	r_ext(101, 0, 0, 1, 1, 0, 4);
	expect(7, "FR-016", 1);
	/* FR-015a: a third copy record of the table space */
	r_mirror(27, 3);
	r_table_ext(101);
	r_ext(101, 0, 0, 2, 2, 0, 1);
	expect(7, "FR-015a", 1);
	/* FR-011 for a simple space with an internal space */
	r_base(27);
	r_space(sp(100, 2, 1, 1, 1, UNIT, 0));
	r_space(sp(101, 3, 2, 2, 1, UNIT, 100));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_table_ext(101);
	expect(7, "FR-011", 1);
}

static void test_slots(void)
{
	const char *req;
	int state, ro;
	uint64_t e[2] = { 0, 4 };

	r_mirror(27, 3);
	r_table_ext(101);
	/* FR-016: an entry naming no group, also beside a torn slot */
	images();
	bi_drt_slot(&im[0], SLOT_A, e, 2, 0, NULL);
	CHECK(verdict(7, &req, &state, &ro) == -EROFS && req &&
	      !strcmp(req, "FR-016"));
	bi_drt_slot(&im[1], SLOT_A, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	CHECK(verdict(7, &req, &state, &ro) == -EROFS && req &&
	      !strcmp(req, "FR-016"));
	/* no slot starts with SPACEDRT */
	bi_drt_slot(&im[0], SLOT_A, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	bi_drt_slot(&im[0], SLOT_B, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	bi_drt_slot(&im[1], SLOT_B, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	CHECK(verdict(7, &req, &state, &ro) == -EROFS && req &&
	      !strcmp(req, "FR-016"));
	/* a journal (FR-011) */
	bi_drt_slot(&im[0], SLOT_A, NULL, 0, 0, "SPACELOG");
	CHECK(verdict(7, &req, &state, &ro) == -EROFS && req &&
	      !strcmp(req, "FR-011"));
	free_images();
}

static void test_members_copies(void)
{
	const char *req;
	int state, ro;

	/* FR-013: a missing member that holds a copy */
	r_mirror(27, 3);
	r_table_ext(101);
	images();
	CHECK(verdict(5, &req, &state, &ro) == -EROFS && req &&
	      (!strcmp(req, "FR-013") || !strcmp(req, "FR-018")));
	free_images();
	/* FR-012: a database copy in state 2, and one that is older */
	images();
	bi_store_state(&im[1], 2, 5, 6);
	CHECK(verdict(7, &req, &state, &ro) == -EROFS && req &&
	      !strcmp(req, "FR-012") && ro);
	free_images();
	mseq[2] = 4;
	images();
	CHECK(verdict(7, &req, &state, &ro) == -EROFS && req &&
	      !strcmp(req, "FR-012"));
	free_images();
	/* FR-015: no copy 0 (copies 1 and 2); an extra copy record */
	r_base(27);
	r_space(sp(100, 2, 2, 2, 1, UNIT, 0));
	r_space(sp(101, 3, 2, 2, 1, UNIT, 100));
	r_ext(100, 0, 0, 1, 0, 1, 1);
	r_ext(100, 0, 0, 2, 1, 1, 1);
	r_table_ext(101);
	expect(7, "FR-015", 1);
	r_mirror(27, 3);
	r_ext(100, 0, 0, 2, 2, 1, 1);
	r_table_ext(101);
	expect(7, "FR-015", 1);
	/* FR-015b: a simple group with a column twice */
	r_base(27);
	r_space(sp(100, 2, 1, 1, 1, UNIT, 0));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 0, 1, 1, 1, 1);
	expect(7, "FR-015b", 1);
}

/* spec 005 T011: the resync (FR-040, FR-040a, OQ-10) */
#define DATA_G0		(DATA + UNIT)	/* group 0 at unit 1 */

struct io_rec {
	int op;
	int dev;
	u64 off;
	unsigned int flags;
	u32 count;
};

static struct io_rec io_log[64];
static unsigned int n_io;
static struct ss_dev rw[3];

static void hook(void *ctx, const struct ss_dev_io *io)
{
	struct io_rec *r = &io_log[n_io < 64 ? n_io : 63];

	(void)ctx;
	r->op = io->op;
	r->dev = (int)(io->dev - rw);
	r->off = io->off;
	r->flags = io->flags;
	r->count = io->len == SSC_DRT_SLOT ?
		   get_le32((const u8 *)io->buf + 0x10) : 0;
	n_io++;
}

/* scan, check, resync; @rep filled; 0 or the error */
static int resync(bool compare, struct ss_resync_report *rep)
{
	const uint8_t *bufs[3] = { im[0].buf, im[1].buf, im[2].buf };
	size_t lens[3] = { im[0].size, im[1].size, im[2].size };
	struct sspaces_rw_verdict v;
	struct sspaces_err err;
	struct sspaces_set *s;
	unsigned int i;
	int ret;

	s = sspaces_scan_mem(bufs, lens, 3, &err);
	if (!s || s->n_pools != 1 || s->pools[0].error.code) {
		sspaces_free(s);
		return -100;
	}
	ret = sspaces_rw_check(s, 0, 0, &v);
	if (!ret) {
		/* each member by its drive GUID, written in memory */
		for (i = 0; i < s->pools[0].n_members; i++) {
			unsigned int k;

			for (k = 0; k < 3; k++)
				if (!memcmp(s->pools[0].members[i].drive_guid,
					    drv[k], 16))
					ss_dev_mem_rw(&rw[i], "rw", im[k].buf,
						      IMG);
		}
		n_io = 0;
		ss_dev_set_hook(hook, NULL);
		ret = ss_resync(s, 0, 0, &v, rw, compare, 0, NULL, NULL, rep,
				&err);
		ss_dev_set_hook(NULL, NULL);
		if (ret)
			fprintf(stderr, "     (%s)\n", err.msg);
	}
	sspaces_rw_verdict_free(&v);
	sspaces_free(s);
	return ret;
}

/* every slot of both copies clean; copy 1 of group 0 equal to copy 0 */
static int in_step(void)
{
	static const u64 none[1];
	u8 clean[8192];
	int i, ok = 1;

	for (i = 0; i < 2; i++) {
		ssc_drt_build(clean, none, 0, im[i].buf + SLOT_A + 0x18);
		ok &= !memcmp(im[i].buf + SLOT_A, clean, 0x18);
		ok &= !memcmp(im[i].buf + SLOT_B, clean, 0x18);
	}
	return ok && !memcmp(im[0].buf + DATA_G0, im[1].buf + DATA_G0, UNIT);
}

/* slot writes: every slot A before any slot B, all FUA */
static int order_ok_n(unsigned int first_slot, unsigned int end)
{
	unsigned int i, a = 0, b = 0, ok = 1;

	for (i = first_slot; i < end; i++) {
		if (io_log[i].op != SS_DEV_OP_WRITE ||
		    (io_log[i].off != SLOT_A && io_log[i].off != SLOT_B))
			return 0;
		ok &= io_log[i].flags == SS_DEV_FUA;
		if (io_log[i].off == SLOT_A) {
			ok &= !b;
			a++;
		} else {
			b++;
		}
	}
	return ok && a == 2 && b == 2;
}

static int order_ok(unsigned int first_slot)
{
	return order_ok_n(first_slot, n_io);
}

/* ops [@from, @to) are flushes of every member in @mask, each once */
static int flushed_all(unsigned int from, unsigned int to, unsigned int mask)
{
	unsigned int i, seen = 0;

	for (i = from; i < to; i++) {
		if (io_log[i].op != SS_DEV_OP_FLUSH ||
		    (seen >> io_log[i].dev & 1))
			return 0;
		seen |= 1U << io_log[i].dev;
	}
	return seen == mask;
}

/*
 * review M1: copies already equal (no data write), data on members 1 and
 * 2, the table on 0 and 1: every one of them is flushed before the clean
 * table, also member 2, which the resync did not write
 */
static void test_resync_flush(void)
{
	struct ss_resync_report rep;
	static const u64 e[2] = { 0, 0 };

	r_base(27);
	r_space(sp(100, 2, 2, 2, 1, UNIT, 0));
	r_space(sp(101, 3, 2, 2, 1, UNIT, 100));
	r_ext(100, 0, 0, 0, 2, 1, 1);
	r_ext(100, 0, 0, 1, 1, 1, 1);
	r_table_ext(101);
	images();
	bi_drt_slot(&im[0], SLOT_A, e, 2, 0, NULL);
	CHECK(resync(false, &rep) == 0 && rep.why == SS_RESYNC_MARKS &&
	      !rep.ranges);
	CHECK(n_io == 7 && flushed_all(0, 3, 7) && order_ok(3));
	free_images();
}

static void test_resync(void)
{
	struct ss_resync_report rep;
	static const u64 e[2] = { 0, 0 };

	r_mirror(27, 3);
	r_table_ext(101);
	/* clean, copies equal: nothing written */
	images();
	CHECK(resync(false, &rep) == 0 && !rep.why && !rep.groups);
	CHECK(n_io == 0);
	/* marks for group 0; copy 1 differs in two places */
	im[1].buf[DATA_G0 + 5] = 0x11;
	im[1].buf[DATA_G0 + UNIT - 1] = 0x22;
	bi_drt_slot(&im[0], SLOT_A, e, 2, 0, NULL);
	bi_drt_slot(&im[1], SLOT_A, e, 2, 0, NULL);
	CHECK(resync(false, &rep) == 0 && rep.why == SS_RESYNC_MARKS);
	CHECK(rep.groups == 1 && rep.ranges == 2);
	CHECK(in_step());
	/* two data writes on member 1, its flush, then the four slots */
	CHECK(n_io == 8 && io_log[0].dev == 1 && io_log[1].dev == 1 &&
	      flushed_all(2, 4, 3));
	CHECK(order_ok(4));
	CHECK(io_log[4].count == 0);
	/* a torn slot: the full resync, also with the copies equal */
	bi_drt_slot(&im[1], SLOT_B, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	im[1].buf[DATA_G0 + 7] = 0x33;
	CHECK(resync(false, &rep) == 0 && rep.why == SS_RESYNC_FULL);
	CHECK(rep.groups == 1 && rep.ranges == 1 && in_step());
	/* the torn slot gets zeros after its header (FR-035) */
	CHECK(!memcmp(im[1].buf + SLOT_B, "SPACEDRT", 8));
	/* the comparison: a clean table, a difference, all groups marked */
	im[1].buf[DATA_G0 + 9] = 0x44;
	CHECK(resync(true, &rep) == 0 && !rep.why && rep.compared);
	CHECK(rep.ranges == 1 && in_step());
	CHECK(n_io == 11 && io_log[0].count == 2 && io_log[3].count == 2 &&
	      io_log[4].op == SS_DEV_OP_WRITE && io_log[4].dev == 1 &&
	      flushed_all(5, 7, 3));
	CHECK(order_ok(7));
	free_images();
}

/* spec 005 T012, T013: the writer on synthetic pools */
static struct sspaces_set *wset;
static int img_of[3];		/* member index to image */

static int wopen_flags(struct sspaces_writer **w, unsigned int space,
		       unsigned int flags);

static int wopen(struct sspaces_writer **w, unsigned int space)
{
	return wopen_flags(w, space, 0);
}

static int wopen_flags(struct sspaces_writer **w, unsigned int space,
		       unsigned int flags)
{
	const uint8_t *bufs[3] = { im[0].buf, im[1].buf, im[2].buf };
	size_t lens[3] = { im[0].size, im[1].size, im[2].size };
	struct sspaces_err err;
	unsigned int i, k;
	int ret;

	wset = sspaces_scan_mem(bufs, lens, 3, &err);
	if (!wset || wset->n_pools != 1 || wset->pools[0].error.code)
		return -100;
	for (i = 0; i < wset->pools[0].n_members; i++)
		for (k = 0; k < 3; k++)
			if (!memcmp(wset->pools[0].members[i].drive_guid, drv[k],
				    16)) {
				ss_dev_mem_rw(&rw[i], "rw", im[k].buf, IMG);
				img_of[i] = (int)k;
			}
	ret = ss_writer_open_devs(wset, 0, space, flags, rw, w, &err);
	if (ret)
		fprintf(stderr, "     (%s)\n", err.msg);
	return ret;
}

static u32 slot_count(int m, u64 off)
{
	return get_le32(im[m].buf + off + 0x10);
}

static void test_writer_mirror(void)
{
	static u8 data[8192], back[8192];
	struct sspaces_writer *w;
	struct sspaces_err err;
	unsigned int i;

	for (i = 0; i < sizeof(data); i++)
		data[i] = (u8)(i * 13 + 1);
	r_mirror(27, 3);
	r_table_ext(101);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (!w)
		goto out;
	n_io = 0;
	ss_dev_set_hook(hook, NULL);
	CHECK(sspaces_write(w, 8192, data, sizeof(data), 0, &err) == 0);
	/* the mark first: slot A on both copies, then B, count 2 (FR-031) */
	CHECK(n_io == 6 && order_ok_n(0, 4) && io_log[0].count == 2);
	CHECK(io_log[4].off == DATA_G0 + 8192 && io_log[5].off ==
	      DATA_G0 + 8192 && io_log[4].dev != io_log[5].dev &&
	      !io_log[4].flags);
	CHECK(slot_count(0, SLOT_A) == 2 && slot_count(1, SLOT_B) == 2);
	/* the group is marked: a second write needs no table write; FUA */
	n_io = 0;
	CHECK(sspaces_write(w, 0, data, 512, SSPACES_WRITE_FUA, &err) == 0);
	CHECK(n_io == 2 && io_log[0].flags == SS_DEV_FUA &&
	      io_log[1].flags == SS_DEV_FUA);
	CHECK(sspaces_writer_read(w, 8192, back, sizeof(back), &err) == 0 &&
	      !memcmp(back, data, sizeof(data)));
	CHECK(!memcmp(im[0].buf + DATA_G0, im[1].buf + DATA_G0, UNIT));
	/* not aligned; past the end */
	CHECK(sspaces_write(w, 100, data, 512, 0, &err) == -EINVAL);
	CHECK(sspaces_write(w, UNIT, data, 512, 0, &err) == -EINVAL);
	/* idle: flushed, the group removed, the table clean again */
	n_io = 0;
	CHECK(sspaces_writer_idle(w, &err) == 0);
	CHECK(io_log[0].op == SS_DEV_OP_FLUSH && slot_count(0, SLOT_A) == 0 &&
	      slot_count(1, SLOT_B) == 0);
	CHECK(sspaces_write(w, 0, data, 512, 0, &err) == 0);
	CHECK(slot_count(0, SLOT_A) == 2);
	/* release: flush, then the clean table in every slot (FR-034) */
	n_io = 0;
	CHECK(sspaces_writer_close(w, &err) == 0);
	ss_dev_set_hook(NULL, NULL);
	CHECK(io_log[0].op == SS_DEV_OP_FLUSH && io_log[1].op ==
	      SS_DEV_OP_FLUSH && order_ok(2));
	CHECK(in_step());
	/* nothing outside the extents and the slots changed */
	CHECK(!im[0].buf[DATA_G0 + 8192 + sizeof(data)] &&
	      !im[2].buf[DATA_G0 + 8192]);
out:
	sspaces_free(wset);
	free_images();
}

static void test_writer_failure(void)
{
	static u8 data[4096];
	struct sspaces_writer *w;
	struct sspaces_err err;

	memset(data, 0x6B, sizeof(data));
	r_mirror(27, 3);
	r_table_ext(101);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (!w)
		goto out;
	/* copy 1's member ends before the group: its data write fails */
	rw[1].size = DATA_G0;
	CHECK(sspaces_write(w, 0, data, sizeof(data), 0, &err) == -EIO);
	CHECK(slot_count(0, SLOT_A) == 2 && slot_count(1, SLOT_A) == 2);
	rw[1].size = IMG;
	CHECK(sspaces_write(w, 0, data, sizeof(data), 0, &err) == -EIO);
	CHECK(sspaces_flush(w, &err) == -EIO);
	/* FR-037: the table keeps its marks at release */
	CHECK(sspaces_writer_close(w, &err) == -EIO);
	CHECK(slot_count(0, SLOT_A) == 2 && slot_count(1, SLOT_B) == 2);
out:
	sspaces_free(wset);
	free_images();
}

static void test_writer_three(void)
{
	static u8 data[4096];
	struct sspaces_writer *w;
	struct sspaces_err err;
	int i;

	memset(data, 0x3C, sizeof(data));
	r_base(27);
	r_space(sp(100, 2, 2, 3, 1, UNIT, 0));
	r_space(sp(101, 3, 2, 3, 1, UNIT, 100));
	for (i = 0; i < 3; i++)
		r_ext(100, 0, 0, (uint64_t)i, i, 1, 1);
	for (i = 0; i < 3; i++)
		r_ext(101, 0, 0, (uint64_t)i, i, 0, 1);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (!w)
		goto out;
	n_io = 0;
	ss_dev_set_hook(hook, NULL);
	CHECK(sspaces_write(w, 65536, data, sizeof(data), 0, &err) == 0);
	ss_dev_set_hook(NULL, NULL);
	/* three slot A, three slot B, then the piece on every copy */
	CHECK(n_io == 9 && io_log[6].dev != io_log[7].dev &&
	      io_log[7].dev != io_log[8].dev && io_log[6].dev != io_log[8].dev);
	for (i = 0; i < 3; i++)
		CHECK(slot_count(i, SLOT_A) == 2 && slot_count(i, SLOT_B) == 2);
	CHECK(sspaces_writer_close(w, &err) == 0);
	for (i = 0; i < 3; i++) {
		CHECK(slot_count(i, SLOT_A) == 0 && slot_count(i, SLOT_B) == 0);
		CHECK(!memcmp(im[i].buf + DATA_G0 + 65536, data, sizeof(data)));
	}
out:
	sspaces_free(wset);
	free_images();
}

static void test_writer_simple(void)
{
	static u8 data[3 * 262144], back[3 * 262144];
	struct sspaces_writer *w;
	struct sspaces_err err;
	unsigned int i;

	for (i = 0; i < sizeof(data); i++)
		data[i] = (u8)(i * 7 + 3);
	/* two columns, interleave 256 KiB: a write over three pieces */
	r_base(25);
	r_space(sp(100, 2, 1, 1, 2, 2 * UNIT, 0));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 1, 0, 1, 1, 1);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (!w)
		goto out;
	n_io = 0;
	ss_dev_set_hook(hook, NULL);
	CHECK(sspaces_write(w, 4096, data, sizeof(data), 0, &err) == 0);
	ss_dev_set_hook(NULL, NULL);
	CHECK(n_io == 4);	/* no table: only the pieces */
	CHECK(sspaces_writer_read(w, 4096, back, sizeof(back), &err) == 0 &&
	      !memcmp(back, data, sizeof(data)));
	CHECK(!memcmp(im[0].buf + DATA_G0 + 4096, data, 262144 - 4096));
	CHECK(sspaces_writer_close(w, &err) == 0);
out:
	sspaces_free(wset);
	free_images();
	/* thin, group 1 not allocated: ENOSPC, nothing written */
	r_base(25);
	{
		struct sp17 t = sp(100, 2, 1, 1, 1, 2 * UNIT, 0);

		t.thin = 1;
		r_space(t);
	}
	r_ext(100, 0, 0, 0, 0, 1, 1);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (w) {
		n_io = 0;
		ss_dev_set_hook(hook, NULL);
		CHECK(sspaces_write(w, UNIT - 512, data, 1024, 0, &err) ==
		      -ENOSPC);
		CHECK(n_io == 0);
		CHECK(sspaces_write(w, UNIT - 512, data, 512, 0, &err) == 0);
		ss_dev_set_hook(NULL, NULL);
		CHECK(sspaces_writer_close(w, &err) == 0);
	}
	sspaces_free(wset);
	free_images();
}

/*
 * spec 005 T014: replay (TR-002, NFR-001(a)). A write script runs through
 * the writer with every write and flush logged; then every prefix of the
 * log at every write boundary, and every write torn at every sector, is
 * laid on fresh images, and a read-write setup must succeed and leave
 * every copy equal, the table clean, and every write that was durable
 * (FUA, or before a completed flush) on every copy.
 */
#define REPLAY_MAX	32

struct rp_op {
	int op;
	int img;
	u64 off;
	size_t len;
	u8 *data;
};

static struct rp_op rp[REPLAY_MAX];
static unsigned int n_rp;

static void rp_hook(void *ctx, const struct ss_dev_io *io)
{
	struct rp_op *o = &rp[n_rp < REPLAY_MAX ? n_rp : REPLAY_MAX - 1];

	(void)ctx;
	o->op = io->op;
	o->img = img_of[io->dev - rw];
	o->off = io->off;
	o->len = io->len;
	o->data = NULL;
	if (io->op == SS_DEV_OP_WRITE) {
		o->data = malloc(io->len);
		if (o->data)
			memcpy(o->data, io->buf, io->len);
	}
	n_rp++;
}

static u8 rp_a[4096], rp_b[4096];

/* the ops of the script that make write A and write B durable */
static unsigned int rp_a_durable, rp_b_durable;

/* lay ops [0, k) and the first @sect sectors of op k on fresh images */
static void rp_apply(unsigned int k, unsigned int sect)
{
	unsigned int i;

	images();
	for (i = 0; i <= k && i < n_rp; i++) {
		size_t n = i < k ? rp[i].len : (size_t)sect * 512;

		if (rp[i].op != SS_DEV_OP_WRITE || !n)
			continue;
		memcpy(im[rp[i].img].buf + rp[i].off, rp[i].data, n);
	}
}

/* setup, release, and the invariants; 1 when they hold */
static int rp_check(unsigned int done)
{
	struct sspaces_writer *w = NULL;
	struct sspaces_err err;
	int ok, ret;

	ret = wopen(&w, 0);
	ok = !ret && w && !sspaces_writer_close(w, &err);
	sspaces_free(wset);
	ok = ok && slot_count(0, SLOT_A) == 0 && slot_count(0, SLOT_B) == 0 &&
	     slot_count(1, SLOT_A) == 0 && slot_count(1, SLOT_B) == 0 &&
	     !memcmp(im[0].buf + DATA_G0, im[1].buf + DATA_G0, 65536);
	if (done >= rp_a_durable)
		ok = ok && !memcmp(im[1].buf + DATA_G0, rp_a, sizeof(rp_a));
	if (done >= rp_b_durable)
		ok = ok && !memcmp(im[1].buf + DATA_G0 + 16384, rp_b,
				   sizeof(rp_b));
	free_images();
	return ok;
}

static void test_replay(void)
{
	struct sspaces_writer *w;
	struct sspaces_err err;
	unsigned int k, s, bad = 0, runs = 0;

	memset(rp_a, 0xA1, sizeof(rp_a));
	memset(rp_b, 0xB2, sizeof(rp_b));
	r_mirror(27, 3);
	r_table_ext(101);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (!w) {
		sspaces_free(wset);
		free_images();
		return;
	}
	n_rp = 0;
	ss_dev_set_hook(rp_hook, NULL);
	/* A, a flush, B with FUA, the release */
	CHECK(sspaces_write(w, 0, rp_a, sizeof(rp_a), 0, &err) == 0);
	CHECK(sspaces_flush(w, &err) == 0);
	rp_a_durable = n_rp;
	CHECK(sspaces_write(w, 16384, rp_b, sizeof(rp_b), SSPACES_WRITE_FUA,
			    &err) == 0);
	rp_b_durable = n_rp;
	CHECK(sspaces_writer_close(w, &err) == 0);
	ss_dev_set_hook(NULL, NULL);
	sspaces_free(wset);
	free_images();
	CHECK(n_rp > 10 && n_rp < REPLAY_MAX);
	for (k = 0; k <= n_rp; k++) {
		/* the prefix of k complete ops */
		rp_apply(k, 0);
		runs++;
		bad += !rp_check(k);
		/* op k torn after each sector */
		if (k == n_rp || rp[k].op != SS_DEV_OP_WRITE)
			continue;
		for (s = 1; s < rp[k].len / 512; s++) {
			rp_apply(k, s);
			runs++;
			bad += !rp_check(k);
		}
	}
	CHECK(!bad && runs > 150);
	if (bad)
		fprintf(stderr, "     %u of %u replays failed\n", bad, runs);
	for (k = 0; k < n_rp; k++)
		free(rp[k].data);
}

/* spec 005 T015: the checker's table report and verdict (FR-042) */
struct found {
	unsigned int n[4];
	unsigned int slots, marked, resync, verdict, granted, unread, torn;
};

static void on_find(const struct sspaces_finding *f, void *ctx)
{
	struct found *x = ctx;

	x->n[f->severity]++;
	x->slots += !!strstr(f->msg, "table copy ");
	x->marked += !!strstr(f->msg, "marked groups");
	x->resync += !!strstr(f->msg, "full resync");
	x->verdict += !!strstr(f->msg, "read-write verdict");
	x->granted += !!strstr(f->msg, "may be written");
	x->unread += !!strstr(f->msg, "its member is missing");
	x->torn += !!strstr(f->msg, "torn or invalid");
}

/* sspaces-check on the images but @skip (3: none) */
static int check_n(struct found *x, unsigned int skip)
{
	const uint8_t *bufs[3];
	size_t lens[3];
	unsigned int i, n = 0;
	struct sspaces_check_opts o = { 1u << 30, NULL };
	struct sspaces_err err;
	struct sspaces_set *s;
	int rc;

	for (i = 0; i < 3; i++)
		if (i != skip) {
			bufs[n] = im[i].buf;
			lens[n++] = im[i].size;
		}
	memset(x, 0, sizeof(*x));
	s = sspaces_scan_mem(bufs, lens, n, &err);
	rc = sspaces_check(s, &o, on_find, x);
	sspaces_free(s);
	return rc;
}

static int check(struct found *x)
{
	return check_n(x, 3);
}

static void test_check_report(void)
{
	static const u64 e[2] = { 0, 0 };
	struct found x;

	r_mirror(27, 3);
	r_table_ext(101);
	images();
	CHECK(check(&x) == 0 && x.slots == 4 && !x.marked && x.verdict == 1 &&
	      x.granted == 1 && !x.n[SSPACES_ERROR]);
	/*
	 * T020a: a member missing: its table copy's slots are not read, not
	 * torn; no full resync named, no marked-groups summary, refused
	 */
	CHECK(check_n(&x, 1) == 4 && x.unread == 2 && !x.resync && !x.torn &&
	      !x.marked && !x.granted);
	/* marks on one copy only: per copy, not as damage; the advice */
	bi_drt_slot(&im[1], SLOT_B, e, 2, 0, NULL);
	CHECK(check(&x) == 4 && x.marked == 1 && !x.n[SSPACES_ERROR] &&
	      x.granted == 1);
	/* a torn slot: the full resync named */
	bi_drt_slot(&im[0], SLOT_A, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	CHECK(check(&x) == 4 && x.resync == 1 && !x.n[SSPACES_ERROR]);
	/* an entry naming no group: an error, and the verdict refuses */
	bi_drt_slot(&im[1], SLOT_A, (const u64[]){ 0, 9 }, 2, 0, NULL);
	CHECK(check(&x) == 4 && x.n[SSPACES_ERROR] == 1 && !x.granted &&
	      x.verdict == 1);
	free_images();
}

/* spec 005 T022: the writer's version 2 table parses in the core */
static int split_parse(char *line, struct ssc_space *sp)
{
	static char *argv[4096];
	char err[160], *p;
	unsigned int argc = 0;
	int ret;

	/* the arguments after "<start> <len> sspaces" */
	for (p = strtok(line, " "); p && argc < 4096; p = strtok(NULL, " "))
		argv[argc++] = p;
	if (argc < 4)
		return -1;
	ret = ssc_parse(sp, argc - 3, argv + 3, err, sizeof(err));
	if (ret)
		fprintf(stderr, "     (%s)\n", err);
	return ret;
}

static void test_writer_table(void)
{
	struct sspaces_writer *w;
	struct sspaces_err err;
	struct ssc_space t;
	char *line = NULL;

	r_mirror(27, 3);
	r_table_ext(101);
	images();
	/* bytes after slot A's header on copy 0, outside its CRC (count 0) */
	im[0].buf[SLOT_A + 0x100] = 0x5E;
	CHECK(wopen(&w, 0) == 0);
	if (w) {
		CHECK(sspaces_writer_table(w, test_id, &line, &err) == 0);
		CHECK(line && !strncmp(line, "0 524288 sspaces 2 2 1 1 2 ", 27));
		if (line && !split_parse(line, &t)) {
			CHECK(t.id[0] == 0x00 && t.id[15] == 0xff);
			CHECK(t.version == 2 && t.lss == 512 && t.n_members == 2 &&
			      t.n_drt == 2 && t.n_ext == 2);
			CHECK(t.drt[0].slot[0] == SLOT_A &&
			      t.drt[0].slot[1] == SLOT_B);
			CHECK(t.drt[0].kept[0] &&
			      t.drt[0].kept[0][0x100 - 0x18] == 0x5E &&
			      !t.drt[0].kept[1] && !t.drt[1].kept[0]);
			ssc_free(&t);
		} else {
			CHECK(!"version 2 table does not parse");
		}
		free(line);
		line = NULL;
		CHECK(sspaces_writer_close(w, &err) == 0);
	}
	sspaces_free(wset);
	free_images();
	/* a simple space: no table copies; member 2 holds nothing: unnamed */
	r_base(25);
	r_space(sp(100, 2, 1, 1, 2, 2 * UNIT, 0));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 1, 0, 1, 1, 1);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (w) {
		CHECK(sspaces_writer_table(w, test_id, &line, &err) == 0);
		if (line && !split_parse(line, &t)) {
			CHECK(t.n_members == 2 && !t.n_drt &&
			      t.res == SSC_SIMPLE);
			ssc_free(&t);
		} else {
			CHECK(!"simple version 2 table does not parse");
		}
		free(line);
		CHECK(sspaces_writer_close(w, &err) == 0);
	}
	sspaces_free(wset);
	free_images();
}

/* review M3: the dry view only for a clean table */
static int dry_view(void)
{
	const uint8_t *bufs[3] = { im[0].buf, im[1].buf, im[2].buf };
	size_t lens[3] = { im[0].size, im[1].size, im[2].size };
	struct sspaces_err err;
	struct sspaces_set *s;
	char *t = NULL;
	int ret;

	s = sspaces_scan_mem(bufs, lens, 3, &err);
	ret = sspaces_rw_table(s, 0, 0, test_id, &t, &err);
	CHECK(ret ? !t : t && strstr(t, " sspaces 2 "));
	free(t);
	sspaces_free(s);
	return ret;
}

static void test_dry_view(void)
{
	static const u64 e[2] = { 0, 0 };

	r_mirror(27, 3);
	r_table_ext(101);
	images();
	CHECK(dry_view() == 0);
	bi_drt_slot(&im[1], SLOT_B, e, 2, 0, NULL);
	CHECK(dry_view() == -EROFS);
	bi_drt_slot(&im[1], SLOT_B, NULL, 0, 0, "\0\0\0\0\0\0\0\0");
	CHECK(dry_view() == -EROFS);
	free_images();
}

/* spec 005 T046: per-copy views and the source copy (TR-009, unit) */
static void test_views(void)
{
	static u8 data[8192], back[8192];
	struct sspaces_writer *w;
	struct sspaces_err err;
	unsigned int i;

	for (i = 0; i < sizeof(data); i++)
		data[i] = (u8)(i * 11 + 5);
	r_mirror(27, 3);
	r_table_ext(101);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (!w)
		goto out;
	CHECK(sspaces_writer_copies(w) == 2);
	CHECK(sspaces_write(w, 8192, data, sizeof(data), 0, &err) == 0);
	/* equal copies: each view gives the written bytes */
	CHECK(sspaces_writer_read_copy(w, 0, 8192, back, sizeof(back),
				       &err) == 0 &&
	      !memcmp(back, data, sizeof(back)));
	CHECK(sspaces_writer_read_copy(w, 1, 8192, back, sizeof(back),
				       &err) == 0 &&
	      !memcmp(back, data, sizeof(back)));
	/* damage on copy 1: the compared read EIO, each view its copy */
	im[1].buf[DATA_G0 + 8192 + 100] ^= 0xFF;
	CHECK(sspaces_writer_read(w, 8192, back, 512, &err) == -EIO);
	CHECK(sspaces_writer_read_copy(w, 0, 8192, back, 512, &err) == 0 &&
	      back[100] == data[100]);
	CHECK(sspaces_writer_read_copy(w, 1, 8192, back, 512, &err) == 0 &&
	      back[100] == (u8)(data[100] ^ 0xFF));
	/* a view never writes: the damage is still there */
	CHECK(im[1].buf[DATA_G0 + 8192 + 100] == (u8)(data[100] ^ 0xFF));
	/* no copy 2; past the end */
	CHECK(sspaces_writer_read_copy(w, 2, 0, back, 512, &err) == -EINVAL);
	CHECK(sspaces_writer_read_copy(w, 0, UNIT, back, 512, &err) ==
	      -EINVAL);
	/* a failed write: its group is suspect, every view read EIO */
	rw[1].size = DATA_G0;
	CHECK(sspaces_write(w, 0, data, 512, 0, &err) == -EIO);
	rw[1].size = IMG;
	CHECK(sspaces_writer_read_copy(w, 0, 4096, back, 512, &err) == -EIO);
	CHECK(sspaces_writer_read_copy(w, 1, 0, back, 512, &err) == -EIO);
	sspaces_writer_close(w, &err);
out:
	sspaces_free(wset);
	free_images();
	/* a simple space has no copies to view */
	r_base(25);
	r_space(sp(100, 2, 1, 1, 2, 2 * UNIT, 0));
	r_ext(100, 0, 0, 0, 0, 1, 1);
	r_ext(100, 0, 1, 0, 1, 1, 1);
	images();
	CHECK(wopen(&w, 0) == 0);
	if (w) {
		CHECK(sspaces_writer_read_copy(w, 0, 0, back, 512, &err) ==
		      -EINVAL);
		CHECK(sspaces_writer_close(w, &err) == 0);
	}
	sspaces_free(wset);
	free_images();
}

static void test_source_copy(void)
{
	static const u64 e[2] = { 0, 0 };
	struct sspaces_writer *w = NULL;
	char line[256];
	u8 want;

	/* a difference on copy 0; --compare-copies --source-copy 1 */
	r_mirror(27, 3);
	r_table_ext(101);
	images();
	im[1].buf[DATA_G0 + 4096] = 0x42;	/* copy 1 holds 0x42 */
	im[0].buf[DATA_G0 + 4096] = 0x17;	/* copy 0 holds 0x17 */
	CHECK(wopen_flags(&w, 0, SSPACES_WRITE_COMPARE |
			  SSPACES_WRITE_SOURCE(1)) == 0);
	if (w) {
		CHECK(im[0].buf[DATA_G0 + 4096] == 0x42 &&
		      im[1].buf[DATA_G0 + 4096] == 0x42);
		CHECK(sspaces_writer_report(w, line, sizeof(line)) > 0 &&
		      strstr(line, "comparison from copy 1") &&
		      strstr(line, "copy 0: 1 ranges"));
		sspaces_writer_close(w, NULL);
	}
	sspaces_free(wset);
	free_images();
	/* marks: their resync takes the source copy too (FR-044, OQ-16) */
	images();
	bi_drt_slot(&im[0], SLOT_A, e, 2, 0, NULL);
	im[1].buf[DATA_G0 + 8] = 0x66;
	CHECK(wopen_flags(&w, 0, SSPACES_WRITE_COMPARE |
			  SSPACES_WRITE_SOURCE(1)) == 0);
	if (w) {
		CHECK(im[0].buf[DATA_G0 + 8] == 0x66);
		CHECK(sspaces_writer_report(w, line, sizeof(line)) > 0 &&
		      strstr(line, "resync of the marks and comparison from copy 1"));
		sspaces_writer_close(w, NULL);
	}
	sspaces_free(wset);
	free_images();
	/* without a source copy the marks still resync from copy 0 */
	images();
	bi_drt_slot(&im[0], SLOT_A, e, 2, 0, NULL);
	im[1].buf[DATA_G0 + 8] = 0x66;
	want = im[0].buf[DATA_G0 + 8];
	CHECK(wopen(&w, 0) == 0);
	if (w) {
		CHECK(im[1].buf[DATA_G0 + 8] == want);
		sspaces_writer_close(w, NULL);
	}
	sspaces_free(wset);
	free_images();
	/* a source copy out of range, or without the comparison: refused */
	images();
	CHECK(wopen_flags(&w, 0, SSPACES_WRITE_COMPARE |
			  SSPACES_WRITE_SOURCE(2)) == -EINVAL);
	sspaces_free(wset);
	CHECK(wopen_flags(&w, 0, SSPACES_WRITE_SOURCE(1)) == -EINVAL);
	sspaces_free(wset);
	free_images();
}

int main(void)
{
	int i;

	guid_fill(pool_g, 1);
	for (i = 0; i < 4; i++)
		guid_fill(drv[i], (uint8_t)(10 + i));
	for (i = 0; i < 8; i++)
		guid_fill(sg[i], (uint8_t)(40 + i));
	RUN(test_granted);
	RUN(test_layout);
	RUN(test_children);
	RUN(test_slots);
	RUN(test_members_copies);
	RUN(test_resync);
	RUN(test_resync_flush);
	RUN(test_writer_mirror);
	RUN(test_writer_failure);
	RUN(test_writer_three);
	RUN(test_writer_simple);
	RUN(test_replay);
	RUN(test_check_report);
	RUN(test_writer_table);
	RUN(test_dry_view);
	RUN(test_views);
	RUN(test_source_copy);
	TEST_DONE("rwcheck_test");
}
