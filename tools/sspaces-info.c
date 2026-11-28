// SPDX-License-Identifier: GPL-2.0-only
/*
 * sspaces-info - list the Storage Spaces pools on a set of devices or
 * images (spec 001 FR-002): pools, their drives (present, missing,
 * stale) and their virtual disks with layout and health. Read-only.
 *
 * --json uses the property names of Windows' storage cmdlets where they
 * exist (Get-StoragePool, Get-PhysicalDisk, Get-VirtualDisk).
 */
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sspaces.h"

static const char *const res_name[] = { "?", "Simple", "Mirror", "Parity" };
static const char *const health_name[] = { "Healthy", "Warning",
					    "Unhealthy" };

static void print_usage(FILE *f)
{
	fprintf(f, "Usage: sspaces-info [--json] [--all] [--records] DEVICE...\n"
		"List the Storage Spaces pools whose members are among the given\n"
		"devices or images. Nothing is written.\n\n"
		"  --json     machine-readable output\n"
		"  --all      also list the internal spaces\n"
		"  --records  also list the database records by type and version\n");
}

static const char *res_str(unsigned int r)
{
	return r < 4 ? res_name[r] : "?";
}

/*
 * present and in step: not stale (an older database copy or store, or
 * extents named by column records)
 */
static int drive_present(const struct sspaces_pool *p,
			 const struct sspaces_drive *d)
{
	return d->member >= 0 && !p->members[d->member].stale;
}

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

static void json_guid(const unsigned char *g)
{
	char s[SSPACES_GUID_STRLEN];

	sspaces_guid_str(g, s);
	json_str(s);
}

static void print_records(const struct sspaces_pool *p)
{
	/* every type on its own (review L33: 8 and up were counted as 0) */
	static unsigned int counts[256][256];
	unsigned int i, t, v;

	memset(counts, 0, sizeof(counts));

	for (i = 0; i < p->n_records; i++) {
		const struct sspaces_record *r = &p->records[i];

		counts[r->type][r->version]++;
	}
	for (t = 0; t < 256; t++)
		for (v = 0; v < 256; v++)
			if (counts[t][v])
				printf("  records: type %u version %u: %u\n",
				       t, v, counts[t][v]);
}

static void text_pool(const struct sspaces_pool *p, int all, int records)
{
	char g[SSPACES_GUID_STRLEN];
	unsigned int i;

	sspaces_guid_str(p->guid, g);
	printf("pool %s %s: version %u, sectors %llu/%llu, database sequence %llu, %s\n",
	       sspaces_text(p->name), g, p->version,
	       (unsigned long long)p->logical_sector,
	       (unsigned long long)p->physical_sector,
	       (unsigned long long)p->seq, health_name[p->health]);
	for (i = 0; i < p->n_drives; i++) {
		const struct sspaces_drive *d = &p->drives[i];

		sspaces_guid_str(d->guid, g);
		printf("  drive %s %s (%s, %s, %llu bytes): ", sspaces_text(d->name), g,
		       sspaces_text(d->model), sspaces_text(d->serial),
		       (unsigned long long)d->size);
		if (d->member < 0)
			printf("missing\n");
		else if (p->members[d->member].stale)
			printf("%s, stale (away while the pool changed; %u extents not in step)\n",
			       p->members[d->member].path, d->stale_extents);
		else
			printf("%s\n", p->members[d->member].path);
	}
	for (i = 0; i < p->n_members; i++)
		if (p->members[i].drive < 0)
			printf("  %s: not a member any more (retired)\n",
			       p->members[i].path);
	for (i = 0; i < p->n_spaces; i++) {
		const struct sspaces_space *s = &p->spaces[i];

		if (s->kind != 2 && !all)
			continue;
		sspaces_guid_str(s->guid, g);
		printf("  space %s %s: %s", sspaces_text(s->name), g, res_str(s->resiliency));
		if (s->resiliency == SSPACES_MIRROR)
			printf(" %u-way", s->copies);
		else if (s->resiliency == SSPACES_PARITY)
			printf(" %s", s->redundancy == 2 ? "dual" : "single");
		printf(", %llu bytes, %u columns, interleave %llu, %s, %s",
		       (unsigned long long)s->size, s->columns,
		       (unsigned long long)s->interleave,
		       s->thin ? "thin" : "fixed", health_name[s->health]);
		if (s->kind != 2)
			printf(", internal kind %u of %s", s->kind,
			       s->parent >= 0 ? sspaces_text(p->spaces[s->parent].name) : "-");
		printf("\n");
	}
	if (records)
		print_records(p);
}

