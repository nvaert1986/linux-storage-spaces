// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_rec.c - decode the fields of a pool database record (F-DB-003,
 * F-DB-011) by a table per record type and version.
 *
 * A body has no tags: the record ID, then the fields in an order fixed per
 * type and version, then (pool, space and tier) a tail. A table lists the
 * encoding of every position, written as in F-DB-011 (V varint, G GUID,
 * S string, B bytes, L log2 byte, 1 2 4 8 fixed big-endian integers), and
 * names the positions the reader keeps. The body must end exactly after
 * the tail; a record that does not is refused, as Windows refuses it. A
 * type or version without a table refuses the pool.
 */
#include "sspaces_int.h"

struct named {
	u8 pos;
	u8 key;
};

enum tail { TAIL_NONE, TAIL_POOL, TAIL_SPACE, TAIL_TIER, TAIL_GUIDS };

/**
 * struct table - one record version (F-DB-011)
 * @type: record type
 * @version: record version
 * @enc: the encoding of every position, as in F-DB-011 (blanks are
 *	ignored)
 * @named: the positions kept, ended by a zero key
 * @tail: the tail after the positions
 * @size_shift: sizes (SS_K_SIZE, SS_K_DATA_SIZE) are kept in units of
 *	2^@size_shift bytes (drive version 5 and space version 9: 256 MiB)
 */
struct table {
	u8 type;
	u8 version;
	const char *enc;
	const struct named *named;
	u8 tail;
	u8 size_shift;
};

#define N(p, k)	{ p, SS_K_##k }
#define END	{ 0, SS_K_NONE }

static const struct named pool13_n[] = {
	N(1, GUID), N(2, NAME), N(5, POOL_VERSION), N(6, LSS), N(7, PSS), END,
};

static const struct named pool14_n[] = {
	N(1, GUID), N(2, NAME), N(5, POOL_VERSION), N(6, LSS), N(7, PSS),
	N(11, UNIT), END,
};

static const struct named drive5_n[] = {
	N(1, GUID), N(2, NAME), N(4, DRIVE_FLAGS), N(7, SIZE), N(8, DATA_SIZE),
	END,
};

static const struct named drive7_n[] = {
	N(1, GUID), N(2, NAME), N(4, DRIVE_FLAGS), N(7, MODEL), N(8, SERIAL),
	N(14, SIZE), N(15, DATA_SIZE), END,
};

static const struct named space9_n[] = {
	N(1, GUID), N(2, NAME), N(5, KIND), N(6, SIZE), N(7, STORE_INDEX),
	N(8, PROVISIONING),
	N(9, COL_EXTENT), N(13, GUID_COUNT), N(14, RESILIENCY),
	N(15, REDUNDANCY), N(16, COPIES), N(17, PARITY_GROUPS),
	N(18, COLUMNS), N(19, INTERLEAVE), N(23, PARENT), END,
};

static const struct named space11_n[] = {
	N(1, GUID), N(2, NAME), N(5, KIND), N(6, SIZE), N(7, STORE_INDEX),
	N(8, PROVISIONING),
	N(9, COL_EXTENT), N(14, GUID_COUNT), N(15, RESILIENCY),
	N(16, REDUNDANCY), N(17, COPIES), N(18, PARITY_GROUPS),
	N(19, COLUMNS), N(20, INTERLEAVE), N(24, PARENT), END,
};

static const struct named space16_n[] = {
	N(1, GUID), N(2, NAME), N(5, KIND), N(6, SIZE), N(7, STORE_INDEX),
	N(8, PROVISIONING),
	N(9, COL_EXTENT), N(14, GUID_COUNT), N(15, RESILIENCY),
	N(16, REDUNDANCY), N(17, COPIES), N(18, PARITY_GROUPS),
	N(19, COLUMNS), N(20, INTERLEAVE), N(26, PARENT), END,
};

static const struct named space17_n[] = {
	N(1, GUID), N(2, NAME), N(5, KIND), N(6, SIZE), N(7, STORE_INDEX),
	N(8, PROVISIONING),
	N(9, COL_EXTENT), N(15, GUID_COUNT), N(16, RESILIENCY),
	N(17, REDUNDANCY), N(18, COPIES), N(19, PARITY_GROUPS),
	N(20, COLUMNS), N(21, INTERLEAVE), N(27, PARENT), END,
};

static const struct named extent_n[] = {
	N(2, LENGTH), N(3, OWNER), N(4, VUNIT), N(5, COLUMN), N(6, COPY), N(8, DRIVE),
	N(9, DUNIT), END,
};

/* F-DB-012: records of the space metadata stores in the kind 1 space */
static const struct named meta1_n[] = {
	N(1, GUID_COUNT), END,
};

static const struct named column5_n[] = {
	N(1, GROUP), N(2, COLUMN), N(3, COPY), N(6, STATE), END,
};

static const struct named tier4_n[] = {
	N(12, GUID_COUNT), N(20, PARENT), N(21, PAIR_COUNT), END,
};

static const struct named tier5_n[] = {
	N(13, GUID_COUNT), N(21, PARENT), N(22, PAIR_COUNT), END,
};

