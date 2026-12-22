// SPDX-License-Identifier: GPL-2.0-only
/*
 * fuzz_view.c - libFuzzer harness for the per-copy view's read path (spec
 * 005 FR-080 to FR-088): what dm-sspaces' sspaces-copy target does for a
 * read, ssc_drt_suspect() first (a suspect group fails), then
 * ssc_read_copy() of one copy.
 *
 * Input: a table line's arguments (after "0 <sectors> sspaces") up to the
 * first newline, then control bytes:
 *   [0]     flags: bit 0 members are noise from the input's tail (else
 *           the model below), bit 1 one member fails every read, bit 2
 *           the first suspect group is made suspect by a failed write
 *           (want, select, done, write_begin, write_end with an error)
 *   [1]     the failing member
 *   [2] [3] a copy and a group whose bytes differ from the other copies
 *   [4..11] the suspect groups (bit i: the i-th group of the table)
 *   then up to 6 reads of 8 bytes: copy, offset (4 bytes, in 512-byte
 *   sectors, modulo the space), length (3 bytes, at most 64 KiB)
 *   the rest: the noise members' bytes.
 *
 * The model: a member byte at an offset inside an extent is f() of the
 * space offset it holds, XOR 0x5a in the flipped copy and group; so a
 * view read that succeeds must return exactly that (zeros for a group a
 * thin space has not allocated). Checked as well: a version 2 read with
 * no failing member succeeds, ssc_drt_suspect() agrees with the groups
 * this harness made suspect, a range reads as its two halves, a view
 * table line made from the parsed id parses back, and a copy past the
 * space's copies is refused.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "sspaces_core.h"

/* the space's allocation unit, 256 MiB (the table's vunit counts these) */
#define FV_UNIT		(256ULL << 20)
#define FV_MAXLEN	(64U << 10)

static const struct ssc_space *g_sp;
static const u8 *g_tail;
static size_t g_tlen;
static int g_noise, g_model, g_failing = -1;
static u32 g_flip_copy = ~0U;
static u64 g_flip_group = ~0ULL;
static u8 buf_a[FV_MAXLEN], buf_b[FV_MAXLEN];

static u8 model(u64 x)
{
	return (u8)((x * 31 >> 3) ^ (x >> 13));
}

/* the extent of member @m that holds member offset @o, or NULL */
static const struct ssc_extent *holder(u32 m, u64 o)
{
	u64 elen = g_sp->group_bytes / (g_sp->columns ? g_sp->columns : 1);
	u32 i;

	for (i = 0; i < g_sp->n_ext; i++) {
		const struct ssc_extent *e = &g_sp->ext[i];

		if (e->member == m && o >= e->off && o - e->off < elen)
			return e;
	}
	return NULL;
}

static int fake_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	u64 elen = g_sp->group_bytes / (g_sp->columns ? g_sp->columns : 1);
	const struct ssc_extent *e = NULL;
	u8 *p = buf;
	size_t i;

	(void)ctx;
	if (member >= g_sp->n_members || len > FV_MAXLEN)
		abort();	/* a member the table has not; or a huge read */
	if ((int)member == g_failing)
		return -5;
	for (i = 0; i < len; i++) {
		u64 o = off + i;

		if (g_noise) {
			p[i] = g_tlen ? g_tail[(o + member * 131) % g_tlen] : 0;
			continue;
		}
		/* one column: an extent holds one group's bytes in order */
		if (!e || o < e->off || o - e->off >= elen)
			e = holder(member, o);
		if (!e) {
			p[i] = 0xa5;	/* no extent: never in a view's read */
			continue;
		}
		p[i] = model(e->vunit * FV_UNIT + (o - e->off));
		if (e->copy == g_flip_copy &&
		    e->vunit * FV_UNIT / g_sp->group_bytes == g_flip_group)
			p[i] ^= 0x5a;
	}
	return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* is the group of space offset @x allocated (an extent with its vunit) */
static int allocated(u64 x)
{
	u64 v = x / g_sp->group_bytes * (g_sp->group_bytes / FV_UNIT);
	u32 i;

	for (i = 0; i < g_sp->n_ext; i++)
		if (g_sp->ext[i].vunit == v)
			return 1;
	return 0;
}

