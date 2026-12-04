// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_overlay.c - the newest writes of a parity space that its columns
 * do not hold yet (F-MAP-006): the parity journal of Server 2016 to 2022
 * and Windows 10 (F-MAP-010) and the write-back cache of Server 2025 and
 * Windows 11 (F-MAP-008), read into an overlay of the virtual disk.
 *
 * The overlay is a list of (virtual offset, length, source) in the order
 * the writes must be applied; the bytes stay in the journal or cache space
 * and are read when a read needs them. Every value is bounded before use;
 * a journal or cache that does not fit the facts refuses the space, since
 * its newer data could not be known (Principle II).
 *
 * Both are little-endian.
 */
#include <stdlib.h>
#include "sspaces_int.h"

#define SECTOR		512
#define LOG_CTRL	4096		/* each control copy: the first and last 4 KiB */
#define MAX_OVERLAY	BIT(24)		/* entries; a bound, not a fact */
#define MAX_ENTRY_SECT	8192		/* a journal entry: 4 MiB; a bound */

#define JR_CONTROL	2
#define JR_RECORD	3
#define JR_WRITE	6

static u16 le16(const u8 *p)
{
	return (u16)(p[0] | p[1] << 8);
}

static int add(struct ss_overlay *o, u64 voff, u32 len, u64 src, u64 seq,
	       u64 jentry, u32 jsect)
{
	struct ss_ov_entry *e;

	if (o->n == o->cap) {
		u32 ncap = o->cap ? o->cap * 2 : 256;

		if (o->cap >= MAX_OVERLAY)
			return -EOPNOTSUPP;
		e = realloc(o->e, (size_t)ncap * sizeof(*e));
		if (!e)
			return -ENOMEM;
		o->e = e;
		o->cap = ncap;
	}
	e = &o->e[o->n++];
	if (len > o->maxlen)
		o->maxlen = len;
	e->voff = voff;
	e->len = len;
	e->src = src;
	e->seq = seq;
	e->jentry = jentry;
	e->jsect = jsect;
	return 0;
}

/* --- the parity journal (F-MAP-010) --- */

/* restore the sector tails of an entry of @nsect sectors in place */
static int restore_tails(u8 *ent, u32 nsect)
{
	u32 i;

	if (0x60 + 2ULL * nsect > (u64)nsect * SECTOR)
		return -EINVAL;
	/* in sector order: the array may cross sector ends it restores */
	for (i = 0; i < nsect; i++) {
		u8 *tail = ent + (u64)(i + 1) * SECTOR - 2;
		const u8 *v = ent + 0x60 + 2 * i;
		u16 val = le16(v);

		tail[0] = (u8)val;
		tail[1] = (u8)(val >> 8);
	}
	return 0;
}

/* read and check the entry header at @off of the journal space */
static int jr_header(struct sspaces_reader *jr, u64 off, const u8 *guid,
		     u8 *h, struct sspaces_err *err)
{
	int ret = sspaces_read(jr, off, h, SECTOR, err);

	if (ret)
		return ret;
	if (memcmp(h, "SPACELOG", 8) || get_le32(h + 8) != 1 ||
	    get_le32(h + 12) != SECTOR)
		return -EINVAL;
	if (guid && memcmp(h + 0x10, guid, 16))
		return -EINVAL;
	if (get_le32(h + 0x30) == 0 || get_le32(h + 0x3C) != 0x60 ||
	    get_le32(h + 0x40) != ((0x60 + 2 * get_le32(h + 0x30) + 7) & ~7U))
		return -EINVAL;
	return 0;
}

/* read a whole entry of @nsect sectors at @off, tails restored */
static int jr_entry(struct sspaces_reader *jr, u64 off, u32 nsect, u8 *buf,
		    struct sspaces_err *err)
{
	int ret = sspaces_read(jr, off, buf, (size_t)nsect * SECTOR, err);

	if (ret)
		return ret;
	return restore_tails(buf, nsect);
}

struct jlog {
	u64 base;		/* journal offset of the log */
	u64 size;		/* its length */
	u8 guid[16];
	u64 first;		/* first live LSN */
	u64 next;		/* next LSN */
};

