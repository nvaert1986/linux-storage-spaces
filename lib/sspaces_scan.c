// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces_scan.c - from a set of devices to pools: membership by the drive
 * header's pool GUID only (spec 001 FR-001), and per pool the database
 * copy with the highest commit sequence (F-DB-009). Copies with that
 * sequence must hold the same records; otherwise the pool is refused.
 */
#include <stdio.h>
#include <stdlib.h>
#include "sspaces_int.h"

struct cand {
	struct ss_part part;
	struct ss_drive_hdr hdr;
};

/* is this device a member: its partition and drive header */
static int probe(const struct ss_dev *d, struct cand *c,
		 struct sspaces_err *err)
{
	u8 buf[SS_HDR_SIZE];
	struct sspaces_err e;
	int ret;

	if (d->size >= SS_HDR_SIZE) {
		ret = ss_dev_read(d, 0, buf, sizeof(buf), err);
		if (ret)
			return ret;
	}
	if (d->size >= SS_HDR_SIZE && ss_hdr_sig(buf)) {
		/* the device is the partition itself */
		c->part.start = 0;
		c->part.size = d->size;
	} else {
		ret = ss_gpt_find(d, &c->part, err);
		if (ret)
			return ret;
		ret = ss_dev_read(d, c->part.start, buf, sizeof(buf), err);
		if (ret)
			return ret;
	}
	if (c->part.size < SS_HDR_SIZE)
		return ss_fail(err, -EINVAL, "%s: partition too small",
			       d->path);
	ret = ss_hdr_parse(buf, &c->hdr, &e);
	if (ret)
		return ss_fail(err, ret, "%s: %s", d->path, e.msg);
	return 0;
}

static int add_failed(struct sspaces_set *s, const char *path,
		      const struct sspaces_err *e)
{
	struct sspaces_devfail *f;

	f = realloc(s->failed, (s->n_failed + 1) * sizeof(*f));
	if (!f)
		return -ENOMEM;
	s->failed = f;
	f = &f[s->n_failed];
	f->path = strdup(path);
	if (!f->path)
		return -ENOMEM;
	f->err = *e;
	s->n_failed++;
	return 0;
}

static struct sspaces_pool *pool_for(struct sspaces_set *s, const u8 *guid)
{
	struct sspaces_pool *p;
	unsigned int i;

	for (i = 0; i < s->n_pools; i++)
		if (!memcmp(s->pools[i].guid, guid, SSPACES_GUID_LEN))
			return &s->pools[i];
	p = realloc(s->pools, (s->n_pools + 1) * sizeof(*p));
	if (!p)
		return NULL;
	s->pools = p;
	p = &p[s->n_pools++];
	memset(p, 0, sizeof(*p));
	memcpy(p->guid, guid, SSPACES_GUID_LEN);
	return p;
}

static int add_member(struct sspaces_pool *p, const char *path,
		      const struct cand *c, unsigned int *idx)
{
	struct sspaces_member *m;

	m = realloc(p->members, (p->n_members + 1) * sizeof(*m));
	if (!m)
		return -ENOMEM;
	p->members = m;
	m = &m[p->n_members];
	memset(m, 0, sizeof(*m));
	m->drive = -1;
	m->path = strdup(path);
	if (!m->path)
		return -ENOMEM;
	memcpy(m->pool_guid, c->hdr.pool_guid, SSPACES_GUID_LEN);
	memcpy(m->drive_guid, c->hdr.drive_guid, SSPACES_GUID_LEN);
	m->part_start = c->part.start;
	m->part_size = c->part.size;
	m->hdr_version = c->hdr.version;
	m->hdr_flags = c->hdr.flags;
	m->has_db = !!(c->hdr.flags & SS_HDR_FLAG_DB);
	*idx = p->n_members++;
	return 0;
}

