// SPDX-License-Identifier: GPL-2.0-only
/*
 * write_test.c - the write plan of the shared core (spec 005, FR-021 to
 * FR-023): the pieces of a range per column and copy for simple spaces
 * of several columns and for two-way and three-way mirrors, checked
 * against the placement of F-MAP-003 and by reading every write back
 * through ssc_read(); thin spaces fail writes into groups without
 * extents with ENOSPC before anything is planned. Invented layouts and
 * data only.
 */
#include <string.h>
#include "sspaces_int.h"
#include "sspaces_core.h"
#include "test.h"

#define UNIT_BYTES	(256ULL << 20)
#define IL		4096U
#define PAGE		4096U
#define MAX_PAGES	512U
#define MAX_PIECES	256U

/* sparse members in memory: pages written, every other byte zero */
struct mpage {
	u32 member;
	u64 idx;
	u8 data[PAGE];
};

static struct mpage pages[MAX_PAGES];
static u32 n_pages;

static u8 *page_of(u32 member, u64 idx, bool make)
{
	u32 i;

	for (i = 0; i < n_pages; i++)
		if (pages[i].member == member && pages[i].idx == idx)
			return pages[i].data;
	if (!make || n_pages == MAX_PAGES)
		return NULL;
	pages[n_pages].member = member;
	pages[n_pages].idx = idx;
	memset(pages[n_pages].data, 0, PAGE);
	return pages[n_pages++].data;
}

static int mem_write(u32 member, u64 off, const u8 *src, size_t len)
{
	while (len) {
		size_t in = off % PAGE, n = PAGE - in;
		u8 *p = page_of(member, off / PAGE, true);

		if (!p)
			return -ENOMEM;
		if (n > len)
			n = len;
		memcpy(p + in, src, n);
		src += n;
		off += n;
		len -= n;
	}
	return 0;
}

static int mem_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	u8 *dst = buf;

	(void)ctx;
	while (len) {
		size_t in = off % PAGE, n = PAGE - in;
		u8 *p = page_of(member, off / PAGE, false);

		if (n > len)
			n = len;
		if (p)
			memcpy(dst, p + in, n);
		else
			memset(dst, 0, n);
		dst += n;
		off += n;
		len -= n;
	}
	return 0;
}

static struct ssc_extent ext_buf[64];

/*
 * a space of @groups groups (those with bit g of @alloc set exist), each
 * column of copy c of group g on member (column * copies + c) % members,
 * at a member offset of its own
 */
static void space(struct ssc_space *sp, u32 res, u32 columns, u32 copies,
		  u32 groups, u32 alloc, u32 members)
{
	u32 g, col, c, n = 0;

	memset(sp, 0, sizeof(*sp));
	sp->res = res;
	sp->columns = columns;
	sp->copies = copies;
	sp->redundancy = copies - 1;
	sp->interleave = IL;
	sp->group_bytes = columns * UNIT_BYTES;
	sp->size = groups * sp->group_bytes;
	sp->thin = alloc != (1U << groups) - 1;
	sp->n_members = members;
	for (g = 0; g < groups; g++) {
		if (!(alloc >> g & 1))
			continue;
		for (col = 0; col < columns; col++)
			for (c = 0; c < copies; c++)
				ext_buf[n++] = (struct ssc_extent){
					(u64)g * columns, col, c,
					(col * copies + c) % members,
					(0x10ULL + n) * UNIT_BYTES, 0 };
	}
	sp->n_ext = n;
	sp->ext = ext_buf;
}

static const struct ssc_extent *ext_at(const struct ssc_space *sp,
				       u64 vunit, u32 col, u32 copy)
{
	u32 i;

	for (i = 0; i < sp->n_ext; i++)
		if (sp->ext[i].vunit == vunit && sp->ext[i].column == col &&
		    sp->ext[i].copy == copy)
			return &sp->ext[i];
	return NULL;
}

/*
 * plan [off, off + len), check every piece against F-MAP-003 by hand,
 * write invented bytes through the plan and read them back with ssc_read()
 */