/* one log at @base: its current control entry */
static int jr_log(struct sspaces_reader *jr, u64 base, u64 room,
		  struct jlog *l, struct sspaces_err *err)
{
	u8 h[SECTOR], *c[2];
	u64 second, seq[2];
	int ret, i, ok[2] = { 0, 0 };

	ret = jr_header(jr, base, NULL, h, err);
	if (ret)
		return ret;
	c[0] = malloc(LOG_CTRL);
	c[1] = malloc(LOG_CTRL);
	if (!c[0] || !c[1]) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(l->guid, h + 0x10, 16);
	/* the first copy names the sector of the second */
	ret = -EINVAL;
	if (get_le32(h + 0x38) != JR_CONTROL ||
	    (u64)get_le32(h + 0x30) * SECTOR > LOG_CTRL)
		goto out;
	ret = jr_entry(jr, base, get_le32(h + 0x30), c[0], err);
	if (ret)
		goto out;
	/* the second copy's sector counts from the journal space's start */
	second = get_le64(c[0] + 0xB0);
	ret = -EINVAL;
	if (second < (base + LOG_CTRL) / SECTOR ||
	    second > (base + room - LOG_CTRL) / SECTOR)
		goto out;
	l->base = base;
	l->size = second * SECTOR + LOG_CTRL - base;
	ok[0] = 1;
	seq[0] = get_le64(c[0] + 0xA0);
	if (!jr_header(jr, second * SECTOR, l->guid, h, err) &&
	    get_le32(h + 0x38) == JR_CONTROL &&
	    (u64)get_le32(h + 0x30) * SECTOR <= LOG_CTRL &&
	    !jr_entry(jr, second * SECTOR, get_le32(h + 0x30), c[1], err)) {
		ok[1] = 1;
		seq[1] = get_le64(c[1] + 0xA0);
	}
	/* of the two copies the higher sequence is current */
	i = ok[1] && seq[1] > seq[0] ? 1 : 0;
	l->first = get_le64(c[i] + 0xB8);
	l->next = get_le64(c[i] + 0xC0);
	ret = 0;
out:
	free(c[0]);
	free(c[1]);
	return ret;
}

/* the kind 6 records of one log's live range, into the overlay */
static int jr_records(struct sspaces_reader *jr, const struct jlog *l,
		      const struct sspaces_space *s, struct ss_overlay *o,
		      struct sspaces_err *err)
{
	u64 n = s->columns, k = s->columns - s->redundancy;
	u64 lsn = l->first, il = s->interleave;
	const char *why = "";
	u8 h[SECTOR], *ent;
	int ret = 0;