static void json_drive(const struct sspaces_pool *p,
		       const struct sspaces_drive *d)
{
	int ok = drive_present(p, d);

	printf("{\"DriveGuid\":");
	json_guid(d->guid);
	printf(",\"Name\":");
	json_str(d->name);
	printf(",\"FriendlyName\":");
	json_str(d->model);
	printf(",\"SerialNumber\":");
	json_str(d->serial);
	printf(",\"Size\":%llu,\"DataAreaSize\":%llu,\"ExtentBytes\":%llu",
	       (unsigned long long)d->size, (unsigned long long)d->data_size,
	       (unsigned long long)d->allocated);
	printf(",\"HealthStatus\":\"%s\",\"OperationalStatus\":\"%s\",\"Path\":",
	       ok ? "Healthy" : "Warning",
	       ok ? "OK" : d->member >= 0 ? "Stale" : "Lost Communication");
	if (d->member >= 0)
		json_str(p->members[d->member].path);
	else
		printf("null");
	printf("}");
}

static void json_space(const struct sspaces_pool *p,
		       const struct sspaces_space *s)
{
	unsigned int i;

	printf("{\"FriendlyName\":");
	json_str(s->name);
	printf(",\"UniqueId\":");
	json_guid(s->guid);
	printf(",\"Kind\":%u,\"Internal\":%s,\"Size\":%llu,\"AllocatedSize\":%llu",
	       s->kind, s->kind == 2 ? "false" : "true",
	       (unsigned long long)s->size, (unsigned long long)s->allocated);
	printf(",\"ResiliencySettingName\":\"%s\"", res_str(s->resiliency));
	printf(",\"NumberOfDataCopies\":%u,\"PhysicalDiskRedundancy\":%u",
	       s->copies, s->redundancy);
	printf(",\"NumberOfColumns\":%u,\"Interleave\":%llu,\"ColumnExtentSize\":%llu",
	       s->columns, (unsigned long long)s->interleave,
	       (unsigned long long)s->col_extent);
	printf(",\"ProvisioningType\":\"%s\",\"HealthStatus\":\"%s\"",
	       s->thin ? "Thin" : "Fixed", health_name[s->health]);
	printf(",\"ExtentGroups\":%u,\"Parent\":", s->n_groups);
	if (s->parent >= 0)
		json_guid(p->spaces[s->parent].guid);
	else
		printf("null");
	printf(",\"extents\":[");
	for (i = 0; i < s->n_extents; i++) {
		const struct sspaces_extent *e = &s->extents[i];
		const struct sspaces_drive *d = &p->drives[e->drive];

		printf("%s{\"Group\":%llu,\"Column\":%u,\"Copy\":%u,\"DriveUnit\":%llu,\"Path\":",
		       i ? "," : "", (unsigned long long)e->vunit, e->column,
		       e->copy, (unsigned long long)e->dunit);
		if (d->member >= 0)
			json_str(p->members[d->member].path);
		else
			printf("null");
		printf(",\"PartitionOffset\":%llu}",
		       d->member >= 0 ? (unsigned long long)
		       p->members[d->member].part_start : 0ULL);
	}
	printf("]}");
}

