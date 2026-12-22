// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces-setup - set up a Storage Spaces virtual disk as a device-mapper
 * device through the dm-sspaces kernel target (spec 003): read-only, or
 * with --read-write (spec 005) writable through a version 2 table after
 * the userspace check and resync.
 *
 * The pool metadata is read and checked here, in userspace, with the
 * fuzzed library; the kernel only gets the validated table. The device is
 * created read-only through the device-mapper ioctls directly (no
 * libdevmapper), so this also runs in the test VMs' static init.
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/dm-ioctl.h>
#include "sspaces.h"

#define CONTROL	"/dev/mapper/control"
#define EXIT_RW_REFUSED	3	/* plan decision 3 */

static void print_usage(FILE *f)
{
	fprintf(f, "Usage: sspaces-setup [--name NAME] [--space NAME|GUID] [--copy N] DEVICE...\n"
		"       sspaces-setup --read-write [--compare-copies] [--name NAME]\n"
		"                     [--space NAME|GUID] DEVICE...\n"
		"       sspaces-setup --table [--read-write] [--space NAME|GUID] DEVICE...\n"
		"       sspaces-setup --remove NAME\n"
		"Set up a Storage Spaces virtual disk as the read-only device\n"
		"/dev/mapper/NAME through the dm-sspaces kernel target. The members\n"
		"must be block devices (for images: losetup -r). Nothing is ever\n"
		"written to them.\n\n"
		"  --name NAME     the device's name (default: the virtual disk's)\n"
		"  --space S       the virtual disk, by name or GUID (default: the\n"
		"                  only one)\n"
		"  --copy N        copy N of a mirror alone, without comparing (where\n"
		"                  the copies differ: set up each copy; default name\n"
		"                  SPACE-copyN)\n"
		"  --read-write    a writable device (simple and mirror spaces; exit 3\n"
		"                  when the space may not be written); no other host\n"
		"                  may use the pool while it is set up\n"
		"  --compare-copies with --read-write: compare every mirror copy with\n"
		"                  copy 0 first and repair what differs\n"
		"  --source-copy N with --compare-copies: copy N is the source of the\n"
		"                  comparison and of the resync (default 0)\n"
		"  --copy-views    with --read-write on a mirror: also the read-only\n"
		"                  per-copy views NAME-c0, NAME-c1 (NAME-c2)\n"
		"  --table         print the table instead of creating a device (with\n"
		"                  --read-write: the version 2 table, nothing written)\n"
		"  --remove NAME   remove the device NAME\n");
}

static void dm_init(struct dm_ioctl *io, size_t size, const char *name)
{
	memset(io, 0, size);
	io->version[0] = DM_VERSION_MAJOR;
	io->version[1] = 0;
	io->version[2] = 0;
	io->data_size = (__u32)size;
	io->data_start = sizeof(*io);
	if (name)
		snprintf(io->name, sizeof(io->name), "%s", name);
}

static int dm_simple(int fd, unsigned long cmd, const char *name,
		     __u32 flags)
{
	struct dm_ioctl io;

	dm_init(&io, sizeof(io), name);
	io.flags = flags;
	return ioctl(fd, cmd, &io);
}

/*
 * remove @name after a failed create; say so when even that fails, so no
 * empty device is left behind unnoticed (review L28)
 */
static void dm_cleanup(int fd, const char *name)
{
	if (dm_simple(fd, DM_DEV_REMOVE, name, 0))
		fprintf(stderr, "sspaces-setup: %s left behind: %s (dmsetup remove it)\n",
			sspaces_text(name), strerror(errno));
}

/*
 * the live table of @name has the sspaces target, or no table at all (an
 * empty device left by a failed setup): only then --remove removes it
 * (review L13: not any device-mapper device by name)
 */
static int is_ours(int fd, const char *name)
{
	union {
		struct dm_ioctl io;
		char b[sizeof(struct dm_ioctl) + 4096];
	} u;
	const struct dm_target_spec *ts;

	dm_init(&u.io, sizeof(u), name);
	if (ioctl(fd, DM_TABLE_STATUS, &u.io))
		return -1;
	if (!u.io.target_count)
		return 1;
	if (u.io.data_start + sizeof(*ts) > u.io.data_size)
		return 0;
	ts = (const struct dm_target_spec *)(u.b + u.io.data_start);
	/* 1 a space, 2 one of its per-copy views (spec 005 FR-080) */
	if (u.io.target_count != 1)
		return 0;
	if (!strncmp(ts->target_type, "sspaces", DM_MAX_TYPE_NAME))
		return 1;
	return !strncmp(ts->target_type, "sspaces-copy", DM_MAX_TYPE_NAME) ?
	       2 : 0;
}