	/* the wrap of a log is not described (F-MAP-010): refused */
	if (l->first >> 32 != l->next >> 32 || l->first > l->next)
		return ss_fail(err, -EOPNOTSUPP,
			       "space %s: journal live range wraps", s->name);
	ent = malloc((size_t)MAX_ENTRY_SECT * SECTOR);
	if (!ent)
		return -ENOMEM;
	while (lsn < l->next) {
		u64 sect = lsn & 0xFFFFFFFF, off = l->base + sect * SECTOR;
		u32 nsect, dlen, col, doff;
		u64 eoff, gstart, row, j, voff;
		const u8 *rec;

		ret = -EINVAL;
		why = "outside its log";
		if (sect < LOG_CTRL / SECTOR ||
		    off + SECTOR > l->base + l->size - LOG_CTRL)
			break;
		why = "header";
		ret = jr_header(jr, off, l->guid, h, err);
		if (ret)
			break;
		nsect = get_le32(h + 0x30);
		ret = -EINVAL;
		why = "LSN or length";
		if (get_le64(h + 0x28) != lsn || nsect > MAX_ENTRY_SECT ||
		    off + (u64)nsect * SECTOR > l->base + l->size - LOG_CTRL)
			break;
		if (get_le32(h + 0x38) != JR_RECORD) {
			ret = 0;
			lsn += nsect;
			continue;
		}
		ret = jr_entry(jr, off, nsect, ent, err);
		if (ret)
			break;
		ret = -EINVAL;
		why = "record header";
		rec = ent + get_le32(h + 0x40);
		if (get_le32(h + 0x40) + 0x50ULL > (u64)nsect * SECTOR ||
		    get_le64(rec) != lsn)
			break;
		if (get_le32(rec + 0x30) != JR_WRITE) {
			ret = 0;	/* kinds 3 and 0x105: nothing for the space */
			lsn += nsect;
			continue;
		}
		doff = get_le32(rec + 0x34);
		dlen = get_le32(rec + 0x38);
		col = get_le32(rec + 0x3C);
		eoff = get_le64(rec + 0x40);
		gstart = get_le64(rec + 0x48);
		why = "write bounds";
		if (!dlen || doff > (u64)nsect * SECTOR ||
		    dlen > (u64)nsect * SECTOR - doff || col >= n ||
		    eoff >= s->col_extent || dlen > il - eoff % il ||
		    gstart % (s->group_units * SSPACES_UNIT) ||
		    gstart >= s->size)
			break;
		/* F-MAP-010: the column holds logical piece (col - k r) mod n */
		row = eoff / il;
		j = ((u64)col + n - (k * row) % n) % n;
		if (j >= k) {
			ret = ss_fail(err, -EOPNOTSUPP,
				      "space %s: a journal write to a parity piece",
				      s->name);
			break;
		}
		voff = gstart + (row * k + j) * il + eoff % il;
		why = "virtual offset";
		if (voff > s->size || dlen > s->size - voff)
			break;
		ret = add(o, voff, dlen, off + doff, lsn, off, nsect);
		if (ret)
			break;
		lsn += nsect;
	}
	free(ent);
	if (ret == -EINVAL)
		return ss_fail(err, -EINVAL,
			       "space %s: damaged journal entry at LSN %llu (%s; live %llu to %llu)",
			       s->name, (unsigned long long)lsn, why,
			       (unsigned long long)l->first,
			       (unsigned long long)l->next);
	return ret;
}

static int ov_order(const void *a, const void *b)
{
	const struct ss_ov_entry *x = a, *y = b;

	if (x->voff != y->voff)
		return x->voff < y->voff ? -1 : 1;
	if (x->seq != y->seq)
		return x->seq < y->seq ? -1 : 1;
	return 0;
}

/**
 * ss_journal_load() - the live writes of a parity space's journal
 * @jr: a reader of the journal space (kind 3)
 * @s: the parity space
 * @o: the overlay to fill
 * @err: error
 *
 * Return: 0 or a negative errno (the space is then not read).
 */
int ss_journal_load(struct sspaces_reader *jr, const struct sspaces_space *s,
		    struct ss_overlay *o, struct sspaces_err *err)
{
	u64 base = 0, size = sspaces_reader_size(jr);
	u32 logs = 0, before;
	int ret;

	/*
	 * a journal has two logs; the second holds only stale bitmaps, never
	 * writes (F-MAP-010): log 1, at the start, is the one replayed
	 */
	memset(o, 0, sizeof(*o));
	o->journal = true;
	while (!logs && base + LOG_CTRL * 2 <= size) {
		struct jlog l;
		u8 h[8];

		ret = sspaces_read(jr, base, h, sizeof(h), err);
		if (ret)
			return ret;
		if (memcmp(h, "SPACELOG", 8))
			break;
		ret = jr_log(jr, base, size - base, &l, err);
		if (ret)
			return ret == -EINVAL ?
			       ss_fail(err, -EINVAL,
				       "space %s: damaged journal control entry at journal offset %llu (log %u)",
				       s->name, (unsigned long long)base,
				       logs + 1) : ret;
		before = o->n;
		ret = jr_records(jr, &l, s, o, err);
		if (ret)
			return ret;
		/* writes of two logs to the same bytes: no order is known */
		if (logs && o->n > before) {
			u32 i, j;

			for (i = 0; i < before; i++)
				for (j = before; j < o->n; j++)
					if (o->e[i].voff < o->e[j].voff +
					    o->e[j].len &&
					    o->e[j].voff < o->e[i].voff +
					    o->e[i].len)
						return ss_fail(err, -EOPNOTSUPP,
							       "space %s: two journal logs write the same bytes",
							       s->name);
		}
		logs++;
		base += l.size;
	}
	if (!logs)
		return ss_fail(err, -EINVAL, "space %s: journal has no log",
			       s->name);
	/* LSN order within a log is kept by seq; sort by offset for lookup */
	if (o->n)
		qsort(o->e, o->n, sizeof(*o->e), ov_order);
	return 0;
}

