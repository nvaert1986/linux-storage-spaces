// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_db.c - one copy of the pool database: the store header
 * (F-DB-001), the run of 64-byte slots after it and the records assembled
 * from their fragments (F-DB-002, F-DB-003 record header).
 *
 * The database is exactly slots 8 to the store header's slot count minus 1.
 * Every slot there carries the signature and its own number; a slot whose
 * first-slot field is 0 is free and skipped; anything else is damage.
 * Every fragment reference is checked: a record has exactly its fragment
 * count of fragments, numbered 0 to count - 1, the first of them in the
 * slot the record names, and its body fits in them.
 */
#include <stdlib.h>
#include "sspaces_int.h"

#define SLOT_SIG	"SDBB"

struct frag {
	u32 slot;
	u32 first;
	u16 index;
	u16 count;
	u8 data[SS_SLOT_DATA];
};

static int frag_cmp(const void *a, const void *b)
{
	const struct frag *x = a, *y = b;

	if (x->first != y->first)
		return x->first < y->first ? -1 : 1;
	if (x->index != y->index)
		return x->index < y->index ? -1 : 1;
	return 0;
}

/* read the slot run; collect the used slots */
static int read_slots(const struct ss_dev *d, const struct ss_part *part,
		      u32 count, struct frag **out, u32 *n_out,
		      struct sspaces_err *err)
{
	u64 end = part->size < SS_DATA_AREA ? part->size : SS_DATA_AREA;
	u64 nslots = count;
	u64 slot = SS_STORE_SLOTS;
	struct frag *f = NULL;
	u32 n = 0, cap = 0;
	u8 *buf;
	int ret = 0;

	if (SS_STORE_OFF + nslots * SS_SLOT_SIZE > end)
		return ss_fail(err, -EINVAL,
			       "%s: store slot count %u runs past the database area",
			       d->path, count);
	buf = malloc(SS_READ_CHUNK);
	if (!buf)
		return ss_fail(err, -ENOMEM, "%s: out of memory", d->path);
	while (slot < nslots) {
		u64 cnt = nslots - slot;
		u64 i;

		if (cnt > SS_READ_CHUNK / SS_SLOT_SIZE)
			cnt = SS_READ_CHUNK / SS_SLOT_SIZE;
		ret = ss_dev_read(d, part->start + SS_STORE_OFF +
				  slot * SS_SLOT_SIZE, buf,
				  cnt * SS_SLOT_SIZE, err);
		if (ret)
			goto fail;
		for (i = 0; i < cnt; i++, slot++) {
			const u8 *s = buf + i * SS_SLOT_SIZE;
			struct frag *x;

			if (memcmp(s, SLOT_SIG, 4)) {
				ret = ss_fail(err, -EINVAL,
					      "%s: database slot %llu has no slot signature",
					      d->path,
					      (unsigned long long)slot);
				goto fail;
			}
			if (get_be32(s + 4) != slot) {
				ret = ss_fail(err, -EINVAL,
					      "%s: database slot %llu says it is slot %u",
					      d->path,
					      (unsigned long long)slot,
					      get_be32(s + 4));
				goto fail;
			}
			if (get_be32(s + 8) == 0)
				continue;	/* a free slot */
			if (get_be32(s + 8) > slot ||
			    get_be16(s + 12) >= get_be16(s + 14)) {
				ret = ss_fail(err, -EINVAL,
					      "%s: database slot %llu: first slot %u, fragment %u of %u",
					      d->path,
					      (unsigned long long)slot,
					      get_be32(s + 8), get_be16(s + 12),
					      get_be16(s + 14));
				goto fail;
			}
			if (n == cap) {
				struct frag *nf;
				u32 ncap = cap ? cap * 2 : 1024;

				if (cap >= SS_MAX_USED_SLOTS) {
					ret = ss_fail(err, -EOPNOTSUPP,
						      "%s: more than %u used database slots",
						      d->path,
						      (unsigned int)SS_MAX_USED_SLOTS);
					goto fail;
				}
				nf = realloc(f, (size_t)ncap * sizeof(*f));
				if (!nf) {
					ret = ss_fail(err, -ENOMEM,
						      "%s: out of memory",
						      d->path);
					goto fail;
				}
				f = nf;
				cap = ncap;
			}
			x = &f[n++];
			x->slot = (u32)slot;
			x->first = get_be32(s + 8);
			x->index = get_be16(s + 12);
			x->count = get_be16(s + 14);
			memcpy(x->data, s + 16, SS_SLOT_DATA);
		}
	}
	free(buf);
	*out = f;
	*n_out = n;
	return 0;
fail:
	free(buf);
	free(f);
	return ret;
}