/*
 * read every copy of one pool and keep the newest (F-DB-009). As Windows:
 * the newest sequence is taken among the store headers that pass their
 * checks; a copy with that sequence whose slots or records fail is left
 * out with a warning when another copy with the same sequence loads, and
 * the pool is refused when none does (never an older copy). A copy outside
 * the facts refuses the pool. Copies with the newest sequence must be
 * equal.
 */
static int choose_copy(struct sspaces_pool *p, struct ss_dev *devs,
		       const unsigned int *dev_of)
{
	struct ss_db *dbs, best = { 0 };
	unsigned int i, n_db = 0, n_bad = 0, first = 0;
	u64 newest = 0;
	bool found;
	char g[SSPACES_GUID_STRLEN];
	int ret = 0;

	dbs = calloc(p->n_members, sizeof(*dbs));
	if (!dbs)
		return -ENOMEM;
	sspaces_guid_str(p->guid, g);
	if (p->n_members > SSPACES_MAX_MEMBERS) {
		ss_fail(&p->error, -EOPNOTSUPP,
			"pool %s: more than %u members", g,
			SSPACES_MAX_MEMBERS);
		goto out;
	}
	for (i = 0; i < p->n_members; i++) {
		struct sspaces_member *m = &p->members[i];
		struct ss_part part = { m->part_start, m->part_size };
		unsigned int j;

		for (j = 0; j < i; j++) {
			if (memcmp(p->members[j].drive_guid, m->drive_guid,
				   SSPACES_GUID_LEN))
				continue;
			ss_fail(&p->error, -EINVAL,
				"pool %s: %s and %s are the same member", g,
				p->members[j].path, m->path);
			goto out;
		}
		if (!m->has_db)
			continue;
		ret = ss_db_read(&devs[dev_of[i]], &part, m->pool_guid,
				 &dbs[i], &m->db_err);
		if (ret == -ENOMEM)
			goto out;
		if (ret == -EOPNOTSUPP) {
			p->error = m->db_err;
			ret = 0;
			goto out;
		}
		if (ret)
			n_bad++;
		ret = 0;
		if (!dbs[i].hdr_ok)
			continue;
		m->db_seq = dbs[i].seq;
		m->db_seq_next = dbs[i].seq_next;
		m->db_state = dbs[i].state;
		m->db_time = dbs[i].time;
		if (!n_db++ || dbs[i].seq > newest)
			newest = dbs[i].seq;
	}
	/* the first copy with the newest sequence that loaded */
	for (i = 0, found = false; i < p->n_members && !found; i++) {
		if (dbs[i].hdr_ok && !p->members[i].db_err.code &&
		    dbs[i].seq == newest) {
			first = i;
			found = true;
		}
	}
	if (n_db && !found) {
		ss_fail(&p->error, -EINVAL,
			"pool %s: no database copy with the newest sequence %llu passes its checks",
			g, (unsigned long long)newest);
		goto out;
	}
	if (!n_db) {
		if (n_bad)
			ss_fail(&p->error, -EINVAL,
				"pool %s: no database copy passes its checks",
				g);
		else
			ss_fail(&p->error, -ENOENT,
				"pool %s: no member given holds a database copy",
				g);
		goto out;
	}
	for (i = 0; i < p->n_members; i++) {
		struct sspaces_member *m = &p->members[i];

		if (!m->has_db || !dbs[i].hdr_ok)
			continue;
		if (m->db_seq < newest) {
			m->db_old = 1;
			continue;
		}
		if (m->db_err.code)
			continue;	/* newest, but failed: left out */
		if (i != first && !ss_db_equal(&dbs[i], &dbs[first])) {
			ss_fail(&p->error, -EINVAL,
				"pool %s: %s and %s have database copies with sequence %llu that differ",
				g, p->members[first].path, m->path,
				(unsigned long long)m->db_seq);
			goto out;
		}
	}
	best = dbs[first];
	memset(&dbs[first], 0, sizeof(dbs[first]));
	p->db_member = first;
	p->seq = best.seq;
	p->time = best.time;
	p->n_records = best.n_records;
	p->records = best.records;
	p->rec_data = best.data;
out:
	for (i = 0; i < p->n_members; i++)
		ss_db_free(&dbs[i]);
	free(dbs);
	return ret;
}