/* model mode: a successful read of copy @c equals the model */
static void check_bytes(u32 c, u64 off, const u8 *b, size_t len)
{
	size_t i;
	u64 grp = ~0ULL;
	int alloc = 0;

	for (i = 0; i < len; i++) {
		u64 x = off + i;
		u8 want = 0;

		if (x / g_sp->group_bytes != grp) {
			grp = x / g_sp->group_bytes;
			alloc = allocated(x);
		}
		if (alloc) {
			want = model(x);
			if (c == g_flip_copy && x / g_sp->group_bytes == g_flip_group)
				want ^= 0x5a;
		}
		if (b[i] != want)
			abort();	/* a view gave bytes not of its copy */
	}
}

/* the view line of copy @c parses back to the instance's id and @c */
static void check_line(const struct ssc_space *sp, u32 c)
{
	char hex[2 * SSC_ID_LEN + 1], cs[12], err[160];
	char *argv[3] = { "1", hex, cs };
	u8 id[SSC_ID_LEN];
	u32 copy, k;

	for (k = 0; k < SSC_ID_LEN; k++)
		snprintf(hex + 2 * k, 3, "%02x", sp->id[k]);
	snprintf(cs, sizeof(cs), "%u", c);
	if (ssc_parse_copy(3, argv, id, &copy, err, sizeof(err)) ||
	    memcmp(id, sp->id, SSC_ID_LEN) || copy != c)
		abort();
}

/* @sus: the groups (indices) made suspect; the range check agrees */
static void check_suspect(const struct ssc_drt *drt, const struct ssc_space *sp,
			  const u8 *sus, u64 off, u64 len)
{
	u64 first = off / sp->group_bytes, last;
	bool want = false;
	u32 i;

	if (!len)
		return;
	last = (off + len - 1) / sp->group_bytes;
	for (i = 0; i < drt->n_groups && i < 64; i++) {
		u64 g = drt->grp[i].vunit * FV_UNIT / sp->group_bytes;

		if (sus[i] && g >= first && g <= last)
			want = true;
	}
	if (ssc_drt_suspect(drt, sp, off, len) != want)
		abort();
}

/* one view read of copy @c as the target does it; 0 read, 1 refused, -1 EIO */
static int view_read(const struct ssc_space *sp, const struct ssc_drt *drt,
		     u32 c, u64 off, u8 *b, size_t len)
{
	struct ssc_io io = { fake_read, NULL };
	char err[256];

	if (drt && ssc_drt_suspect(drt, sp, off, len))
		return 1;
	return ssc_read_copy(sp, &io, c, off, b, len, err, sizeof(err)) ? -1 : 0;
}