/* F-DB-011, position by position, in its groups of five */
static const struct table tables[] = {
	{ SS_REC_POOL, 13, "VGSS2 1LL11 11V11 11VVB", pool13_n, TAIL_POOL,
	  0 },
	{ SS_REC_POOL, 14, "VGSS2 1LL11 181V1 111VV B", pool14_n, TAIL_POOL,
	  0 },
	{ SS_REC_POOL, 15, "VGSS2 1LL11 181V1 111VV VB", pool14_n, TAIL_POOL,
	  0 },
	{ SS_REC_POOL, 16, "VGSS2 1LL11 181V1 1111V VVB", pool14_n,
	  TAIL_POOL, 0 },
	{ SS_REC_DRIVE, 5, "VGSS2 11VV", drive5_n, TAIL_NONE, 28 },
	{ SS_REC_DRIVE, 7, "VGSS2 1SSSS 11GGV V", drive7_n, TAIL_NONE, 0 },
	{ SS_REC_DRIVE, 8, "VGSS2 1SSSS 11GGV VV", drive7_n, TAIL_NONE, 0 },
	{ SS_REC_SPACE, 9, "VGSS2 1VV1V 111V1 VVVVL VVBV", space9_n,
	  TAIL_SPACE, 28 },
	{ SS_REC_SPACE, 11, "VGSS2 1VV1V 1111V 1VVVV LVVBV", space11_n,
	  TAIL_SPACE, 0 },
	{ SS_REC_SPACE, 13, "VGSS2 1VV1V 1111V 1VVVV LVVBV V", space11_n,
	  TAIL_SPACE, 0 },
	{ SS_REC_SPACE, 15, "VGSS2 1VV1V 1111V 1VVVV LVVBV VVVV", space11_n,
	  TAIL_SPACE, 0 },
	{ SS_REC_SPACE, 16, "VGSS2 1VV1V 1111V 1VVVV LVVVB VVVVV V",
	  space16_n, TAIL_SPACE, 0 },
	{ SS_REC_SPACE, 17, "VGSS2 1VV1V 11111 V1VVV VLVVV BVVVV VV",
	  space17_n, TAIL_SPACE, 0 },
	{ SS_REC_EXTENT, 5, "V2VVV VVVVV", extent_n, TAIL_NONE, 0 },
	{ SS_REC_EXTENT, 6, "V2VVV VVVVV", extent_n, TAIL_NONE, 0 },
	/* F-DB-012, after the record ID (F-DB-003): the update counter first */
	{ SS_REC_METADATA, 1, "VV", meta1_n, TAIL_GUIDS, 0 },
	{ SS_REC_COLUMN, 5, "VVVVV 11", column5_n, TAIL_NONE, 0 },
	{ SS_REC_TIER, 4, "VGSS2 11V11 11V1V VVVLV V4", tier4_n, TAIL_TIER,
	  0 },
	{ SS_REC_TIER, 5, "VGSS2 11V11 111V1 VVVVL VV4", tier5_n, TAIL_TIER,
	  0 },
};

struct cur {
	const u8 *p;
	u32 left;
};

static int take(struct cur *c, u32 n, const u8 **out)
{
	if (n > c->left)
		return -EINVAL;
	*out = c->p;
	c->p += n;
	c->left -= n;
	return 0;
}

static int get_varint(struct cur *c, u64 *v)
{
	const u8 *p;
	u8 n, i;

	if (take(c, 1, &p))
		return -EINVAL;
	n = p[0];
	if (n > 8)
		return -EOPNOTSUPP;
	if (take(c, n, &p))
		return -EINVAL;
	*v = 0;
	for (i = 0; i < n; i++)
		*v = *v << 8 | p[i];
	return 0;
}

static int get_field(struct cur *c, char enc, struct ss_field *f)
{
	const u8 *p;
	u16 n;

	f->v = 0;
	f->p = NULL;
	f->len = 0;
	switch (enc) {
	case 'V':
		return get_varint(c, &f->v);
	case '1':
	case '2':
	case '4':
	case '8':
		n = (u16)(enc - '0');
		if (take(c, n, &p))
			return -EINVAL;
		f->v = n == 1 ? p[0] : n == 2 ? get_be16(p) :
		       n == 4 ? get_be32(p) : get_be64(p);
		return 0;
	case 'L':
		if (take(c, 1, &p))
			return -EINVAL;
		if (p[0] == 0xFF)
			f->v = 0;
		else if (p[0] < 64)
			f->v = 1ULL << p[0];
		else
			return -EOPNOTSUPP;
		return 0;
	case 'G':
		if (take(c, SSPACES_GUID_LEN, &f->p))
			return -EINVAL;
		f->len = SSPACES_GUID_LEN;
		return 0;
	case 'S':
	case 'B':
		if (take(c, 2, &p))
			return -EINVAL;
		n = get_be16(p);
		/* a string counts UTF-16 code units of two bytes */
		f->len = enc == 'S' ? 2U * n : n;
		f->v = n;
		return take(c, f->len, &f->p);
	}
	return -EINVAL;
}