static void plan_and_read(const struct ssc_space *sp, u64 off, size_t len)
{
	static struct ssc_wpiece pc[MAX_PIECES];
	static u8 data[64 * 1024], back[64 * 1024];
	struct ssc_io io = { mem_read, NULL };
	struct ssc_scratch scr;
	char err[128];
	u64 b = 0, x;
	u32 n, i, c, total = 0;

	CHECK(len <= sizeof(data));
	for (i = 0; i < len; i++)
		data[i] = (u8)((off + i) * 31 + 7);
	CHECK(ssc_write_plan_max(sp, len) <= MAX_PIECES);
	CHECK(ssc_write_plan(sp, off, len, pc, MAX_PIECES, &n, err,
			     sizeof(err)) == 0);
	CHECK(n <= ssc_write_plan_max(sp, len));
	for (i = 0; i < n; i += sp->copies) {
		u64 v = off + b, k, in, coff;
		u32 col;

		x = v % sp->group_bytes;
		k = x / IL;
		in = x % IL;
		col = (u32)(k % sp->columns);
		coff = k / sp->columns * IL + in;
		for (c = 0; c < sp->copies; c++) {
			const struct ssc_wpiece *p = &pc[i + c];
			const struct ssc_extent *e =
				ext_at(sp, v / sp->group_bytes * sp->columns,
				       col, c);

			CHECK(i + c < n && e);
			if (!e || i + c >= n)
				return;
			CHECK(p->vunit == e->vunit && p->column == col &&
			      p->copy == c && p->member == e->member &&
			      p->off == e->off + coff && p->boff == b);
			CHECK(p->len == (IL - in < len - b ? IL - in : len - b));
			CHECK(!mem_write(p->member, p->off, data + p->boff,
					 p->len));
		}
		/* every copy of the piece on a member of its own */
		for (c = 1; c < sp->copies; c++)
			CHECK(pc[i + c].member != pc[i].member);
		b += pc[i].len;
		total += pc[i].len;
	}
	CHECK(total == len);
	CHECK(ssc_scratch_init(&scr, sp) == 0);
	memset(back, 0, sizeof(back));
	CHECK(ssc_read(sp, &io, &scr, off, back, len, err, sizeof(err)) == 0);
	CHECK(!memcmp(back, data, len));
	ssc_scratch_free(&scr);
}

static void ranges(const struct ssc_space *sp)
{
	char err[128];
	struct ssc_space v = *sp;

	CHECK(ssc_validate(&v, err, sizeof(err)) == 0);
	n_pages = 0;
	plan_and_read(&v, 0, IL);			/* one whole piece */
	plan_and_read(&v, 6144, IL);			/* across two columns */
	plan_and_read(&v, 3 * IL + 100, 40000);		/* several rows */
	if (v.size > v.group_bytes)			/* across groups */
		plan_and_read(&v, v.group_bytes - 10000, 30000);
	plan_and_read(&v, v.size - 512, 512);		/* the last sector */
	plan_and_read(&v, 12345, 1);
}

static void test_simple(void)
{
	struct ssc_space sp;
	struct ssc_wpiece pc[8];
	char err[128];
	u32 n;

	/* three columns, two groups, every column on a member of its own */
	space(&sp, SSC_SIMPLE, 3, 1, 2, 3, 3);
	ranges(&sp);
	/* F-MAP-003 by hand: byte 6144 is in piece 1, column 1, at 2048 */
	CHECK(ssc_write_plan(&sp, 6144, IL, pc, 8, &n, err, sizeof(err)) == 0);
	CHECK(n == 2);
	CHECK(pc[0].column == 1 && pc[0].off == ext_buf[1].off + 2048 &&
	      pc[0].len == 2048 && pc[0].boff == 0);
	CHECK(pc[1].column == 2 && pc[1].off == ext_buf[2].off &&
	      pc[1].len == 2048 && pc[1].boff == 2048);
	/* the fourth piece wraps to column 0, second row */
	CHECK(ssc_write_plan(&sp, 3 * IL, 1, pc, 8, &n, err, sizeof(err)) == 0);
	CHECK(n == 1 && pc[0].column == 0 && pc[0].off == ext_buf[0].off + IL);
	/* four columns on two members */
	space(&sp, SSC_SIMPLE, 4, 1, 1, 1, 2);
	ranges(&sp);
	/* one column */
	space(&sp, SSC_SIMPLE, 1, 1, 3, 7, 1);
	ranges(&sp);
	/* nothing to write */
	CHECK(ssc_write_plan(&sp, 0, 0, pc, 8, &n, err, sizeof(err)) == 0);
	CHECK(n == 0);
}