/* re-read before resume: the state checked must still be the state */
struct recheck {
	int (*fn)(void *ctx);
	void *ctx;
};

/*
 * create @name with the one target line @table, read-only unless @rw;
 * @rc, when set, runs after the load and before the resume (plan, the
 * setup order step 4): a difference removes the device
 */
static int dm_create(const char *name, const char *table, int rw,
		     const struct recheck *rc)
{
	unsigned long long start, len;
	char type[DM_MAX_TYPE_NAME];
	struct dm_target_spec *ts;
	struct dm_ioctl *io;
	int fd, pos = 0, ret = -1;
	size_t size;

	if (sscanf(table, "%llu %llu %15s %n", &start, &len, type, &pos) != 3 ||
	    !pos) {
		fprintf(stderr, "sspaces-setup: bad table\n");
		return -1;
	}
	fd = open(CONTROL, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(CONTROL);
		return -1;
	}
	size = sizeof(*io) + sizeof(*ts) + strlen(table + pos) + 1;
	size = (size + 7) & ~(size_t)7;
	io = calloc(1, size);
	if (!io)
		goto out;
	if (dm_simple(fd, DM_DEV_CREATE, name, 0)) {
		fprintf(stderr, "sspaces-setup: create %s: %s\n", sspaces_text(name),
			strerror(errno));
		goto out;
	}
	dm_init(io, size, name);
	io->target_count = 1;
	io->flags = rw ? 0 : DM_READONLY_FLAG;
	ts = (struct dm_target_spec *)((char *)io + io->data_start);
	ts->sector_start = start;
	ts->length = len;
	snprintf(ts->target_type, sizeof(ts->target_type), "%s", type);
	strcpy((char *)(ts + 1), table + pos);
	if (ioctl(fd, DM_TABLE_LOAD, io)) {
		fprintf(stderr, "sspaces-setup: load the table: %s (see the kernel log)\n",
			strerror(errno));
		dm_cleanup(fd, name);
		goto out;
	}
	if (rc && rc->fn(rc->ctx)) {
		fprintf(stderr, "sspaces-setup: %s\n",
			"the pool changed during the setup (another writer?): device removed");
		dm_cleanup(fd, name);
		goto out;
	}
	/* resume: the device goes live */
	if (dm_simple(fd, DM_DEV_SUSPEND, name, 0)) {
		fprintf(stderr, "sspaces-setup: resume %s: %s\n", sspaces_text(name),
			strerror(errno));
		dm_cleanup(fd, name);
		goto out;
	}
	ret = 0;
out:
	free(io);
	close(fd);
	return ret;
}

static int dm_remove(const char *name)
{
	int fd = open(CONTROL, O_RDWR | O_CLOEXEC), ret;
	char v[DM_NAME_LEN];
	unsigned int c;

	if (fd < 0) {
		perror(CONTROL);
		return 1;
	}
	/*
	 * review P5: a space's per-copy views <name>-c0..c2 go first
	 * (FR-085), and only when they are views; a name that is a view
	 * itself has none
	 */
	for (c = 0; c < 3 && strlen(name) <= DM_NAME_LEN - 4 &&
	     is_ours(fd, name) == 1; c++) {
		snprintf(v, sizeof(v), "%.*s-c%c", DM_NAME_LEN - 4, name,
			 (char)('0' + c));
		if (is_ours(fd, v) == 2 && dm_simple(fd, DM_DEV_REMOVE, v, 0))
			fprintf(stderr, "sspaces-setup: remove %s: %s\n",
				sspaces_text(v), strerror(errno));
	}
	ret = is_ours(fd, name);
	if (ret <= 0) {
		if (ret < 0)
			fprintf(stderr, "sspaces-setup: remove %s: %s\n",
				sspaces_text(name), strerror(errno));
		else
			fprintf(stderr, "sspaces-setup: %s is not an sspaces device: not removed\n",
				sspaces_text(name));
		close(fd);
		return 1;
	}
	ret = dm_simple(fd, DM_DEV_REMOVE, name, 0);
	if (ret)
		fprintf(stderr, "sspaces-setup: remove %s: %s\n", sspaces_text(name),
			strerror(errno));
	close(fd);
	return ret ? 1 : 0;
}