static void json_pool(const struct sspaces_pool *p)
{
	unsigned long long size = 0, alloc = 0;
	unsigned int i, first;

	for (i = 0; i < p->n_drives; i++) {
		size += p->drives[i].data_size;
		alloc += p->drives[i].allocated;
	}
	printf("{\"FriendlyName\":");
	json_str(p->name);
	printf(",\"UniqueId\":");
	json_guid(p->guid);
	printf(",\"Version\":%u,\"LogicalSectorSize\":%llu,\"PhysicalSectorSize\":%llu",
	       p->version, (unsigned long long)p->logical_sector,
	       (unsigned long long)p->physical_sector);
	printf(",\"Size\":%llu,\"AllocatedSize\":%llu,\"HealthStatus\":\"%s\"",
	       size, alloc, health_name[p->health]);
	printf(",\"DatabaseSequence\":%llu", (unsigned long long)p->seq);
	printf(",\"members\":[");
	for (i = 0; i < p->n_drives; i++) {
		printf("%s", i ? "," : "");
		json_drive(p, &p->drives[i]);
	}
	printf("],\"retired_devices\":[");
	for (i = 0, first = 1; i < p->n_members; i++) {
		if (p->members[i].drive >= 0)
			continue;
		printf("%s", first ? "" : ",");
		first = 0;
		json_str(p->members[i].path);
	}
	printf("],\"virtual_disks\":[");
	for (i = 0; i < p->n_spaces; i++) {
		printf("%s", i ? "," : "");
		json_space(p, &p->spaces[i]);
	}
	printf("]}");
}

int main(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "json", no_argument, NULL, 'j' },
		{ "all", no_argument, NULL, 'a' },
		{ "records", no_argument, NULL, 'r' },
		{ "help", no_argument, NULL, 'h' },
		{ "version", no_argument, NULL, 'V' },
		{ NULL, 0, NULL, 0 },
	};
	struct sspaces_err err = { 0 };
	struct sspaces_set *s;
	int json = 0, all = 0, records = 0, c, rc = 0;
	unsigned int i, j, first = 1;

	while ((c = getopt_long(argc, argv, "h", opts, NULL)) != -1) {
		switch (c) {
		case 'j':
			json = 1;
			break;
		case 'a':
			all = 1;
			break;
		case 'r':
			records = 1;
			break;
		case 'h':
			print_usage(stdout);
			return 0;
		case 'V':
			printf("%s (linux-storage-spaces) %s\n", "sspaces-info",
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
	s = sspaces_scan((const char *const *)argv + optind,
			 (unsigned int)(argc - optind), &err);
	if (!s) {
		fprintf(stderr, "sspaces-info: %s\n", sspaces_text(err.msg));
		return 1;
	}
	for (i = 0; i < s->n_failed; i++) {
		fprintf(stderr, "sspaces-info: %s\n", sspaces_text(s->failed[i].err.msg));
		rc = 1;
	}
	if (json)
		printf("{\"pools\":[");
	for (i = 0; i < s->n_pools; i++) {
		const struct sspaces_pool *p = &s->pools[i];

		for (j = 0; j < p->n_members; j++)
			if (p->members[j].db_err.code)
				fprintf(stderr,
					"sspaces-info: warning: database copy left out: %s\n",
					sspaces_text(p->members[j].db_err.msg));
		if (p->error.code) {
			fprintf(stderr, "sspaces-info: %s\n",
				sspaces_text(p->error.msg));
			rc = 1;
			/* in JSON too, not only on stderr (review L14) */
			if (json) {
				char g[SSPACES_GUID_STRLEN];

				sspaces_guid_str(p->guid, g);
				printf("%s{\"UniqueId\":\"%s\",\"Refused\":", first ? "" : ",", g);
				json_str(p->error.msg);
				printf("}");
				first = 0;
			}
			continue;
		}
		if (json) {
			printf("%s", first ? "" : ",");
			first = 0;
			json_pool(p);
		} else {
			text_pool(p, all, records);
		}
	}
	if (json)
		printf("]}\n");
	sspaces_free(s);
	return rc;
}
