// SPDX-License-Identifier: GPL-2.0-only
/*
 * readspace.c - lab test tool (spec 002): read the user's space of the
 * pool on the given members through libsspaces, in full, into a sparse
 * image file.
 *
 * With --via-table, the space is read the way the kernel target reads
 * it (spec 003): sspaces_table() gives the table text, the shared engine
 * parses it (ssc_parse) and reads the members named in it.
 *
 * With --copy N, copy N of a mirror alone (a per-copy view).
 *
 * With --table-file FILE (spec 005 T022), the space is read through the
 * first table line of FILE as sspaces-setup --table [--read-write]
 * printed it (version 1 or 2); with --view N as well, through FILE's
 * view table line of copy N (sspaces-copy, --copy-views), whose id must
 * name the version 2 line's instance: the kernel's per-copy read.
 *
 * With --space NAME (first), the user space of that name in a pool with
 * several.
 *
 * Usage: readspace [--space NAME] [--via-table] [--copy N] OUT DEVICE...
 *        readspace [--space NAME] --table-file FILE [--view N] OUT DEVICE...
 * Exit status: 0 read in full, 1 a refusal or error, 2 usage.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include "sspaces.h"
#include "sspaces_core.h"

#define CHUNK	(4U << 20)

/* the engine reads the members by the paths of the table */
struct files {
	int fd[SSC_MAX_MEMBERS];
};

static int file_read(void *ctx, u32 member, u64 off, void *buf, size_t len)
{
	struct files *f = ctx;

	return pread(f->fd[member], buf, len, (off_t)off) == (ssize_t)len ?
	       0 : -EIO;
}

/* parse the table line and set up the engine over its members' files */
static int via_table(const char *line, struct ssc_space *sp, struct files *f)
{
	char *copy = strdup(line), *tok, *save = NULL, **argv;
	unsigned int argc = 0, i, m;
	char err[256];
	int ret;

	argv = calloc(strlen(line) / 2 + 2, sizeof(*argv));
	if (!copy || !argv)
		return -1;
	for (tok = strtok_r(copy, " ", &save); tok;
	     tok = strtok_r(NULL, " ", &save))
		argv[argc++] = tok;
	/* "0 <sectors> sspaces" first */
	ret = ssc_parse(sp, argc - 3, argv + 3, err, sizeof(err));
	if (ret) {
		fprintf(stderr, "readspace: table: %s\n", err);
		return -1;
	}
	/* the member paths follow the layout fields (version 2: 12) */
	for (i = 0, m = 3 + (sp->version == 1 ? 10 : 12); i < sp->n_members;
	     i++, m++)
		f->fd[i] = strcmp(argv[m], "-") ? open(argv[m], O_RDONLY) : -1;
	free(argv);
	free(copy);
	return 0;
}

/*
 * the first sspaces line of @path in *@line (malloc'd), and with @view
 * >= 0 the sspaces-copy line of that copy in @vline
 */
static int table_file(const char *path, int view, char **line, char *vline,
		      size_t vlen)
{
	FILE *f = fopen(path, "r");
	char *l = NULL;
	size_t cap = 0;
	ssize_t n;

	*line = NULL;
	while (f && (n = getline(&l, &cap, f)) > 0) {
		unsigned long long a, b;
		unsigned int c;
		char type[32];

		if (l[n - 1] == '\n')
			l[n - 1] = 0;
		if (sscanf(l, "%llu %llu %31s", &a, &b, type) != 3)
			continue;
		if (!*line && !strcmp(type, "sspaces"))
			*line = strdup(l);
		else if (view >= 0 && !strcmp(type, "sspaces-copy") &&
			 sscanf(l, "%*u %*u %*s %*u %*s %u", &c) == 1 &&
			 c == (unsigned int)view)
			snprintf(vline, vlen, "%s", l);
	}
	free(l);
	if (f)
		fclose(f);
	return !*line || (view >= 0 && !vline[0]) ? -1 : 0;
}

/* the view line parses (ssc_parse_copy) and names @sp's instance, @copy */
static int view_check(const char *vline, const struct ssc_space *sp, u32 copy)
{
	char *d = strdup(vline), *tok, *save = NULL, *argv[16], err[160];
	unsigned int argc = 0;
	u8 id[SSC_ID_LEN];
	u32 c;
	int ret;

	if (!d)
		return -1;
	for (tok = strtok_r(d, " ", &save); tok && argc < 16;
	     tok = strtok_r(NULL, " ", &save))
		argv[argc++] = tok;
	ret = argc < 4 ? -1 :
	      ssc_parse_copy(argc - 3, argv + 3, id, &c, err, sizeof(err));
	if (ret)
		fprintf(stderr, "readspace: view table: %s\n",
			argc < 4 ? "too short" : err);
	else if (sp->version != SSC_TABLE_VERSION_RW ||
		 memcmp(id, sp->id, SSC_ID_LEN) || c != copy || c >= sp->copies) {
		fprintf(stderr, "readspace: the view table names another instance or copy\n");
		ret = -1;
	}
	free(d);
	return ret;
}