/*
 * spec 005: the state a read-write setup leaves before the kernel claims
 * the members: every database copy's sequence and state, and the 8 KiB
 * of every table slot (plan, the setup order steps 2 and 4)
 */
struct rw_state {
	const char *const *paths;
	unsigned int n;
	uint64_t seq[64];
	uint16_t state[64];
	unsigned int n_slots;
	int slot_member[6];
	uint64_t slot_off[6];
	uint8_t slot[6][8192];
	int changed;
};

static int read_at(const char *path, uint64_t off, void *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return -1;
	n = pread(fd, buf, len, (off_t)off);
	close(fd);
	return n == (ssize_t)len ? 0 : -1;
}

/* the database copies' sequences and states, and the slots, as now */
static int rw_snapshot(struct rw_state *st, uint8_t (*slots)[8192])
{
	struct sspaces_err err;
	struct sspaces_set *s;
	unsigned int i, j;
	int ret = 0;

	s = sspaces_scan(st->paths, st->n, &err);
	if (!s || s->n_pools != 1 || s->pools[0].error.code)
		ret = -1;
	for (i = 0; !ret && i < s->pools[0].n_members && i < 64; i++) {
		const struct sspaces_member *m = &s->pools[0].members[i];

		for (j = 0; j < st->n; j++)
			if (!strcmp(m->path, st->paths[j]))
				break;
		if (j == st->n) {
			ret = -1;
			break;
		}
		if (slots) {
			st->seq[j] = m->db_seq;
			st->state[j] = m->db_state;
		} else if (st->seq[j] != m->db_seq ||
			   st->state[j] != m->db_state) {
			ret = -1;
		}
	}
	sspaces_free(s);
	for (i = 0; !ret && i < st->n_slots; i++) {
		static uint8_t now[8192];
		uint8_t *dst = slots ? slots[i] : now;

		if (read_at(st->paths[st->slot_member[i]], st->slot_off[i], dst,
			    sizeof(now)) ||
		    (!slots && memcmp(now, st->slot[i], sizeof(now))))
			ret = -1;
	}
	return ret;
}

static int rw_recheck(void *ctx)
{
	return rw_snapshot(ctx, NULL);
}

/*
 * --read-write (spec 005, plan "The setup order"): check, exclusive
 * opens, resync and clear, the version 2 table, close; then create and
 * load the writable device, re-read every database copy and slot, and
 * resume only when nothing changed
 */
/* the table of view @c of instance @id (target sspaces-copy, FR-080) */
static void view_table(char *t, size_t n, uint64_t sectors,
		       const uint8_t id[SSPACES_ID_LEN], unsigned int c)
{
	size_t at = (size_t)snprintf(t, n, "0 %llu sspaces-copy 1 ",
				     (unsigned long long)sectors);
	unsigned int k;

	for (k = 0; k < SSPACES_ID_LEN; k++)
		at += (size_t)snprintf(t + at, n - at, "%02x", id[k]);
	snprintf(t + at, n - at, " %u", c);
}

/*
 * FR-080, FR-083, FR-085: the views <name>-c<N>, read-only, after the
 * read-write device is live; on any failure every view made so far and
 * the read-write device are removed (its clean release runs)
 */
static int make_views(const char *name, uint64_t sectors,
		      const uint8_t id[SSPACES_ID_LEN], unsigned int copies)
{
	char vname[200], t[160];
	unsigned int c, k;

	for (c = 0; c < copies; c++) {
		snprintf(vname, sizeof(vname), "%s-c%u", name, c);
		view_table(t, sizeof(t), sectors, id, c);
		if (dm_create(vname, t, 0, NULL)) {
			for (k = c; k-- > 0;) {
				snprintf(vname, sizeof(vname), "%s-c%u", name, k);
				dm_remove(vname);
			}
			dm_remove(name);
			fprintf(stderr, "sspaces-setup: a view could not be created: %s %s\n",
				"the views and", "the read-write device were removed");
			return 1;
		}
	}
	for (c = 0; c < copies; c++)
		printf("/dev/mapper/%s-c%u\n", name, c);
	return 0;
}