static void reads(const struct ssc_space *sp, const struct ssc_drt *drt,
		  const u8 *sus, const u8 *ctl, size_t nctl)
{
	struct ssc_io io = { fake_read, NULL };
	char err[256];
	size_t r;

	for (r = 0; r + 8 <= nctl && r < 6 * 8; r += 8) {
		u32 c = ctl[r] % (sp->copies + 1);
		u64 off = ((u64)ctl[r + 1] | (u64)ctl[r + 2] << 8 |
			   (u64)ctl[r + 3] << 16 | (u64)ctl[r + 4] << 24) * 512 %
			  sp->size;
		size_t len = (ctl[r + 5] | ctl[r + 6] << 8 | ctl[r + 7] << 16) %
			     (FV_MAXLEN + 1), a;
		int ra, rb, rc;

		if (len > sp->size - off)
			len = (size_t)(sp->size - off);
		/* a copy the space has not: refused, whatever the range */
		if (c >= sp->copies) {
			if (ssc_read_copy(sp, &io, c, off, buf_a, len, err,
					  sizeof(err)) != -EINVAL)
				abort();
			continue;
		}
		if (drt)
			check_suspect(drt, sp, sus, off, len);
		ra = view_read(sp, drt, c, off, buf_a, len);
		if (ra == 0 && g_model)
			check_bytes(c, off, buf_a, len);
		/* version 2, no failing member, not suspect: must read */
		if (ra < 0 && g_model && g_failing < 0) {
			u64 x;

			for (x = off - off % sp->group_bytes; x < off + len;
			     x += sp->group_bytes)
				if (!allocated(x) && !sp->thin)
					break;
			if (x >= off + len)
				abort();	/* a view read failed for no reason */
		}
		/* the range reads as its two halves (without the suspect
		 * check: halves may differ in that)
		 */
		if (len < 2 || ra == 1)
			continue;
		a = (size_t)ctl[r + 5] % len;
		rb = ssc_read_copy(sp, &io, c, off, buf_b, a, err, sizeof(err));
		rc = ssc_read_copy(sp, &io, c, off + a, buf_b + a, len - a, err,
				   sizeof(err));
		if (!ra != (!rb && !rc) || (!ra && memcmp(buf_a, buf_b, len)))
			abort();
	}
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	const u8 *nl = memchr(data, '\n', size), *ctl;
	char *text = NULL, *tok, *save = NULL, **argv = NULL, err[256];
	struct ssc_space sp;
	struct ssc_drt drt, *d = NULL;
	u8 sus[64] = { 0 };
	unsigned int argc = 0;
	size_t tlen, nctl;
	u32 i, c;

	if (!nl || size > (1U << 20))
		return 0;
	tlen = (size_t)(nl - data);
	ctl = nl + 1;
	nctl = size - tlen - 1;
	if (nctl < 12)
		return 0;
	text = malloc(tlen + 1);
	argv = malloc((tlen / 2 + 2) * sizeof(*argv));
	if (!text || !argv)
		goto out;
	memcpy(text, data, tlen);
	text[tlen] = 0;
	for (tok = strtok_r(text, " \t\r", &save); tok;
	     tok = strtok_r(NULL, " \t\r", &save))
		argv[argc++] = tok;
	if (ssc_parse(&sp, argc, argv, err, sizeof(err)))
		goto out;
	g_sp = &sp;
	g_noise = ctl[0] & 1;
	/*
	 * the content model needs what a version 2 table guarantees: every
	 * member present, extents in step and not overlapping, one column
	 */
	g_model = !g_noise && sp.version == SSC_TABLE_VERSION_RW &&
		  sp.columns == 1;
	g_failing = ctl[0] & 2 ? (int)(ctl[1] % (sp.n_members + 1)) : -1;
	if (g_failing == (int)sp.n_members)
		g_failing = -1;
	g_flip_copy = ctl[2] % (SSC_MAX_COPIES + 1);
	g_flip_group = ctl[3];
	g_tail = ctl + 12 + 48 < ctl + nctl ? ctl + 12 + 48 : NULL;
	g_tlen = g_tail ? nctl - 12 - 48 : 0;
	if (sp.res != SSC_MIRROR || sp.n_ov) {
		/* no views of these: every copy refused */
		struct ssc_io io = { fake_read, NULL };

		for (c = 0; c <= SSC_MAX_COPIES; c++)
			if (ssc_read_copy(&sp, &io, c, 0, buf_a, 512, err,
					  sizeof(err)) != -EINVAL)
				abort();
		goto free_sp;
	}
	if (sp.version == SSC_TABLE_VERSION_RW) {
		for (c = 0; c < SSC_MAX_COPIES; c++)
			check_line(&sp, c);
		if (sp.n_drt && !ssc_drt_init(&drt, &sp))
			d = &drt;
	}
	if (d) {
		int first = -1;

		for (i = 0; i < d->n_groups && i < 64; i++)
			if (ctl[4 + i / 8] >> (i % 8) & 1) {
				sus[i] = 1;
				if (first < 0)
					first = (int)i;
				else
					ssc_drt_set_suspect(d, i);
			}
		/* the first: through a failed write, as the target's path */
		if (first >= 0 && ctl[0] & 4) {
			if (ssc_drt_want(d, (u32)first) == 1) {
				if (ssc_drt_select(d, SSC_DRT_MARK))
					abort();
				ssc_drt_done(d, 0);
			}
			if (ssc_drt_write_begin(d, (u32)first))
				abort();	/* marked and durable: may write */
			ssc_drt_write_end(d, (u32)first, -5);
			if (ssc_drt_write_begin(d, (u32)first) != -EIO)
				abort();	/* FR-037: no write after a failure */
		} else if (first >= 0) {
			ssc_drt_set_suspect(d, (u32)first);
		}
		for (c = 0, i = 0; i < d->n_groups && i < 64; i++)
			c += sus[i];
		if (ssc_drt_n_suspect(d) != c)
			abort();
	}
	reads(&sp, d, sus, ctl + 12, nctl - 12);
	if (d)
		ssc_drt_free(d);
free_sp:
	ssc_free(&sp);
	g_sp = NULL;
out:
	free(text);
	free(argv);
	return 0;
}