/* --- the write-back cache (F-MAP-008) --- */

struct line_map {
	u64 voff;
	u32 line;
	u32 nruns;
	u32 *runs;	/* pairs (first sector, count) of cached sectors */
};

/* decode a bitmap of @nsect sectors into runs of cached sectors */
static int bitmap_runs(u16 enc, const u8 *bm, u16 blen, u32 nsect,
		       u32 **runs, u32 *nruns)
{
	u32 *r = NULL, n = 0, s = 0, i;

	*runs = NULL;
	*nruns = 0;
	if (enc == 3) {
		r = malloc(2 * sizeof(*r));
		if (!r)
			return -ENOMEM;
		r[0] = 0;
		r[1] = nsect;
		*runs = r;
		*nruns = 1;
		return 0;
	}
	/* room for the runs the bitmap really holds, not for the worst case */
	if (enc == 1) {
		u32 cnt = 0;
		bool prev = false;

		if ((u64)blen * 8 < nsect)
			return -EINVAL;
		for (i = 0; i < nsect; i++) {
			bool set = bm[i / 8] & (1 << (i % 8));

			if (set && !prev)
				cnt++;
			prev = set;
		}
		r = malloc(((size_t)cnt + 1) * 2 * sizeof(*r));
	} else if (enc == 2) {
		r = malloc(((size_t)blen / 2 + 1) * 2 * sizeof(*r));
	} else {
		return -EINVAL;
	}
	if (!r)
		return -ENOMEM;
	if (enc == 1) {
		for (i = 0; i < nsect; i++) {
			bool set = bm[i / 8] & (1 << (i % 8));

			if (!set)
				continue;
			if (n && r[2 * (n - 1)] + r[2 * (n - 1) + 1] == i) {
				r[2 * (n - 1) + 1]++;
			} else {
				r[2 * n] = i;
				r[2 * n + 1] = 1;
				n++;
			}
		}
	} else if (enc == 2) {
		if (blen % 2)
			goto bad;
		for (i = 0; i < blen; i += 2) {
			u16 v = le16(bm + i);
			u32 len = v & 0x7FFF ? v & 0x7FFF : 32768;

			if (len > nsect - s)
				goto bad;
			if (v & 0x8000) {
				r[2 * n] = s;
				r[2 * n + 1] = len;
				n++;
			}
			s += len;
		}
		if (s != nsect)
			goto bad;
	} else {
		goto bad;
	}
	*runs = r;
	*nruns = n;
	return 0;
bad:
	free(r);
	return -EINVAL;
}

/*
 * the line map: entries in a dense array, found by line offset (hash 0) and
 * by line number (hash 1) through open-addressing tables of entry index + 1
 */
struct lmap {
	struct line_map *e;
	u32 n, alloc;
	u32 *h[2];
	u32 bits;
};

static u64 lm_key(const struct lmap *l, int w, u32 idx)
{
	return w ? l->e[idx].line : l->e[idx].voff;
}

static u32 lm_hash(u64 key, u32 bits)
{
	return (u32)((key * 0x9E3779B97F4A7C15ULL) >> (64 - bits));
}

/* the entry index with @key in table @w, or -1 */
static int64_t lm_find(const struct lmap *l, int w, u64 key)
{
	u32 mask, p;

	if (!l->bits)
		return -1;
	mask = (1U << l->bits) - 1;
	for (p = lm_hash(key, l->bits); l->h[w][p]; p = (p + 1) & mask)
		if (lm_key(l, w, l->h[w][p] - 1) == key)
			return l->h[w][p] - 1;
	return -1;
}