static void test_mirror(void)
{
	struct ssc_space sp;
	struct ssc_wpiece pc[8];
	char err[128];
	u32 n;

	/* two-way, two columns, on four members */
	space(&sp, SSC_MIRROR, 2, 2, 2, 3, 4);
	ranges(&sp);
	CHECK(ssc_write_plan(&sp, IL + 10, 20, pc, 8, &n, err,
			     sizeof(err)) == 0);
	CHECK(n == 2 && pc[0].copy == 0 && pc[1].copy == 1 &&
	      pc[0].column == 1 && pc[1].column == 1 &&
	      pc[0].off == ext_at(&sp, 0, 1, 0)->off + 10 &&
	      pc[1].off == ext_at(&sp, 0, 1, 1)->off + 10 &&
	      pc[0].boff == 0 && pc[1].boff == 0);
	/* two-way, one column, on two members */
	space(&sp, SSC_MIRROR, 1, 2, 3, 7, 2);
	ranges(&sp);
	/* three-way, one column and three columns */
	space(&sp, SSC_MIRROR, 1, 3, 2, 3, 3);
	ranges(&sp);
	space(&sp, SSC_MIRROR, 3, 3, 2, 3, 5);
	ranges(&sp);
	CHECK(ssc_write_plan(&sp, 0, 1, pc, 8, &n, err, sizeof(err)) == 0);
	CHECK(n == 3 && pc[0].copy == 0 && pc[1].copy == 1 &&
	      pc[2].copy == 2);
}

static void test_thin(void)
{
	struct ssc_space sp;
	static struct ssc_wpiece pc[MAX_PIECES];
	char err[128];
	u32 n;

	/* thin simple, two columns, groups 0 and 2 of 3 allocated */
	space(&sp, SSC_SIMPLE, 2, 1, 3, 5, 2);
	CHECK(sp.thin);
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	n = 99;
	CHECK(ssc_write_plan(&sp, sp.group_bytes + 4096, 512, pc, MAX_PIECES,
			     &n, err, sizeof(err)) == -ENOSPC);
	CHECK(n == 0);
	/* any part outside allocated groups fails the whole request */
	CHECK(ssc_write_plan(&sp, sp.group_bytes - 512, 1024, pc, MAX_PIECES,
			     &n, err, sizeof(err)) == -ENOSPC);
	CHECK(n == 0);
	CHECK(ssc_write_plan(&sp, 2 * sp.group_bytes - 512, 1024, pc,
			     MAX_PIECES, &n, err, sizeof(err)) == -ENOSPC);
	CHECK(n == 0);
	/* inside allocated groups: written and read back */
	n_pages = 0;
	plan_and_read(&sp, 0, 20000);
	plan_and_read(&sp, 2 * sp.group_bytes + 777, 9000);
	/* thin two-way and three-way mirrors */
	space(&sp, SSC_MIRROR, 1, 2, 3, 6, 2);
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	CHECK(ssc_write_plan(&sp, 100, 100, pc, MAX_PIECES, &n, err,
			     sizeof(err)) == -ENOSPC);
	n_pages = 0;
	plan_and_read(&sp, 2 * sp.group_bytes - 512, 1024);
	space(&sp, SSC_MIRROR, 2, 3, 2, 1, 6);
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	CHECK(ssc_write_plan(&sp, sp.size - 1, 1, pc, MAX_PIECES, &n, err,
			     sizeof(err)) == -ENOSPC);
	n_pages = 0;
	plan_and_read(&sp, 5000, 5000);
}