/**
 * ss_scan() - group devices into pools and read each pool's database
 * @devs: the opened devices
 * @n: their number
 * @err: error for the whole scan (out of memory, too many devices)
 *
 * A device that is not a member is listed in the result's failed list; a
 * pool whose database cannot be read with certainty carries its error.
 *
 * Return: the result (free with sspaces_free()), or NULL with @err set.
 */
struct sspaces_set *ss_scan(struct ss_dev *devs, unsigned int n,
			    struct sspaces_err *err)
{
	unsigned int *pool_of, *member_of, *dev_of;
	struct sspaces_set *s;
	unsigned int i, j;
	int ret = 0;

	if (n > SSPACES_MAX_DEVICES) {
		ss_fail(err, -EINVAL, "more than %u devices",
			SSPACES_MAX_DEVICES);
		return NULL;
	}
	s = calloc(1, sizeof(*s));
	pool_of = calloc(n ? n : 1, sizeof(*pool_of));
	member_of = calloc(n ? n : 1, sizeof(*member_of));
	dev_of = calloc(n ? n : 1, sizeof(*dev_of));
	if (!s || !pool_of || !member_of || !dev_of)
		goto nomem;
	for (i = 0; i < n; i++) {
		struct sspaces_err e = { 0 };
		struct sspaces_pool *p;
		struct cand c;

		pool_of[i] = UINT32_MAX;
		ret = probe(&devs[i], &c, &e);
		/* out of memory ends the scan, not this member (review L17) */
		if (ret == -ENOMEM)
			goto nomem;
		if (ret) {
			if (add_failed(s, devs[i].path, &e))
				goto nomem;
			continue;
		}
		p = pool_for(s, c.hdr.pool_guid);
		if (!p)
			goto nomem;
		pool_of[i] = (unsigned int)(p - s->pools);
		if (add_member(p, devs[i].path, &c, &member_of[i]))
			goto nomem;
		p->members[member_of[i]].dev = i;
	}
	for (i = 0; i < s->n_pools; i++) {
		/* the device of each member of pool i */
		for (j = 0; j < n; j++)
			if (pool_of[j] == i)
				dev_of[member_of[j]] = j;
		ret = choose_copy(&s->pools[i], devs, dev_of);
		if (!ret && !s->pools[i].error.code)
			ret = ss_pool_build(&s->pools[i]);
		if (ret)
			goto nomem;
	}
	free(pool_of);
	free(member_of);
	free(dev_of);
	return s;
nomem:
	free(pool_of);
	free(member_of);
	free(dev_of);
	sspaces_free(s);
	ss_fail(err, -ENOMEM, "out of memory");
	return NULL;
}

/**
 * sspaces_scan() - read the pools of a set of devices or images
 * @paths: the devices or images
 * @n: their number
 * @err: error for the whole scan
 *
 * Return: the result (free with sspaces_free()), or NULL with @err set.
 */
struct sspaces_set *sspaces_scan(const char *const *paths, unsigned int n,
				 struct sspaces_err *err)
{
	struct sspaces_set *s;
	struct ss_dev *devs;
	unsigned int i, n_open = 0;
	struct sspaces_err *open_err;

