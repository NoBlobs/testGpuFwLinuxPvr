// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Leak accounting (plan step 7.4): a snapshot of what a leak in the driver or
 * in the firmware object handling would grow, taken before and after a series
 * of operations once everything they made is gone.
 *
 * Counters that must come back exactly: this process's open fds and memory
 * mappings, the DRM clients of the device, the dma-bufs of the system.
 * Kernel memory that may move by a margin: Shmem (GEM objects live there) and
 * unreclaimable slab (kernel objects, firmware object bookkeeping).
 */
#include "lfwt.h"
#include "leak.h"

#include <dirent.h>
#include <glob.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static long count_dir(const char *path)
{
	DIR *d = opendir(path);
	long n = 0;

	if (!d)
		return -1;
	for (struct dirent *e; (e = readdir(d));)
		n += e->d_name[0] != '.';
	closedir(d);
	return n;
}

static long count_lines(const char *path)
{
	FILE *f = fopen(path, "re");
	char line[512];
	long n = 0;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		n++;
	fclose(f);
	return n;
}

/* "Key:   1234 kB" from a /proc file, or -1. */
static long proc_kb(const char *path, const char *key)
{
	FILE *f = fopen(path, "re");
	char line[256];
	long v = -1;
	const size_t kl = strlen(key);

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (!strncmp(line, key, kl) && line[kl] == ':') {
			v = strtol(line + kl + 1, nullptr, 10);
			break;
		}
	fclose(f);
	return v;
}

/* Clients of the powervr device in DRM debugfs (lines after the header), or -1. */
static long drm_clients(void)
{
	glob_t g;
	long n = -1;

	if (glob("/sys/kernel/debug/dri/*/name", 0, nullptr, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc && n < 0; i++) {
			char name[128] = "", p[PATH_MAX];

			if (sysfs_read(g.gl_pathv[i], name, sizeof(name)) || !strstr(name, "powervr"))
				continue;
			snprintf(p, sizeof(p), "%.*s/clients", (int)(strlen(g.gl_pathv[i]) - 5), g.gl_pathv[i]);
			long l = count_lines(p);

			n = l > 0 ? l - 1 : l;
		}
	}
	globfree(&g);
	return n;
}

/* dma-bufs of the system ("Total N objects" in debugfs), or -1. */
static long dmabufs(void)
{
	FILE *f = fopen("/sys/kernel/debug/dma_buf/bufinfo", "re");
	char line[512];
	long n = -1;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "Total %ld objects", &n) == 1)
			break;
	fclose(f);
	return n;
}

void leak_settle(const struct dev *d)
{
	/* drm_sched frees finished jobs from a worker, the firmware cleans up contexts later */
	usleep(300 * 1000);
	wait_runtime_status(d->path, "suspended", autosuspend_delay_ms(d->path) + 1000);
}

void leak_snapshot(struct leak_snap *s)
{
	s->fds = count_dir("/proc/self/fd");
	s->maps = count_lines("/proc/self/maps");
	s->clients = drm_clients();
	s->dmabufs = dmabufs();
	s->shmem_kb = proc_kb("/proc/meminfo", "Shmem");
	s->sunreclaim_kb = proc_kb("/proc/meminfo", "SUnreclaim");
}

static void exact(struct report *r, const char *what, const char *name, long a, long b, char *det,
		  size_t len)
{
	size_t l = strlen(det);

	if (a < 0 || b < 0)
		return;
	EXPECT(r, b <= a, "%s: %s %ld -> %ld", what, name, a, b);
	if (b != a)
		snprintf(det + l, len - l, "%s%s %+ld", l ? ", " : "", name, b - a);
}

static void approx(struct report *r, const char *what, const char *name, long a, long b, long slack,
		   char *det, size_t len)
{
	size_t l = strlen(det);

	if (a < 0 || b < 0)
		return;
	EXPECT(r, b - a <= slack, "%s: %s grew by %ld kB (margin %ld kB)", what, name, b - a, slack);
	snprintf(det + l, len - l, "%s%s %+ld kB", l ? ", " : "", name, b - a);
}

void leak_compare(struct report *r, const char *what, const struct leak_snap *a,
		  const struct leak_snap *b, long slack_kb, char *det, size_t len)
{
	det[0] = 0;
	exact(r, what, "fds", a->fds, b->fds, det, len);
	exact(r, what, "maps", a->maps, b->maps, det, len);
	exact(r, what, "DRM clients", a->clients, b->clients, det, len);
	exact(r, what, "dma-bufs", a->dmabufs, b->dmabufs, det, len);
	approx(r, what, "Shmem", a->shmem_kb, b->shmem_kb, slack_kb, det, len);
	approx(r, what, "SUnreclaim", a->sunreclaim_kb, b->sunreclaim_kb, slack_kb, det, len);
}