static void test_refused(void)
{
	struct ssc_space sp;
	struct ssc_wpiece pc[8];
	char err[128];
	u32 n;

	space(&sp, SSC_MIRROR, 2, 2, 1, 1, 4);
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	/* past the end */
	CHECK(ssc_write_plan(&sp, sp.size, 1, pc, 8, &n, err,
			     sizeof(err)) == -EINVAL);
	CHECK(ssc_write_plan(&sp, sp.size - 1, 2, pc, 8, &n, err,
			     sizeof(err)) == -EINVAL);
	/* the piece array too small */
	CHECK(ssc_write_plan(&sp, 0, 3 * IL, pc, 4, &n, err,
			     sizeof(err)) == -EINVAL);
	/* a missing member or an extent not in step */
	ext_buf[1].member = SSC_NO_MEMBER;
	CHECK(ssc_write_plan(&sp, 0, 1, pc, 8, &n, err, sizeof(err)) == -EIO);
	ext_buf[1].member = 1;
	ext_buf[1].state = SSC_NOT_IN_STEP;
	CHECK(ssc_write_plan(&sp, 0, 1, pc, 8, &n, err, sizeof(err)) == -EIO);
	ext_buf[1].state = SSC_IN_STEP;
	CHECK(ssc_write_plan(&sp, 0, 1, pc, 8, &n, err, sizeof(err)) == 0);
	/* parity, and an overlay */
	sp.res = SSC_PARITY;
	CHECK(ssc_write_plan(&sp, 0, 1, pc, 8, &n, err,
			     sizeof(err)) == -EINVAL);
	sp.res = SSC_MIRROR;
	sp.n_ov = 1;
	CHECK(ssc_write_plan(&sp, 0, 1, pc, 8, &n, err,
			     sizeof(err)) == -EINVAL);
}

/* spec 005 T043: one copy of a range (FR-080), no comparison */
static void test_read_copy(void)
{
	static u8 a[3 * IL], b[3 * IL], back[3 * IL];
	struct ssc_io io = { mem_read, NULL };
	struct ssc_space sp;
	char err[128];
	u64 off;
	u32 i;

	/* two-way, one column, groups 0 and 2 of 3 (thin): members 0, 1 */
	space(&sp, SSC_MIRROR, 1, 2, 3, 5, 2);
	CHECK(ssc_validate(&sp, err, sizeof(err)) == 0);
	n_pages = 0;
	for (i = 0; i < sizeof(a); i++) {
		a[i] = (u8)(i + 1);
		b[i] = (u8)(i * 3 + 2);
	}
	/* different bytes per copy at the end of group 0 and in group 2 */
	off = sp.group_bytes - IL;
	CHECK(!mem_write(0, ext_at(&sp, 0, 0, 0)->off + UNIT_BYTES - IL, a, IL));
	CHECK(!mem_write(1, ext_at(&sp, 0, 0, 1)->off + UNIT_BYTES - IL, b, IL));
	CHECK(!mem_write(0, ext_at(&sp, 2, 0, 0)->off, a + IL, IL));
	CHECK(!mem_write(1, ext_at(&sp, 2, 0, 1)->off, b + IL, IL));
	/* group 0's end, then group 1 (unallocated: zeros) */
	CHECK(ssc_read_copy(&sp, &io, 1, off, back, 2 * IL, err,
			    sizeof(err)) == 0);
	CHECK(!memcmp(back, b, IL));
	for (i = IL; i < 2 * IL; i++)
		if (back[i]) {
			CHECK(!"thin zeros");
			break;
		}
	CHECK(ssc_read_copy(&sp, &io, 0, off, back, IL, err,
			    sizeof(err)) == 0 && !memcmp(back, a, IL));
	CHECK(ssc_read_copy(&sp, &io, 0, 2 * sp.group_bytes, back, IL, err,
			    sizeof(err)) == 0 && !memcmp(back, a + IL, IL));
	CHECK(ssc_read_copy(&sp, &io, 1, 2 * sp.group_bytes, back, IL, err,
			    sizeof(err)) == 0 && !memcmp(back, b + IL, IL));
	/* the compared read refuses the same range: the copies differ */
	{
		struct ssc_scratch scr;

		CHECK(ssc_scratch_init(&scr, &sp) == 0);
		CHECK(ssc_read(&sp, &io, &scr, off, back, IL, err,
			       sizeof(err)) == -EIO);
		ssc_scratch_free(&scr);
	}
	/* no copy 2 of a two-way mirror; past the end; a missing member */
	CHECK(ssc_read_copy(&sp, &io, 2, 0, back, 512, err, sizeof(err)) ==
	      -EINVAL);
	CHECK(ssc_read_copy(&sp, &io, 0, sp.size, back, 1, err,
			    sizeof(err)) == -EINVAL);
	ext_buf[1].member = SSC_NO_MEMBER;
	CHECK(ssc_read_copy(&sp, &io, 1, 0, back, 512, err, sizeof(err)) ==
	      -EIO);
	CHECK(ssc_read_copy(&sp, &io, 0, 0, back, 512, err, sizeof(err)) == 0);
	/* a simple space has no copies to view */
	space(&sp, SSC_SIMPLE, 2, 1, 1, 1, 2);
	CHECK(ssc_read_copy(&sp, &io, 0, 0, back, 512, err, sizeof(err)) ==
	      -EINVAL);
}