static int all_zero(const unsigned char *p, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (p[i])
			return 0;
	return 1;
}

static int write_all(int fd, const unsigned char *b, size_t n)
{
	while (n) {
		ssize_t w = write(fd, b, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		b += w;
		n -= (size_t)w;
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct sspaces_reader *r = NULL;
	struct sspaces_err err = { 0 };
	struct sspaces_set *s;
	unsigned char *buf;
	unsigned int i, spi = 0, found = 0;
	unsigned long long off, size;
	int fd, rc = 1, tty;

	const char *want = NULL;
	int via;

	if (argc > 2 && !strcmp(argv[1], "--space")) {
		want = argv[2];
		argv += 2;
		argc -= 2;
	}
	via = argc > 1 && !strcmp(argv[1], "--via-table");
	struct ssc_space sp = { 0 };
	struct ssc_scratch scr;
	struct files fl;
	struct ssc_io io = { file_read, &fl };

	int copy = -1, view = -1;
	char *tfile = NULL, vline[256] = "";

	if (via) {
		argv++;
		argc--;
	}
	if (argc > 2 && !strcmp(argv[1], "--table-file")) {
		tfile = argv[2];
		via = 1;
		argv += 2;
		argc -= 2;
		if (argc > 2 && !strcmp(argv[1], "--view")) {
			view = atoi(argv[2]);
			argv += 2;
			argc -= 2;
		}
	}
	if (argc > 2 && !strcmp(argv[1], "--copy")) {
		copy = atoi(argv[2]);
		argv += 2;
		argc -= 2;
	}
	if (argc < 3) {
		fprintf(stderr, "Usage: readspace [--via-table] [--copy N] OUT DEVICE...\n"
			"       readspace --table-file FILE [--view N] OUT DEVICE...\n");
		return 2;
	}
	s = sspaces_scan((const char *const *)argv + 2,
			 (unsigned int)(argc - 2), &err);
	if (!s || s->n_pools != 1 || s->pools[0].error.code) {
		fprintf(stderr, "readspace: %s\n", !s ? err.msg :
			s->n_pools != 1 ? "not one pool" :
			s->pools[0].error.msg);
		sspaces_free(s);
		return 1;
	}
	for (i = 0; i < s->pools[0].n_spaces; i++)
		if (s->pools[0].spaces[i].kind == 2 &&
		    (!want || !strcmp(s->pools[0].spaces[i].name, want))) {
			spi = i;
			found++;
		}
	if (found != 1) {
		fprintf(stderr, "readspace: %u user spaces\n", found);
		goto out;
	}
	{
		struct sspaces_open_opts oo = { 0, copy };

		if (sspaces_space_open2(s, 0, spi, &oo, &r, &err))
			r = NULL;
	}
	if (!r) {
		fprintf(stderr, "readspace: %s\n", err.msg);
		goto out;
	}
	if (via) {
		char *line = NULL;

		if (tfile ? table_file(tfile, view, &line, vline,
				       sizeof(vline)) :
		    sspaces_table(r, &line, &err)) {
			fprintf(stderr, "readspace: no table\n");
			free(line);
			goto out;
		}
		if (via_table(line, &sp, &fl) || ssc_scratch_init(&scr, &sp) ||
		    (view >= 0 && view_check(vline, &sp, (u32)view))) {
			fprintf(stderr, "readspace: no table\n");
			free(line);
			goto out;
		}
		free(line);
	}
	buf = malloc(CHUNK);
	/* "-": the whole space in order to stdout (for sha256sum) */
	tty = !strcmp(argv[1], "-");
	fd = tty ? 1 : open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (!buf || fd < 0) {
		perror(argv[1]);
		free(buf);
		goto out;
	}
	size = sspaces_reader_size(r);
	for (off = 0; off < size; off += CHUNK) {
		size_t n = size - off < CHUNK ? size - off : CHUNK;

		if (via) {
			char e2[256];

			if (view >= 0 ? ssc_read_copy(&sp, &io, (u32)view, off,
						      buf, n, e2, sizeof(e2)) :
			    ssc_read(&sp, &io, &scr, off, buf, n, e2,
				     sizeof(e2))) {
				fprintf(stderr, "readspace: at %llu: %s\n",
					off, e2);
				break;
			}
		} else if (sspaces_read(r, off, buf, n, &err)) {
			fprintf(stderr, "readspace: at %llu: %s\n", off,
				err.msg);
			break;
		}
		if (tty ? write_all(fd, buf, n) :
		    !all_zero(buf, n) &&
		    pwrite(fd, buf, n, (off_t)off) != (ssize_t)n) {
			perror(argv[1]);
			break;
		}
	}
	if (off >= size && (tty || ftruncate(fd, (off_t)size) == 0))
		rc = 0;
	if (!tty)
		close(fd);
	free(buf);
out:
	if (via && sp.ext)
		ssc_free(&sp);
	sspaces_space_close(r);
	sspaces_free(s);
	return rc;
}
