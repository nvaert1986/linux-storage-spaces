// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces-setup - set up a Storage Spaces virtual disk as a read-only
 * device-mapper device through the dm-sspaces kernel target (spec 003).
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
#include <sys/stat.h>
#include <unistd.h>
#include <linux/dm-ioctl.h>
#include "sspaces.h"

#define CONTROL	"/dev/mapper/control"

static void print_usage(FILE *f)
{
	fprintf(f, "Usage: sspaces-setup [--name NAME] [--space NAME|GUID] [--copy N] DEVICE...\n"
		"       sspaces-setup --table [--space NAME|GUID] DEVICE...\n"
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
		"  --table         print the table instead of creating a device\n"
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
	return u.io.target_count == 1 &&
	       !strncmp(ts->target_type, "sspaces", DM_MAX_TYPE_NAME);
}

/* create @name read-only with the one target line @table */
static int dm_create(const char *name, const char *table)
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
	io->flags = DM_READONLY_FLAG;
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

	if (fd < 0) {
		perror(CONTROL);
		return 1;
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
		{ "help", no_argument, NULL, 'h' },
		{ "version", no_argument, NULL, 'V' },
		{ NULL, 0, NULL, 0 },
	};
	const char *name = NULL, *want = NULL;
	struct sspaces_err err = { 0 };
	struct sspaces_reader *r = NULL;
	unsigned int pool = 0, space = 0, i;
	struct sspaces_set *s;
	int c, table_only = 0, rc = 1, copy = -1;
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
	if (optind >= argc) {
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
				argv[i], "(for an image: losetup -r)");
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
	if (!name[0] || strchr(name, '/')) {
		fprintf(stderr, "sspaces-setup: give a device name with --name\n");
		goto out;
	}
	if (!dm_create(name, table)) {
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