static int setup_rw(const struct sspaces_set *s, unsigned int pool,
		    unsigned int space, const char *name, int table_only,
		    int compare, int source, int views)
{
	static struct rw_state st;
	const struct sspaces_rw_verdict *v;
	const struct sspaces_pool *p = &s->pools[pool];
	struct recheck rc = { rw_recheck, &st };
	struct sspaces_writer *w = NULL;
	struct sspaces_err err;
	const char *paths[64];
	char *table = NULL;
	uint8_t id[SSPACES_ID_LEN];
	unsigned int i, j;
	int ret, out = 1;

	/* the instance id: 128 random bits (FR-062) */
	if (getrandom(id, sizeof(id), 0) != (ssize_t)sizeof(id)) {
		perror("sspaces-setup: getrandom");
		return 1;
	}
	if (table_only) {
		ret = sspaces_rw_table(s, pool, space, id, &table, &err);
		if (ret) {
			fprintf(stderr, "sspaces-setup: %s\n", sspaces_text(err.msg));
			return ret == -EROFS ? EXIT_RW_REFUSED : 1;
		}
		printf("%s\n", table);
		/* and the view tables (FR-080), as the setup would load them */
		for (i = 0; views && i < p->spaces[space].copies; i++) {
			char t[160];

			view_table(t, sizeof(t), p->spaces[space].size / 512, id,
				   i);
			printf("%s\n", t);
		}
		free(table);
		return 0;
	}
	if (!name)
		name = p->spaces[space].name;
	if (!name[0] || strchr(name, '/') || strlen(name) > DM_NAME_LEN - 1) {
		fprintf(stderr, "sspaces-setup: %s (%d bytes at most)\n",
			"give a device name with --name",
			DM_NAME_LEN - 1);
		return 1;
	}
	/* review P6, P5: the views' names fit and are free, before any write */
	if (views && strlen(name) > DM_NAME_LEN - 4) {
		fprintf(stderr, "sspaces-setup: %s\n",
			"the name is too long for its views' names (NAME-cN)");
		return 2;
	}
	if (views) {
		int cfd = open(CONTROL, O_RDWR | O_CLOEXEC);
		char vname[DM_NAME_LEN];

		for (i = 0; cfd >= 0 && i < p->spaces[space].copies; i++) {
			snprintf(vname, sizeof(vname), "%.*s-c%c",
				 DM_NAME_LEN - 4, name, (char)('0' + i % 10));
			if (is_ours(cfd, vname) >= 0) {
				fprintf(stderr, "sspaces-setup: %s exists already\n",
					sspaces_text(vname));
				close(cfd);
				return 1;
			}
		}
		if (cfd >= 0)
			close(cfd);
	}
	ret = sspaces_writer_open(s, pool, space,
				  (compare ? SSPACES_WRITE_COMPARE : 0) |
				  (source >= 0 ? SSPACES_WRITE_SOURCE(source) : 0),
				  &w, &err);
	if (ret) {
		fprintf(stderr, "sspaces-setup: %s\n", sspaces_text(err.msg));
		if (ret == -EBUSY)
			fprintf(stderr, "sspaces-setup: a member is in use elsewhere\n");
		return ret == -EROFS ? EXIT_RW_REFUSED : 1;
	}
	v = sspaces_writer_verdict(w);
	if (v->table_state == SSPACES_TABLE_MARKS ||
	    v->table_state == SSPACES_TABLE_TORN)
		fprintf(stderr, "sspaces-setup: %s: the copies were brought in step from copy 0\n",
			v->table_state == SSPACES_TABLE_TORN ?
			"a torn or invalid table slot (a full resync)" :
			"marked groups in the dirty region table");
	{
		char line[512];

		if (sspaces_writer_report(w, line, sizeof(line)) > 0)
			fprintf(stderr, "sspaces-setup: %s\n", line);
	}
	ret = sspaces_writer_table(w, id, &table, &err);
	memset(&st, 0, sizeof(st));
	for (i = 0; i < p->n_members && i < 64; i++)
		paths[i] = p->members[i].path;
	st.paths = paths;
	st.n = i;
	for (j = 0; !ret && j < v->drt.n_slots && j < 6; j++) {
		st.slot_member[j] = v->drt.slots[j].member;
		st.slot_off[j] = v->drt.slots[j].off;
		st.n_slots++;
	}
	/* the release writes the clean table; the members close */
	if (sspaces_writer_close(w, &err) && !ret) {
		fprintf(stderr, "sspaces-setup: %s\n", sspaces_text(err.msg));
		ret = -EIO;
	}
	if (ret) {
		free(table);
		return 1;
	}
	if (rw_snapshot(&st, st.slot)) {
		fprintf(stderr, "sspaces-setup: the pool could not be read back\n");
		free(table);
		return 1;
	}
	if (!dm_create(name, table, 1, &rc)) {
		fprintf(stderr, "sspaces-setup: /dev/mapper/%s is ready (read-write). %s\n",
			sspaces_text(name),
			"No other host may use the pool until it is removed.");
		fprintf(stderr, "sspaces-setup: %s\n",
			"after a crash, set it up read-write on Linux once before Windows uses it");
		out = views ? make_views(name, p->spaces[space].size / 512, id,
					 p->spaces[space].copies) : 0;
	}
	free(table);
	return out;
}