	if (n > SSPACES_MAX_DEVICES) {
		ss_fail(err, -EINVAL, "more than %u devices",
			SSPACES_MAX_DEVICES);
		return NULL;
	}
	devs = calloc(n ? n : 1, sizeof(*devs));
	open_err = calloc(n ? n : 1, sizeof(*open_err));
	if (!devs || !open_err) {
		free(devs);
		free(open_err);
		ss_fail(err, -ENOMEM, "out of memory");
		return NULL;
	}
	for (i = 0; i < n; i++) {
		if (ss_dev_open(&devs[n_open], paths[i], &open_err[i]))
			continue;
		n_open++;
	}
	s = ss_scan(devs, n_open, err);
	if (s) {
		/* kept open read-only for reading; closed by sspaces_free() */
		s->devs = devs;
		s->n_devs = n_open;
		devs = NULL;
		ss_health_refresh(s);
	} else {
		for (i = 0; i < n_open; i++)
			ss_dev_close(&devs[i]);
	}
	for (i = 0; s && i < n; i++) {
		if (!open_err[i].code)
			continue;
		if (add_failed(s, paths[i], &open_err[i])) {
			sspaces_free(s);
			s = NULL;
			ss_fail(err, -ENOMEM, "out of memory");
		}
	}
	free(devs);
	free(open_err);
	return s;
}

/**
 * sspaces_scan_mem() - read the pools of a set of buffers (tests, fuzzing)
 * @bufs: the member images; they must stay valid until sspaces_free()
 * @lens: their lengths
 * @n: their number
 * @err: error for the whole scan
 *
 * Return: the result (free with sspaces_free()), or NULL with @err set.
 */
struct sspaces_set *sspaces_scan_mem(const uint8_t *const *bufs,
				     const size_t *lens, unsigned int n,
				     struct sspaces_err *err)
{
	struct sspaces_set *s;
	struct ss_dev *devs;
	char (*names)[16];
	unsigned int i;

	if (n > SSPACES_MAX_DEVICES) {
		ss_fail(err, -EINVAL, "more than %u devices",
			SSPACES_MAX_DEVICES);
		return NULL;
	}
	devs = calloc(n ? n : 1, sizeof(*devs));
	names = calloc(n ? n : 1, sizeof(*names));
	if (!devs || !names) {
		free(devs);
		free(names);
		ss_fail(err, -ENOMEM, "out of memory");
		return NULL;
	}
	for (i = 0; i < n; i++) {
		snprintf(names[i], sizeof(names[i]), "mem%u", i);
		ss_dev_mem(&devs[i], names[i], bufs[i], lens[i]);
	}
	s = ss_scan(devs, n, err);
	if (s) {
		/* the buffers are the caller's and must outlive the set */
		s->devs = devs;
		s->n_devs = n;
		s->mem_names = names;
		ss_health_refresh(s);
	} else {
		free(devs);
		free(names);
	}
	return s;
}

/**
 * sspaces_free() - free a scan result
 * @s: the result (may be NULL)
 */
void sspaces_free(struct sspaces_set *s)
{
	unsigned int i, j;

	if (!s)
		return;
	for (i = 0; i < s->n_pools; i++) {
		struct sspaces_pool *p = &s->pools[i];

		for (j = 0; j < p->n_members; j++)
			free(p->members[j].path);
		free(p->members);
		ss_pool_clear(p);
		free(p->records);
		free(p->rec_data);
	}
	free(s->pools);
	for (i = 0; i < s->n_failed; i++)
		free(s->failed[i].path);
	free(s->failed);
	for (i = 0; s->devs && i < s->n_devs; i++)
		ss_dev_close(&((struct ss_dev *)s->devs)[i]);
	free(s->devs);
	free(s->mem_names);
	free(s);
}

/**
 * sspaces_guid_str() - a GUID as text (F-DISK-002 byte order)
 * @guid: 16 bytes in RFC 4122 order
 * @out: "{xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}", lower case
 */
void sspaces_guid_str(const uint8_t guid[SSPACES_GUID_LEN],
		      char out[SSPACES_GUID_STRLEN])
{
	const u8 *g = guid;

	snprintf(out, SSPACES_GUID_STRLEN,
		 "{%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
		 g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[9],
		 g[10], g[11], g[12], g[13], g[14], g[15]);
}

/**
 * ss_health_refresh() - health and staleness from the space stores
 * @set: a scan result whose devices are open
 *
 * For pools whose stores the facts cover (F-DB-012, F-MAP-014): a member
 * whose copy of a store is older, or whose extents a column record names,
 * is stale; extents named by column records count as missing in each
 * space's health. A store that cannot be read changes nothing here (a
 * reader of that space refuses it).
 */