/* spec 005 T021: the version 2 table and its checks (FR-060, FR-062) */
#define V2_ID "00112233445566778899aabbccddeeff"
/* the layout's end: the logical sector size, the id, the members */
#define L512 " 0 512 " V2_ID " 2 a b "
#define L4096 " 0 4096 " V2_ID " 2 a b "
#define L1024 " 0 1024 " V2_ID " 2 a b "
#define L8192 " 0 8192 " V2_ID " 2 a b "
#define LNONE " 0 " V2_ID " 2 a b "
#define G64 "2 1 1 0 1 262144 268435456 %llu 0 512 " V2_ID
#define V2_OK "2 2 1 1 2 262144 268435456 268435456 0 512 " V2_ID " 2 a b " \
	"2 0 0 0 0 536870912 0 0 0 1 1 536870912 0 " \
	"2 0 0 268427264 z z 1 0 268427264 z z"
/* a simple space; the same with a table copy; a version 1 mirror */
#define V2_SIMPLE "2 1 1 0 1 262144 268435456 268435456 0 512 " V2_ID " 1 a 1 " \
	"0 0 0 0 536870912 0 0"
#define V2_SIMPLE_T "2 1 1 0 1 262144 268435456 268435456 0 512 " V2_ID " 1 a 1 " \
	"0 0 0 0 536870912 0 1 0 0 268427264 z z"
#define V1_MIRROR "1 2 1 1 2 262144 268435456 268435456 0 2 a - " \
	"2 0 0 0 0 536870912 0 0 0 1 1 536870912 0 0 0 -"

static int parse_str(const char *table, struct ssc_space *sp)
{
	static char buf[65536];
	static char *argv[1024];
	char *p, err[160];
	unsigned int argc = 0;
	int ret;

	snprintf(buf, sizeof(buf), "%s", table);
	for (p = strtok(buf, " "); p && argc < 1024; p = strtok(NULL, " "))
		argv[argc++] = p;
	ret = ssc_parse(sp, argc, argv, err, sizeof(err));
	if (ret && getenv("V2_VERBOSE"))
		fprintf(stderr, "     (%s)\n", err);
	return ret;
}

/* @table with the first @from replaced by @to; its parse result */
static int parse_with(const char *from, const char *to)
{
	static char t[4096];
	struct ssc_space sp;
	const char *at = strstr(V2_OK, from);
	int ret;

	if (!at)
		return 1;
	snprintf(t, sizeof(t), "%.*s%s%s", (int)(at - V2_OK), V2_OK, to,
		 at + strlen(from));
	ret = parse_str(t, &sp);
	if (!ret)
		ssc_free(&sp);
	return ret;
}