/* check the fragments of each record and assemble the records */
static int assemble(const struct ss_dev *d, struct frag *f, u32 n,
		    struct ss_db *db, struct sspaces_err *err)
{
	u32 i, j, nrec = 0;
	u8 *p;

	if (n)
		qsort(f, n, sizeof(*f), frag_cmp);
	for (i = 0; i < n; i = j) {
		u16 count = f[i].count;

		if (f[i].first < SS_STORE_SLOTS || count == 0 ||
		    count > SS_MAX_FRAGMENTS)
			return ss_fail(err, -EINVAL,
				       "%s: database slot %u: first slot %u, %u fragments",
				       d->path, f[i].slot, f[i].first, count);
		for (j = i; j < n && f[j].first == f[i].first; j++) {
			if (f[j].count != count || f[j].index != j - i)
				return ss_fail(err, -EINVAL,
					       "%s: record at slot %u: fragment %u of %u in slot %u",
					       d->path, f[i].first, f[j].index,
					       f[j].count, f[j].slot);
		}
		if (j - i != count || f[i].slot != f[i].first)
			return ss_fail(err, -EINVAL,
				       "%s: record at slot %u: %u of %u fragments found",
				       d->path, f[i].first, j - i, count);
		nrec++;
	}
	db->records = calloc(nrec ? nrec : 1, sizeof(*db->records));
	db->data = malloc(n ? (size_t)n * SS_SLOT_DATA : 1);
	if (!db->records || !db->data)
		return ss_fail(err, -ENOMEM, "%s: out of memory", d->path);
	p = db->data;
	for (i = 0; i < n; i = j) {
		struct sspaces_record *r = &db->records[db->n_records++];
		u32 size = f[i].count * SS_SLOT_DATA;

		for (j = i; j < n && f[j].first == f[i].first; j++)
			memcpy(p + (size_t)(j - i) * SS_SLOT_DATA, f[j].data,
			       SS_SLOT_DATA);
		r->type = p[0];
		r->version = p[1];
		r->hdr_word = get_be16(p + 4);
		r->body_len = get_be16(p + 6);
		r->first_slot = f[i].first;
		r->body = p + SS_REC_HDR;
		if (SS_REC_HDR + (u32)r->body_len > size)
			return ss_fail(err, -EINVAL,
				       "%s: record at slot %u: body of %u bytes in %u fragments",
				       d->path, f[i].first, r->body_len,
				       f[i].count);
		p += size;
	}
	return 0;
}

/**
 * ss_db_read() - read and check one copy of the pool database
 * @d: the member device
 * @part: its Storage Spaces partition
 * @pool_guid: the pool GUID of its drive header
 * @db: the result; free with ss_db_free()
 * @err: error
 *
 * Exactly the slots the store header's slot count names are read; they
 * must lie before the data area (F-MAP-001) and inside the partition.
 * Every record must decode by its table (F-DB-011).
 *
 * Return: 0; -EINVAL for a damaged copy; -EOPNOTSUPP for one outside the
 * facts; -EIO or -ENOMEM.
 */
int ss_db_read(const struct ss_dev *d, const struct ss_part *part,
	       const u8 pool_guid[SSPACES_GUID_LEN], struct ss_db *db,
	       struct sspaces_err *err)
{
	u8 hdr[SS_STORE_SIZE];
	struct ss_store st = { 0 };	/* set by ss_store_parse(); zeroed for gcc -flto */
	struct sspaces_err e;
	struct frag *f = NULL;
	u32 n = 0;
	int ret;

