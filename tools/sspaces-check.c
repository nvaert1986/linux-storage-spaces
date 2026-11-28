// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces-check - check a Storage Spaces pool's metadata and redundancy
 * (spec 004). Read-only: it never repairs and never writes to a member.
 *
 * Exit status (fsck style, bits): 0 consistent; 4 inconsistencies or a
 * degraded state found; 8 something could not be checked; 16 usage.
 */
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sspaces.h"

static const char *const sev_name[] = { "info", "warning", "error",
					 "unchecked" };

struct out {
	const struct sspaces_set *set;
	int json;
	unsigned int count[4];
};

static void json_str(const char *s)
{
	putchar('"');
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;

		if (c == '"' || c == '\\')
			printf("\\%c", c);
		else if (c < 0x20)
			printf("\\u%04x", c);
		else
			putchar(c);
	}
	putchar('"');
}

static void on_finding(const struct sspaces_finding *f, void *ctx)
{
	struct out *o = ctx;
	const struct sspaces_pool *p = f->pool >= 0 ?
		&o->set->pools[f->pool] : NULL;
	const char *pool = p && p->name ? p->name : "";
	const char *space = p && f->space >= 0 ?
		p->spaces[f->space].name : NULL;

	o->count[f->severity]++;
	if (o->json) {
		printf("{\"severity\":\"%s\",\"pool\":", sev_name[f->severity]);
		json_str(pool);
		printf(",\"space\":");
		if (space)
			json_str(space);
		else
			printf("null");
		printf(",\"member\":");
		if (p && f->member >= 0)
			json_str(p->members[f->member].path);
		else
			printf("null");
		printf(",\"offset\":%llu,\"length\":%llu,\"message\":",
		       (unsigned long long)f->off,
		       (unsigned long long)f->len);
		json_str(f->msg);
		printf("}\n");
		return;
	}
	printf("%-9s %s", sev_name[f->severity], sspaces_text(f->msg));
	if (f->len)
		printf(" [bytes %llu to %llu of the space]",
		       (unsigned long long)f->off,
		       (unsigned long long)(f->off + f->len));
	printf("\n");
}

static void print_usage(FILE *f)
{
	fprintf(f, "Usage: sspaces-check [--json] [--sample N] [--space NAME|GUID] DEVICE...\n"
		"Check the metadata and the redundancy (mirror copies, parity) of\n"
		"the Storage Spaces pools on the given devices or images.\n"
		"Read-only: nothing is repaired or written.\n\n"
		"  --json        findings as JSON lines\n"
		"  --sample N    check one row in N (default: every row)\n"
		"  --space S     only this virtual disk (name or GUID)\n\n"
		"Exit status: 0 consistent; 4 inconsistencies or a degraded\n"
		"state found; 8 something could not be checked; 16 usage.\n");
}

int main(int argc, char **argv)
{
	unsigned long v;
	static const struct option opts[] = {
		{ "json", no_argument, NULL, 'j' },
		{ "sample", required_argument, NULL, 'n' },
		{ "space", required_argument, NULL, 's' },
		{ "help", no_argument, NULL, 'h' },
		{ "version", no_argument, NULL, 'V' },
		{ NULL, 0, NULL, 0 },
	};
	struct sspaces_check_opts co = { 1, NULL };
	struct sspaces_err err = { 0 };
	struct out o = { 0 };
	struct sspaces_set *s;
	int c, rc;

	while ((c = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
		switch (c) {
		case 'j':
			o.json = 1;
			break;
		case 'n':
			if (sspaces_parse_uint(optarg, UINT_MAX, &v) || !v) {
				print_usage(stderr);
				return 16;
			}
			co.sample = (unsigned int)v;
			break;
		case 's':
			co.space = optarg;
			break;
		case 'h':
			print_usage(stdout);
			return 0;
		case 'V':
			printf("%s (linux-storage-spaces) %s\n", "sspaces-check",
			       SSPACES_VERSION);
			return 0;
		default:
			print_usage(stderr);
			return 16;
		}
	}
	if (optind >= argc) {
		print_usage(stderr);
		return 16;
	}
	s = sspaces_scan((const char *const *)argv + optind,
			 (unsigned int)(argc - optind), &err);
	if (!s) {
		fprintf(stderr, "sspaces-check: %s\n", sspaces_text(err.msg));
		return 8;
	}
	o.set = s;
	rc = sspaces_check(s, &co, on_finding, &o);
	if (!o.json)
		printf("sspaces-check: %u errors, %u warnings, %u not checked, %u notes%s\n",
		       o.count[SSPACES_ERROR], o.count[SSPACES_WARNING],
		       o.count[SSPACES_UNCHECKED], o.count[SSPACES_INFO],
		       rc ? "" : ": consistent");
	sspaces_free(s);
	return rc;
}