/* @V2_OK with two replacements; its parse result */
static int parse_with2(const char *f1, const char *t1, const char *f2,
		       const char *t2)
{
	static char a[4096], b[4096];
	struct ssc_space sp;
	const char *at = strstr(V2_OK, f1), *at2;
	int ret;

	if (!at)
		return 1;
	snprintf(a, sizeof(a), "%.*s%s%s", (int)(at - V2_OK), V2_OK, t1,
		 at + strlen(f1));
	at2 = strstr(a, f2);
	if (!at2)
		return 1;
	snprintf(b, sizeof(b), "%.*s%s%s", (int)(at2 - a), a, t2,
		 at2 + strlen(f2));
	ret = parse_str(b, &sp);
	if (!ret)
		ssc_free(&sp);
	return ret;
}

/* a per-copy view's table from a string; its parse result, @copy */
static int parse_copy_str(const char *table, u32 *copy, u8 *id)
{
	static char buf[256];
	char *argv[8], *p, err[128];
	unsigned int argc = 0;

	snprintf(buf, sizeof(buf), "%s", table);
	for (p = strtok(buf, " "); p && argc < 8; p = strtok(NULL, " "))
		argv[argc++] = p;
	return ssc_parse_copy(argc, argv, id, copy, err, sizeof(err));
}

/* FR-080, FR-081: a per-copy view's table, "1 <id> <copy>" */
static void test_table_copy(void)
{
	u8 id[SSC_ID_LEN];
	u32 copy = 9;

	CHECK(parse_copy_str("1 " V2_ID " 1", &copy, id) == 0);
	CHECK(copy == 1 && id[0] == 0x00 && id[15] == 0xff);
	CHECK(parse_copy_str("1 " V2_ID " 3", &copy, id) == -EINVAL);
	CHECK(parse_copy_str("1 0011 1", &copy, id) == -EINVAL);
	CHECK(parse_copy_str("2 " V2_ID " 1", &copy, id) == -EINVAL);
	CHECK(parse_copy_str("1 " V2_ID " 1 1", &copy, id) == -EINVAL);
	CHECK(parse_copy_str("1 " V2_ID, &copy, id) == -EINVAL);
}