/*
 * skip @count items of the encodings in @enc (a tail); a count larger
 * than the body ends at the first item that does not fit
 */
static int skip_items(struct cur *c, u64 count, const char *enc)
{
	struct ss_field f;
	const char *e;
	int ret;

	while (count--) {
		for (e = enc; *e; e++) {
			ret = get_field(c, *e, &f);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static int get_tail(struct cur *c, const struct table *t,
		    struct ss_fields *out)
{
	int ret;

	switch (t->tail) {
	case TAIL_POOL:
		/* one default block per resiliency type */
		return skip_items(c, 3, "1VVVVL");
	case TAIL_SPACE:
	case TAIL_GUIDS:
		return skip_items(c, out->k[SS_K_GUID_COUNT].v, "G");
	case TAIL_TIER:
		ret = skip_items(c, out->k[SS_K_GUID_COUNT].v, "G");
		if (ret)
			return ret;
		/* the pairs (start, length) in bytes (F-DB-008) */
		out->pairs = c->p;
		ret = skip_items(c, out->k[SS_K_PAIR_COUNT].v, "88");
		if (ret)
			return ret;
		out->n_pairs = (u32)out->k[SS_K_PAIR_COUNT].v;
		return 0;
	}
	return 0;
}

static const struct table *find(u8 type, u8 version)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tables); i++)
		if (tables[i].type == type && tables[i].version == version)
			return &tables[i];
	return NULL;
}

/* scale a size kept in 2^shift units to bytes, refusing an overflow */
static int scale(struct ss_fields *out, u8 key, u8 shift)
{
	u64 v = out->k[key].v;

	if (!shift || !(out->set & BIT(key)))
		return 0;
	if (v > UINT64_MAX >> shift)
		return -EOPNOTSUPP;
	out->k[key].v = v << shift;
	return 0;
}

/**
 * ss_rec_decode() - decode the fields of a record by its table
 * @r: the record
 * @out: its record ID and the fields the table keeps (sizes in bytes)
 * @err: error (without the device name)
 *
 * Return: 0; -EOPNOTSUPP for a type or version without a table, or a
 * value outside the facts; -EINVAL for a body that its fields do not fill
 * exactly.
 */
int ss_rec_decode(const struct sspaces_record *r, struct ss_fields *out,
		  struct sspaces_err *err)
{
	const struct table *t = find(r->type, r->version);
	struct cur c = { r->body, r->body_len };
	const struct named *nm;
	struct ss_field f;
	unsigned int pos = 0;
	const char *e;
	int ret;

	if (!t)
		return ss_fail(err, -EOPNOTSUPP,
			       "record type %u version %u (slot %u) is not supported",
			       r->type, r->version, r->first_slot);
	memset(out, 0, sizeof(*out));
	ret = get_varint(&c, &out->id);
	if (ret)
		return ss_fail(err, ret, "record at slot %u: record ID",
			       r->first_slot);
	nm = t->named;
	for (e = t->enc; *e; e++) {
		if (*e == ' ')
			continue;
		ret = get_field(&c, *e, &f);
		if (ret)
			return ss_fail(err, ret,
				       "record at slot %u (type %u version %u): field %u %s",
				       r->first_slot, r->type, r->version, pos,
				       ret == -EINVAL ? "runs past the body" :
				       "has a value outside the facts");
		if (nm->key != SS_K_NONE && nm->pos == pos) {
			out->k[nm->key] = f;
			out->set |= BIT(nm->key);
			nm++;
		}
		pos++;
	}
	ret = get_tail(&c, t, out);
	if (!ret && c.left)
		ret = -EINVAL;
	if (ret)
		return ss_fail(err, ret,
			       "record at slot %u (type %u version %u): %s",
			       r->first_slot, r->type, r->version,
			       ret == -EINVAL ?
			       "its fields do not fill the body exactly" :
			       "a value outside the facts");
	ret = scale(out, SS_K_SIZE, t->size_shift);
	if (!ret)
		ret = scale(out, SS_K_DATA_SIZE, t->size_shift);
	if (ret)
		return ss_fail(err, ret, "record at slot %u: size too large",
			       r->first_slot);
	return 0;
}

/**
 * ss_rec_known() - is there a table for a record type and version
 * @type: record type
 * @version: record version
 *
 * Return: true if ss_rec_decode() can decode it.
 */
bool ss_rec_known(u8 type, u8 version)
{
	return find(type, version);
}

/**
 * ss_rec_self_check() - check every table against its named positions
 *
 * Every named position must exist in its table, in increasing order (the
 * decoder walks them in order); used by the unit tests.
 *
 * Return: 0, or the index of the first bad table plus 1.
 */
int ss_rec_self_check(void)
{
	const struct named *nm;
	unsigned int i, n;
	const char *e;

	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		n = 0;
		for (e = tables[i].enc; *e; e++)
			if (*e != ' ')
				n++;
		for (nm = tables[i].named; nm->key != SS_K_NONE; nm++)
			if (nm->pos >= n ||
			    (nm != tables[i].named && nm->pos <= nm[-1].pos))
				return (int)i + 1;
	}
	return 0;
}