	memset(db, 0, sizeof(*db));
	if (part->size < SS_STORE_OFF + SS_STORE_SLOTS * SS_SLOT_SIZE)
		return ss_fail(err, -EINVAL,
			       "%s: partition too small for a database",
			       d->path);
	ret = ss_dev_read(d, part->start + SS_STORE_OFF, hdr, sizeof(hdr),
			  err);
	if (ret)
		return ret;
	ret = ss_store_parse(hdr, pool_guid, &st, &e);
	if (ret)
		return ss_fail(err, ret, "%s: %s", d->path, e.msg);
	db->seq = st.seq;
	db->seq_next = st.seq_next;
	db->state = st.state;
	db->time = st.time;
	db->hdr_ok = true;
	ret = read_slots(d, part, st.count, &f, &n, err);
	if (ret)
		return ret;
	ret = assemble(d, f, n, db, err);
	free(f);
	/* every record must decode exactly by its table (F-DB-011) */
	for (n = 0; !ret && n < db->n_records; n++) {
		struct ss_fields fl;

		ret = ss_rec_decode(&db->records[n], &fl, &e);
		if (ret)
			ss_fail(err, ret, "%s: %s", d->path, e.msg);
	}
	if (ret) {
		bool hdr_ok = db->hdr_ok;
		u64 seq = db->seq, seq_next = db->seq_next, time = db->time;
		u16 state = db->state;

		ss_db_free(db);
		db->hdr_ok = hdr_ok;
		db->seq = seq;
		db->seq_next = seq_next;
		db->state = state;
		db->time = time;
	}
	return ret;
}

/**
 * ss_db_free() - free a database copy
 * @db: the copy
 */
void ss_db_free(struct ss_db *db)
{
	free(db->records);
	free(db->data);
	db->records = NULL;
	db->data = NULL;
	db->n_records = 0;
}

static int rec_cmp(const void *a, const void *b)
{
	const struct sspaces_record *x = *(const struct sspaces_record *const *)a;
	const struct sspaces_record *y = *(const struct sspaces_record *const *)b;
	int c;

	if (x->type != y->type)
		return x->type < y->type ? -1 : 1;
	if (x->version != y->version)
		return x->version < y->version ? -1 : 1;
	if (x->hdr_word != y->hdr_word)
		return x->hdr_word < y->hdr_word ? -1 : 1;
	if (x->body_len != y->body_len)
		return x->body_len < y->body_len ? -1 : 1;
	c = memcmp(x->body, y->body, x->body_len);
	return c < 0 ? -1 : c > 0;
}

static const struct sspaces_record **sorted(const struct ss_db *db)
{
	const struct sspaces_record **v;
	unsigned int i;

	v = malloc((db->n_records ? db->n_records : 1) * sizeof(*v));
	if (!v)
		return NULL;
	for (i = 0; i < db->n_records; i++)
		v[i] = &db->records[i];
	qsort(v, db->n_records, sizeof(*v), rec_cmp);
	return v;
}

/**
 * ss_db_equal() - do two copies hold the same records
 * @a: one copy
 * @b: the other
 *
 * The records are compared as sets; where in the slot run a record lies
 * is not compared. Out of memory counts as "not equal" (the caller then
 * refuses the pool, which is safe).
 *
 * Return: true when they hold the same records.
 */
bool ss_db_equal(const struct ss_db *a, const struct ss_db *b)
{
	const struct sspaces_record **x, **y;
	bool eq = true;
	unsigned int i;

	if (a->n_records != b->n_records)
		return false;
	x = sorted(a);
	y = sorted(b);
	if (!x || !y) {
		eq = false;
		goto out;
	}
	for (i = 0; i < a->n_records && eq; i++)
		eq = !rec_cmp(&x[i], &y[i]);
out:
	free(x);
	free(y);
	return eq;
}