void ss_health_refresh(struct sspaces_set *set)
{
	unsigned int i, j, k;

	for (i = 0; i < set->n_pools; i++) {
		struct sspaces_pool *p = &set->pools[i];
		struct ss_stale *st;
		u8 *old;
		int k1;

		if (p->error.code)
			continue;
		old = calloc(p->n_members ? p->n_members : 1, 1);
		st = calloc(p->n_spaces ? p->n_spaces : 1, sizeof(*st));
		if (!old || !st) {
			free(old);
			free(st);
			continue;
		}
		/* the stores first: which members are behind */
		k1 = ss_find_kind1(p);
		for (j = 0; j < p->n_spaces; j++) {
			struct sspaces_space *s = &p->spaces[j];
			struct sspaces_err err;

			if (ss_stale_load2(set, p, s, &st[j], old, k1, &err)) {
				memset(&st[j], 0, sizeof(st[j]));
				/*
				 * a store there but unreadable, not none (L3);
				 * the kind 1 space holds the stores, it has none
				 */
				st[j].failed = k1 >= 0 && (int)j != k1;
			}
			for (k = 0; st[j].used && k < s->n_extents; k++) {
				struct sspaces_drive *d =
					&p->drives[s->extents[k].drive];

				if (!ss_stale_has(&st[j], &s->extents[k]))
					continue;
				d->stale_extents++;
				if (d->member >= 0)
					old[d->member] = 1;
			}
		}
		for (j = 0; j < p->n_members; j++)
			if (old[j])
				p->members[j].stale = 1;
		/* then every space's health with that knowledge */
		for (j = 0; j < p->n_spaces; j++) {
			ss_space_health(p, &p->spaces[j],
					st[j].used ? &st[j] : NULL);
			/*
			 * review L3: without its column records the space is
			 * not known to be in step: Warning, not Healthy (the
			 * reader refuses it with the store's own message)
			 */
			if (st[j].failed &&
			    p->spaces[j].health == SSPACES_HEALTHY)
				p->spaces[j].health = SSPACES_DEGRADED;
			ss_stale_free(&st[j]);
		}
		ss_needed_health(p);
		ss_pool_health(p);
		free(st);
		free(old);
	}
}

#define TEXT_SLOTS	4
#define TEXT_BYTES	2048

const char *sspaces_text(const char *s)
{
	/* per thread: the export's connection threads print too (P8) */
	static _Thread_local char buf[TEXT_SLOTS][TEXT_BYTES];
	static _Thread_local unsigned int slot;
	const unsigned char *p;
	char *o;
	size_t n = 0;
	bool any = false;

	for (p = (const unsigned char *)s; *p; p++)
		if (*p < 0x20 || *p == 0x7F ||
		    (*p == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F))
			any = true;
	if (!any)
		return s;
	o = buf[slot++ % TEXT_SLOTS];
	for (p = (const unsigned char *)s; *p && n + 9 < TEXT_BYTES; p++) {
		if (*p < 0x20 || *p == 0x7F) {
			n += (size_t)snprintf(o + n, TEXT_BYTES - n, "\\x%02x", *p);
		} else if (*p == 0xC2 && p[1] >= 0x80 && p[1] <= 0x9F) {
			n += (size_t)snprintf(o + n, TEXT_BYTES - n,
					      "\\xc2\\x%02x", p[1]);
			p++;
		} else {
			o[n++] = (char)*p;
		}
	}
	o[n] = 0;
	return o;
}

int sspaces_parse_uint(const char *s, unsigned long max, unsigned long *out)
{
	unsigned long v = 0;

	if (!*s)
		return -EINVAL;
	for (; *s; s++) {
		if (*s < '0' || *s > '9' || v > (max - (unsigned long)(*s - '0')) / 10)
			return -EINVAL;
		v = v * 10 + (unsigned long)(*s - '0');
	}
	*out = v;
	return 0;
}