static void lm_hins(struct lmap *l, int w, u32 idx)
{
	u32 mask = (1U << l->bits) - 1;
	u32 p = lm_hash(lm_key(l, w, idx), l->bits);

	while (l->h[w][p])
		p = (p + 1) & mask;
	l->h[w][p] = idx + 1;
}

/* remove entry @idx from table @w (backward shift deletion) */
static void lm_hdel(struct lmap *l, int w, u32 idx)
{
	u32 mask = (1U << l->bits) - 1;
	u32 i = lm_hash(lm_key(l, w, idx), l->bits), j, k;

	while (l->h[w][i] != idx + 1)
		i = (i + 1) & mask;
	for (;;) {
		l->h[w][i] = 0;
		j = i;
		for (;;) {
			j = (j + 1) & mask;
			if (!l->h[w][j])
				return;
			k = lm_hash(lm_key(l, w, l->h[w][j] - 1), l->bits);
			if (i <= j ? (i < k && k <= j) : (i < k || k <= j))
				continue;
			break;
		}
		l->h[w][i] = l->h[w][j];
		i = j;
	}
}

/* room for one more entry in the array and both tables */
static int lm_reserve(struct lmap *l)
{
	u32 i, nb, *t0, *t1;

	if (l->n == l->alloc) {
		u32 na = l->alloc ? l->alloc * 2 : 16;
		struct line_map *m = realloc(l->e, (size_t)na * sizeof(*m));

		if (!m)
			return -ENOMEM;
		l->e = m;
		l->alloc = na;
	}
	if (l->bits && (u64)(l->n + 1) * 2 <= (1ULL << l->bits))
		return 0;
	nb = l->bits ? l->bits + 1 : 5;
	t0 = calloc((size_t)1 << nb, sizeof(*t0));
	t1 = calloc((size_t)1 << nb, sizeof(*t1));
	if (!t0 || !t1) {
		free(t0);
		free(t1);
		return -ENOMEM;
	}
	free(l->h[0]);
	free(l->h[1]);
	l->h[0] = t0;
	l->h[1] = t1;
	l->bits = nb;
	for (i = 0; i < l->n; i++) {
		lm_hins(l, 0, i);
		lm_hins(l, 1, i);
	}
	return 0;
}

/* apply the line entries of @buf (a checkpoint or a log page) to the map */
static int apply_entries(const u8 *buf, u64 len, u64 count, u32 nlines,
			 u32 nsect, u64 vsize, u32 line_size,
			 struct lmap *lm)
{
	u64 off = 0, i;
	int ret;