/* the user's space to set up: by name or GUID, or the only one */
static int pick_space(const struct sspaces_set *s, const char *want,
		      unsigned int *pool, unsigned int *space)
{
	unsigned int i, j, found = 0;

	for (i = 0; i < s->n_pools; i++) {
		const struct sspaces_pool *p = &s->pools[i];

		if (p->error.code)
			continue;
		for (j = 0; j < p->n_spaces; j++) {
			const struct sspaces_space *sp = &p->spaces[j];
			char g[SSPACES_GUID_STRLEN];

			if (sp->kind != 2)
				continue;
			sspaces_guid_str(sp->guid, g);
			if (want && strcmp(want, sp->name) &&
			    strcasecmp(want, g))
				continue;
			*pool = i;
			*space = j;
			found++;
		}
	}
	return found == 1 ? 0 : found ? -2 : -1;
}

int main(int argc, char **argv)
{
	unsigned long v;
	static const struct option opts[] = {
		{ "name", required_argument, NULL, 'n' },
		{ "space", required_argument, NULL, 's' },
		{ "table", no_argument, NULL, 't' },
		{ "remove", required_argument, NULL, 'r' },
		{ "copy", required_argument, NULL, 'c' },
		{ "read-write", no_argument, NULL, 'w' },
		{ "compare-copies", no_argument, NULL, 'C' },
		{ "source-copy", required_argument, NULL, 'N' },
		{ "copy-views", no_argument, NULL, 'v' },
		{ "help", no_argument, NULL, 'h' },
		{ "version", no_argument, NULL, 'V' },
		{ NULL, 0, NULL, 0 },
	};
	const char *name = NULL, *want = NULL;
	struct sspaces_err err = { 0 };
	struct sspaces_reader *r = NULL;
	unsigned int pool = 0, space = 0, i;
	struct sspaces_set *s;
	int c, table_only = 0, rc = 1, copy = -1, rw = 0, compare = 0;
	int source = -1, views = 0;
	char copyname[160];
	char *table = NULL;

	while ((c = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
		switch (c) {
		case 'n':
			name = optarg;
			break;
		case 's':
			want = optarg;
			break;
		case 't':
			table_only = 1;
			break;
		case 'r':
			return dm_remove(optarg);
		case 'c':
			if (sspaces_parse_uint(optarg, INT_MAX, &v))
				copy = -1;
			else
				copy = (int)v;
			if (copy < 0) {
				print_usage(stderr);
				return 2;
			}
			break;
		case 'w':
			rw = 1;
			break;
		case 'C':
			compare = 1;
			break;
		case 'N':
			if (sspaces_parse_uint(optarg, 2, &v)) {
				print_usage(stderr);
				return 2;
			}
			source = (int)v;
			break;
		case 'v':
			views = 1;
			break;
		case 'h':
			print_usage(stdout);
			return 0;
		case 'V':
			printf("%s (linux-storage-spaces) %s\n", "sspaces-setup",
			       SSPACES_VERSION);
			return 0;
		default:
			print_usage(stderr);
			return 2;
		}
	}
	/* FR-004 and decision 2; the dry view never resyncs */
	if (optind >= argc || (rw && copy >= 0) || (compare && !rw) ||
	    (compare && table_only) || (source >= 0 && !compare) ||
	    (views && (!rw || copy >= 0))) {
		print_usage(stderr);
		return 2;
	}
	/*
	 * the table names the members by these paths and the kernel resolves
	 * them in its own context: a relative path is made absolute (review
	 * L27)
	 */
	for (i = (unsigned int)optind; i < (unsigned int)argc; i++) {
		char cwd[PATH_MAX], *full;

		if (argv[i][0] == '/' || !getcwd(cwd, sizeof(cwd)))
			continue;
		if (asprintf(&full, "%s/%s", cwd, argv[i]) < 0) {
			fprintf(stderr, "sspaces-setup: out of memory\n");
			return 1;
		}
		argv[i] = full;
	}
	for (i = (unsigned int)optind; !table_only && i < (unsigned int)argc;
	     i++) {
		struct stat st;

		if (!stat(argv[i], &st) && !S_ISBLK(st.st_mode)) {
			fprintf(stderr, "sspaces-setup: %s is not a block device %s\n",
				argv[i], rw ? "(for an image: losetup)" :
				"(for an image: losetup -r)");
			return 2;
		}
	}
	s = sspaces_scan((const char *const *)argv + optind,
			 (unsigned int)(argc - optind), &err);
	if (!s) {
		fprintf(stderr, "sspaces-setup: %s\n", sspaces_text(err.msg));
		return 1;
	}
	for (i = 0; i < s->n_failed; i++)
		fprintf(stderr, "sspaces-setup: %s\n", sspaces_text(s->failed[i].err.msg));
	for (i = 0; i < s->n_pools; i++)
		if (s->pools[i].error.code)
			fprintf(stderr, "sspaces-setup: %s\n",
				s->pools[i].error.msg);
	c = pick_space(s, want, &pool, &space);
	if (c) {
		fprintf(stderr, "sspaces-setup: %s\n", c == -2 ?
			"more than one virtual disk: choose one with --space" :
			"no such virtual disk");
		goto out;
	}
	if (rw) {
		/* FR-081: views of a mirror only */
		if (views &&
		    s->pools[pool].spaces[space].resiliency != SSPACES_MIRROR) {
			fprintf(stderr, "sspaces-setup: --copy-views: %s %s\n",
				sspaces_text(s->pools[pool].spaces[space].name),
				"is not a mirror: it has no copies");
			rc = 2;
			goto out;
		}
		rc = setup_rw(s, pool, space, name, table_only, compare, source,
			      views);
		goto out;
	}
	/* the same checks as every reader: what it refuses, setup refuses */
	{
		struct sspaces_open_opts oo = { 0, copy };

		c = sspaces_space_open2(s, pool, space, &oo, &r, &err);
	}
	if (c || sspaces_table(r, &table, &err)) {
		fprintf(stderr, "sspaces-setup: %s\n", sspaces_text(err.msg));
		goto out;
	}
	if (table_only) {
		printf("%s\n", table);
		rc = 0;
		goto out;
	}
	if (!name && copy >= 0) {
		snprintf(copyname, sizeof(copyname), "%s-copy%d",
			 s->pools[pool].spaces[space].name, copy);
		name = copyname;
	}
	if (!name)
		name = s->pools[pool].spaces[space].name;
	if (!name[0] || strchr(name, '/') || strlen(name) > DM_NAME_LEN - 1) {
		fprintf(stderr, "sspaces-setup: %s (%d bytes at most)\n",
			"give a device name with --name",
			DM_NAME_LEN - 1);
		goto out;
	}
	if (!dm_create(name, table, 0, NULL)) {
		fprintf(stderr, "sspaces-setup: /dev/mapper/%s is ready (read-only)\n",
			sspaces_text(name));
		rc = 0;
	}
out:
	free(table);
	sspaces_space_close(r);
	sspaces_free(s);
	return rc;
}