static void test_table_v2(void)
{
	static char kept[2 * 8168 + 1], t[20000];
	struct ssc_space sp;
	unsigned int i;

	CHECK(parse_str(V2_OK, &sp) == 0);
	CHECK(sp.id[0] == 0x00 && sp.id[1] == 0x11 && sp.id[15] == 0xff);
	CHECK(sp.version == 2 && sp.lss == 512 && sp.n_drt == 2 &&
	      sp.drt[1].member == 1 &&
	      sp.drt[0].slot[1] == 268427264 && !sp.drt[0].kept[0]);
	ssc_free(&sp);
	/* kept bytes as hex: 8168 bytes exactly */
	for (i = 0; i < 2 * 8168; i++)
		kept[i] = "0123456789abcdef"[i % 16];
	snprintf(t, sizeof(t), "%.*s%s z 1 0 268427264 z z",
		 (int)(strstr(V2_OK, "z z 1") - V2_OK), V2_OK, kept);
	CHECK(parse_str(t, &sp) == 0);
	CHECK(sp.drt[0].kept[0] && sp.drt[0].kept[0][0] == 0x01 &&
	      sp.drt[0].kept[0][8167] == 0xef && !sp.drt[0].kept[1]);
	ssc_free(&sp);
	CHECK(parse_with("268427264 z z 1", "268427264 abcd z 1") == -EINVAL);
	CHECK(parse_with("268427264 z z 1", "268427264 zz z 1") == -EINVAL);
	/* FR-019: 512 or 4096 only; slots and extents on whole sectors */
	CHECK(parse_with(L512, L4096) == 0);
	CHECK(parse_with(L512, L1024) == -EINVAL);
	CHECK(parse_with(L512, L8192) == -EINVAL);
	CHECK(parse_with(L512, LNONE) == -EINVAL);
	/* FR-062: the instance id, exactly 32 lower-case hex digits */
	CHECK(parse_with(V2_ID, "00112233445566778899aabbccddeef") == -EINVAL);
	CHECK(parse_with(V2_ID, "00112233445566778899AABBCCDDEEFF") == -EINVAL);
	CHECK(parse_with(V2_ID, "0011223344556677889gaabbccddeeff") == -EINVAL);
	CHECK(parse_with(V2_ID " 2 a b", "2 a b") == -EINVAL);
	/* a slot 1 KiB past a 4 KiB boundary: fine for 512, not for 4096 */
	CHECK(parse_with("2 0 0 268427264", "2 0 0 268428288") == 0);
	CHECK(parse_with2(L512, L4096,
			  "2 0 0 268427264", "2 0 0 268428288") == -EINVAL);
	/* review m4: data extents on one member must not overlap */
	CHECK(parse_with("0 0 1 1 536870912 0", "0 0 1 0 536870912 0") ==
	      -EINVAL);
	CHECK(parse_with("0 0 1 1 536870912 0", "0 0 1 0 805306368 0") == 0);
	CHECK(parse_with("0 0 1 1 536870912 0", "0 0 1 0 805306304 0") ==
	      -EINVAL);
	/* 64 groups on one member in a scrambled order: apart, then not */
	{
		static char big[8192];
		size_t at;
		unsigned int g, k;

		for (k = 0; k < 2; k++) {
			at = (size_t)snprintf(big, sizeof(big),
					      G64 " 1 a 64",
					      64ULL << 28);
			for (g = 0; g < 64; g++)
				at += (size_t)snprintf(big + at, sizeof(big) - at,
						       " %u 0 0 0 %llu 0", g,
						       (2ULL + (g * 37 % 64) -
							(k && g == 63 ? 1 : 0)) << 28);
			snprintf(big + at, sizeof(big) - at, " 0");
			CHECK(parse_str(big, &sp) == (k ? -EINVAL : 0));
			if (!k)
				ssc_free(&sp);
		}
	}
	/* a missing member, an extent not in step, a missing copy */
	CHECK(parse_with(" a b ", " a - ") == -EINVAL);
	CHECK(parse_with("536870912 0 2", "536870912 1 2") == -EINVAL);
	CHECK(parse_with("2 0 0 0 0 536870912 0 0 0 1 1 536870912 0 ",
			 "1 0 0 0 0 536870912 0 ") == -EINVAL);
	/* table copies: not one per copy, a slot on data, slots overlapping */
	CHECK(parse_with("2 0 0 268427264 z z 1 0 268427264 z z",
			 "1 0 0 268427264 z z") == -EINVAL);
	CHECK(parse_with("2 0 0 268427264", "2 0 536870912 268427264") ==
	      -EINVAL);
	CHECK(parse_with("2 0 0 268427264", "2 0 0 4096") == -EINVAL);
	CHECK(parse_with("2 0 0 268427264", "2 0 1 268427264") == -EINVAL);
	CHECK(parse_with("z z 1 0 268427264 z z", "z z 1 0 268427264 z z 7") ==
	      -EINVAL);
	/* parity, and a mirror of two columns, refused in version 2 */
	CHECK(parse_with("2 2 1 1 2", "2 3 1 1 1") == -EINVAL);
	/* a simple space: no table copies */
	CHECK(parse_str(V2_SIMPLE, &sp) == 0);
	ssc_free(&sp);
	CHECK(parse_str(V2_SIMPLE_T, &sp) == -EINVAL);
	/* version 1 tables are unchanged: an overlay count, no table */
	CHECK(parse_str(V1_MIRROR, &sp) == 0);
	CHECK(sp.version == 1 && !sp.n_drt);
	ssc_free(&sp);
}

int main(void)
{
	RUN(test_simple);
	RUN(test_mirror);
	RUN(test_thin);
	RUN(test_refused);
	RUN(test_table_v2);
	RUN(test_table_copy);
	RUN(test_read_copy);
	TEST_DONE("write_test");
}