	for (i = 0; i < count; i++) {
		u64 voff;
		u32 line, k;
		int64_t j, o;
		u16 enc, blen;
		u64 elen;
		u32 *runs, nruns;
		bool isnew;

		if (off + 16 > len)
			return -EINVAL;
		voff = get_le64(buf + off) & ~(1ULL << 63);
		line = get_le32(buf + off + 8);
		enc = le16(buf + off + 12);
		blen = le16(buf + off + 14);
		elen = ((u64)blen + 0x17) & ~7ULL;
		if (off + 16 + blen > len || elen > len - off)
			return -EINVAL;
		/*
		 * the line may end past the space (its last, partial row:
		 * review L22), as long as no cached sector does (below)
		 */
		/* a line starts at a multiple of the line size (Q-013 a) */
		if (voff >= vsize || voff % line_size)
			return -EINVAL;
		/* a later entry for the same line offset replaces it */
		j = lm_find(lm, 0, voff);
		if (line == 0xFFFFFFFF) {
			if (j >= 0) {
				u32 last = lm->n - 1;

				free(lm->e[j].runs);
				lm_hdel(lm, 0, j);
				lm_hdel(lm, 1, j);
				if (j != last) {
					lm_hdel(lm, 0, last);
					lm_hdel(lm, 1, last);
					lm->e[j] = lm->e[last];
					lm->n--;
					lm_hins(lm, 0, j);
					lm_hins(lm, 1, j);
				} else {
					lm->n--;
				}
			}
			off += elen;
			continue;
		}
		if (line >= nlines)
			return -EINVAL;
		/*
		 * a line number is reused only after a drop entry for its
		 * previous offset (F-MAP-008, Q-013 b): still held by another
		 * offset, the cache is damaged
		 */
		o = lm_find(lm, 1, line);
		if (o >= 0 && lm->e[o].voff != voff)
			return -EINVAL;
		ret = bitmap_runs(enc, buf + off + 16, blen, nsect, &runs,
				  &nruns);
		if (ret)
			return ret;
		for (k = 0; k < nruns; k++)
			if (((u64)runs[2 * k] + runs[2 * k + 1]) * SECTOR >
			    vsize - voff) {
				free(runs);
				return -EINVAL;
			}
		isnew = j < 0;
		if (isnew) {
			if (lm->n >= nlines) {
				free(runs);
				return -EINVAL;
			}
			ret = lm_reserve(lm);
			if (ret) {
				free(runs);
				return ret;
			}
			j = lm->n++;
		} else {
			free(lm->e[j].runs);
			lm_hdel(lm, 1, j);
		}
		lm->e[j].voff = voff;
		lm->e[j].line = line;
		lm->e[j].runs = runs;
		lm->e[j].nruns = nruns;
		lm_hins(lm, 1, j);
		if (isnew)
			lm_hins(lm, 0, j);
		off += elen;
	}
	return 0;
}

static bool guid_le_eq(const u8 *le, const u8 *rfc)
{
	return le[0] == rfc[3] && le[1] == rfc[2] && le[2] == rfc[1] &&
	       le[3] == rfc[0] && le[4] == rfc[5] && le[5] == rfc[4] &&
	       le[6] == rfc[7] && le[7] == rfc[6] && !memcmp(le + 8, rfc + 8, 8);
}

struct cpage {
	u64 seq;
	u32 index;
	u32 type;
};

static bool all_zero(const u8 *p, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		if (p[i])
			return false;
	return true;
}

/* a log page's CRC (+0x24): CRC-32 of the whole page, that field zero */
static bool page_crc_ok(u8 *page, u32 psize)
{
	u32 want = get_le32(page + 0x24), got;

	memset(page + 0x24, 0, 4);
	got = sspaces_crc32(0, page, psize);
	page[0x24] = (u8)want;
	page[0x25] = (u8)(want >> 8);
	page[0x26] = (u8)(want >> 16);
	page[0x27] = (u8)(want >> 24);
	return got == want;
}

static int cpage_cmp(const void *a, const void *b)
{
	const struct cpage *x = a, *y = b;

	return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/**
 * ss_cache_load() - the cached sectors of a parity space's write-back cache
 * @cr: a reader of the cache space (kind 11)
 * @s: the parity space
 * @o: the overlay to fill
 * @err: error
 *
 * Return: 0 or a negative errno (the space is then not read).
 */
int ss_cache_load(struct sspaces_reader *cr, const struct sspaces_space *s,
		  struct ss_overlay *o, struct sspaces_err *err)
{
	u64 csize = sspaces_reader_size(cr), logoff, mapoff, dataoff, ck_last = 0;
	u32 psize, npages, mapsize, ncopies, line_size, nlines, nsect, i;
	struct lmap lm = { 0 };
	struct cpage *pages = NULL;
	u32 npg = 0, best = ~0U, slot = ~0U;
	u64 best_seq = 0;
	u8 h[0x60], *buf = NULL;
	const char *why = "";
	bool fresh;
	int ret;

	memset(o, 0, sizeof(*o));
	ret = sspaces_read(cr, 0, h, sizeof(h), err);
	if (ret)
		return ret;
	logoff = get_le64(h + 0x30);
	psize = get_le32(h + 0x38);
	npages = get_le32(h + 0x3C);
	mapoff = get_le64(h + 0x40);
	mapsize = get_le32(h + 0x48);
	ncopies = get_le32(h + 0x4C);
	dataoff = get_le64(h + 0x50);
	line_size = get_le32(h + 0x58);
	nlines = get_le32(h + 0x5C);
	ret = -EINVAL;
	if (memcmp(h, "SPCACHE", 8) || !guid_le_eq(h + 8, s->guid) ||
	    get_le32(h + 0x18) != 1 || get_le32(h + 0x1C) != 0x60)
		goto bad;
	/* every area inside the cache space; line = one row of data pieces */
	if (psize < 0x38 || psize > (1U << 20) || npages > (1U << 20) ||
	    logoff > csize || (u64)psize * npages > csize - logoff ||
	    mapsize < 0x50 || mapsize > (64U << 20) || ncopies == 0 ||
	    ncopies > 8 || mapoff > csize ||
	    (u64)mapsize * ncopies > csize - mapoff ||
	    line_size != (s->columns - s->redundancy) * s->interleave ||
	    line_size % SECTOR || dataoff > csize ||
	    (u64)line_size * nlines > csize - dataoff)
		goto bad;
	nsect = line_size / SECTOR;
	buf = malloc(mapsize > psize ? mapsize : psize);
	if (!buf) {
		ret = -ENOMEM;
		goto out;
	}
	/* the checkpoint copy with the highest sequence */
	for (i = 0; i < ncopies; i++) {
		ret = sspaces_read(cr, mapoff + (u64)i * mapsize, buf, 0x50,
				   err);
		if (ret)
			goto out;
		if (memcmp(buf, "SPCHECK", 8))
			continue;	/* unused copies are zero */
		ret = -EINVAL;
		if (!guid_le_eq(buf + 8, s->guid) || get_le32(buf + 0x18) != 1)
			goto bad;
		if (best == ~0U || get_le64(buf + 0x28) > best_seq) {
			best = i;
			best_seq = get_le64(buf + 0x28);
		}
	}
	/*
	 * no copy holds a checkpoint: a cache that has never written one
	 * (F-MAP-008, Q-015) starts from an empty map and replays every
	 * type 0 log page from sequence 1; that holds only when every copy
	 * is zero, as an unused copy is
	 */
	fresh = best == ~0U;
	for (i = 0; fresh && i < ncopies; i++) {
		ret = sspaces_read(cr, mapoff + (u64)i * mapsize, buf, mapsize,
				   err);
		if (ret)
			goto out;
		if (!all_zero(buf, mapsize)) {
			why = "a map copy is neither a checkpoint nor zero";
			goto bad_fresh;
		}
	}
	if (!fresh) {
		ret = sspaces_read(cr, mapoff + (u64)best * mapsize, buf,
				   mapsize, err);
		if (ret)
			goto out;
	}
	/*
	 * replay the log pages after the checkpoint's own sequence: +0x38 is
	 * a log page slot, not the last sequence it includes (F-MAP-008,
	 * Q-013; checkpoints and log pages share one counter)
	 */
	ck_last = best_seq;
	if (!fresh) {
		u64 eoff = get_le64(buf + 0x40);
		u32 elen = get_le32(buf + 0x48), ecount = get_le32(buf + 0x4C);

		ret = -EINVAL;
		if (eoff > mapsize || elen > mapsize - eoff)
			goto bad;
		ret = apply_entries(buf + eoff, elen, ecount, nlines, nsect,
				    s->size, line_size, &lm);
		if (ret)
			goto bad_or_out;
	}
	/* the type 0 log pages newer than the checkpoint, in sequence order */
	pages = calloc(npages ? npages : 1, sizeof(*pages));
	if (!pages) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < npages; i++) {
		/* without a checkpoint every page is read whole, for its CRC */
		ret = sspaces_read(cr, logoff + (u64)i * psize, buf,
				   fresh ? psize : 0x38, err);
		if (ret)
			goto out;
		if (memcmp(buf, "SPSLOT\0\0", 8)) {
			/*
			 * every slot after the last page is zero (F-MAP-008,
			 * "the log of a cache without a checkpoint" (2), V)
			 */
			if (fresh && !all_zero(buf, psize)) {
				slot = i;
				why = "a log slot is neither a page nor zero";
				goto bad_fresh;
			}
			continue;
		}
		ret = -EINVAL;
		if (!guid_le_eq(buf + 8, s->guid) || get_le32(buf + 0x18) != 1 ||
		    get_le32(buf + 0x1C) != psize)
			goto bad;
		if (fresh) {
			/*
			 * page types 0 (line entries) and 1 (a new state of
			 * the cache, no line; "the log of a cache without a
			 * checkpoint" (3)) only; any other type is unknown
			 */
			slot = i;
			why = "log page type";
			if (get_le32(buf + 0x20) > 1)
				goto bad_fresh;
			why = "log page CRC";
			if (!page_crc_ok(buf, psize))
				goto bad_fresh;
		} else if (get_le32(buf + 0x20) != 0 ||
			   get_le64(buf + 0x28) <= ck_last) {
			continue;
		}
		pages[npg].seq = get_le64(buf + 0x28);
		pages[npg].type = get_le32(buf + 0x20);
		pages[npg++].index = i;
	}
	qsort(pages, npg, sizeof(*pages), cpage_cmp);
	/*
	 * without a checkpoint the log must be the one Windows wrote from
	 * sequence 1: sequence k in slot k - 1, no gap (F-MAP-008, "the log
	 * of a cache without a checkpoint" (1), V; Q-015); any other log is
	 * outside the facts
	 */
	if (fresh && !npg) {
		why = "no log pages";
		goto bad_fresh;
	}
	for (i = 0; fresh && i < npg; i++)
		if (pages[i].seq != (u64)i + 1 || pages[i].index != i) {
			slot = pages[i].index;
			why = "log pages not in sequence from 1";
			goto bad_fresh;
		}
	for (i = 0; i < npg; i++) {
		/*
		 * type 1 pages carry no line: skipped wherever they are, never
		 * applied (F-MAP-008, "the log of a cache without a
		 * checkpoint" (3), reader rule)
		 */
		if (pages[i].type != 0)
			continue;
		ret = sspaces_read(cr, logoff + (u64)pages[i].index * psize, buf,
				   psize, err);
		if (ret)
			goto out;
		ret = apply_entries(buf + 0x38, psize - 0x38,
				    get_le64(buf + 0x30), nlines, nsect,
				    s->size, line_size, &lm);
		if (ret)
			goto bad_or_out;
	}
	/* every cached sector run into the overlay */
	ret = 0;
	for (i = 0; !ret && i < lm.n; i++) {
		u32 j;

		for (j = 0; !ret && j < lm.e[i].nruns; j++) {
			u64 sec = lm.e[i].runs[2 * j], cnt = lm.e[i].runs[2 * j + 1];

			ret = add(o, lm.e[i].voff + sec * SECTOR,
				  (u32)(cnt * SECTOR),
				  dataoff + (u64)lm.e[i].line * line_size +
				  sec * SECTOR, 0, 0, 0);
		}
	}
	if (!ret && o->n)
		qsort(o->e, o->n, sizeof(*o->e), ov_order);
	goto out;
bad_fresh:
	if (slot != ~0U)
		ret = ss_fail(err, -EINVAL,
			      "space %s: damaged write-back cache (no checkpoint; %s, log slot %u)",
			      s->name, why, slot);
	else
		ret = ss_fail(err, -EINVAL,
			      "space %s: damaged write-back cache (no checkpoint; %s)",
			      s->name, why);
	goto out;
bad_or_out:
	if (ret != -EINVAL)
		goto out;
bad:
	ret = ss_fail(err, -EINVAL, "space %s: damaged write-back cache",
		      s->name);
out:
	for (i = 0; i < lm.n; i++)
		free(lm.e[i].runs);
	free(lm.e);
	free(lm.h[0]);
	free(lm.h[1]);
	free(pages);
	free(buf);
	return ret;
}

/**
 * ss_overlay_free() - free an overlay
 * @o: the overlay
 */
void ss_overlay_free(struct ss_overlay *o)
{
	free(o->e);
	memset(o, 0, sizeof(*o));
}
