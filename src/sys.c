// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * sysfs / debugfs helpers: runtime PM state of the GPU, the firmware trace,
 * driver bind/unbind, module reload and kernel fault injection.
 */
#include "lfwt.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <libgen.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

int sysfs_read(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	ssize_t n = read(fd, buf, len - 1);
	int e = n < 0 ? -errno : 0;

	close(fd);
	if (e)
		return e;
	buf[n] = 0;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		buf[--n] = 0;
	return 0;
}

int sysfs_write(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	ssize_t n = write(fd, val, strlen(val));
	int e = n < 0 ? -errno : 0;

	close(fd);
	return e;
}

/* /sys/dev/char/MAJ:MIN/device/<rel> of a render node. */
int dev_sysfs(const char *devpath, const char *rel, char *out, size_t len)
{
	struct stat sb;

	if (stat(devpath, &sb) < 0)
		return -errno;
	snprintf(out, len, "/sys/dev/char/%u:%u/device/%s", major(sb.st_rdev), minor(sb.st_rdev), rel);
	return 0;
}

int dev_power_read(const char *devpath, const char *leaf, char *buf, size_t len)
{
	char p[PATH_MAX], rel[64];

	snprintf(rel, sizeof(rel), "power/%s", leaf);
	int e = dev_sysfs(devpath, rel, p, sizeof(p));

	return e ? e : sysfs_read(p, buf, len);
}

int dev_power_write(const char *devpath, const char *leaf, const char *val)
{
	char p[PATH_MAX], rel[64];

	snprintf(rel, sizeof(rel), "power/%s", leaf);
	int e = dev_sysfs(devpath, rel, p, sizeof(p));

	return e ? e : sysfs_write(p, val);
}

int wait_runtime_status(const char *devpath, const char *want, uint32_t timeout_ms)
{
	char st[32];
	uint64_t end = now_ns() + (uint64_t)timeout_ms * 1000000ull;

	for (;;) {
		int e = dev_power_read(devpath, "runtime_status", st, sizeof(st));

		if (e)
			return e;
		if (strcmp(st, want) == 0)
			return 0;
		if (now_ns() > end)
			return -ETIME;
		usleep(5000);
	}
}

uint32_t autosuspend_delay_ms(const char *devpath)
{
	char buf[32];

	if (dev_power_read(devpath, "autosuspend_delay_ms", buf, sizeof(buf)))
		return 50;
	long v = strtol(buf, nullptr, 0);

	return v < 0 ? 0 : (uint32_t)v;
}

/* ------------------------------------------------------------ firmware trace */
int fw_debugfs_dir(char *out, size_t len)
{
	glob_t g;

	if (glob("/sys/kernel/debug/dri/*/pvr_fw", 0, nullptr, &g) != 0 || g.gl_pathc == 0) {
		globfree(&g);
		return -ENOENT;
	}
	snprintf(out, len, "%s", g.gl_pathv[0]);
	globfree(&g);
	return 0;
}

int fw_trace_copy(const char *dst)
{
	char dir[PATH_MAX], src[PATH_MAX + 16];

	if (fw_debugfs_dir(dir, sizeof(dir)))
		return -ENOENT;
	snprintf(src, sizeof(src), "%s/trace_0", dir);
	int in = open(src, O_RDONLY | O_CLOEXEC);

	if (in < 0)
		return -errno;
	int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

	if (out < 0) {
		close(in);
		return -errno;
	}
	char buf[65536];
	ssize_t n;

	while ((n = read(in, buf, sizeof(buf))) > 0)
		if (write(out, buf, (size_t)n) != n)
			break;
	close(in);
	close(out);
	return 0;
}

/*
 * Set the firmware trace mask (debugfs trace_mask) to `mask`; the old value
 * goes to `old` (a string, for fw_trace_mask_restore). 0 on success.
 */
int fw_trace_mask_set(unsigned long mask, char *old, size_t oldlen)
{
	char dir[PATH_MAX], p[PATH_MAX + 16], v[32];

	if (fw_debugfs_dir(dir, sizeof(dir)))
		return -ENOENT;
	snprintf(p, sizeof(p), "%s/trace_mask", dir);
	int e = sysfs_read(p, old, oldlen);

	if (e)
		return e;
	snprintf(v, sizeof(v), "0x%lx", mask);
	return sysfs_write(p, v);
}

void fw_trace_mask_restore(const char *old)
{
	char dir[PATH_MAX], p[PATH_MAX + 16];

	if (old[0] && fw_debugfs_dir(dir, sizeof(dir)) == 0) {
		snprintf(p, sizeof(p), "%s/trace_mask", dir);
		sysfs_write(p, old);
	}
}

/* ------------------------------------------------------------ bind / module */
/* The driver directory and the device name of a render node. */
static int driver_of(const char *devpath, char *drv, size_t dlen, char *name, size_t nlen)
{
	char p[PATH_MAX], link[PATH_MAX];
	int e = dev_sysfs(devpath, "", p, sizeof(p));

	if (e)
		return e;
	p[strlen(p) - 1] = 0;           /* drop the trailing '/' */
	ssize_t n = readlink(p, link, sizeof(link) - 1);

	if (n < 0)
		return -errno;
	link[n] = 0;
	snprintf(name, nlen, "%s", basename(link));
	char dl[PATH_MAX + 16];

	snprintf(dl, sizeof(dl), "%s/driver", p);
	if (!realpath(dl, drv))
		return -errno;
	(void)dlen;
	return 0;
}

int driver_unbind(const char *devpath, char *name, size_t nlen, char *drvdir, size_t dlen)
{
	int e = driver_of(devpath, drvdir, dlen, name, nlen);
	char p[PATH_MAX + 16];

	if (e)
		return e;
	snprintf(p, sizeof(p), "%s/unbind", drvdir);
	return sysfs_write(p, name);
}

int driver_bind(const char *drvdir, const char *name)
{
	char p[PATH_MAX + 16];

	snprintf(p, sizeof(p), "%s/bind", drvdir);
	return sysfs_write(p, name);
}

int run_cmd(const char *const argv[])
{
	fflush(nullptr);
	pid_t pid = fork();

	if (pid < 0)
		return -errno;
	if (pid == 0) {
		int nul = open("/dev/null", O_WRONLY);

		if (nul >= 0) {
			dup2(nul, 1);
			dup2(nul, 2);
		}
		execvp(argv[0], (char *const *)argv);
		_exit(127);
	}
	int s = 0;

	if (waitpid(pid, &s, 0) != pid)
		return -errno;
	return WIFEXITED(s) ? WEXITSTATUS(s) : 128;
}

/* Wait until a powervr render node can be opened again. */
enum result wait_device(struct dev *d, uint32_t timeout_ms)
{
	uint64_t end = now_ns() + (uint64_t)timeout_ms * 1000000ull;

	for (;;) {
		int saved = dup(2), nul = open("/dev/null", O_WRONLY);

		if (nul >= 0)
			dup2(nul, 2);
		enum result r = dev_open(d, nullptr);

		if (saved >= 0) {
			dup2(saved, 2);
			close(saved);
		}
		if (nul >= 0)
			close(nul);
		if (r == R_PASS)
			return R_PASS;
		if (now_ns() > end)
			return R_SETUP;
		usleep(50 * 1000);
	}
}

/* ------------------------------------------------------------ fault injection */
static const char *fault_dirs[2] = { "/sys/kernel/debug/failslab", "/sys/kernel/debug/fail_page_alloc" };
static bool fault_on[2];

static int fault_set(const char *dir, const char *leaf, const char *val)
{
	char p[PATH_MAX];

	snprintf(p, sizeof(p), "%s/%s", dir, leaf);
	return sysfs_write(p, val);
}

int fault_setup(unsigned which, uint32_t prob, uint32_t times)
{
	char v[32];

	for (int i = 0; i < 2; i++) {
		fault_on[i] = which & (1u << i);
		if (!fault_on[i])
			continue;
		const char *d = fault_dirs[i];
		int e;

		if (access(d, F_OK) != 0)
			return -ENOENT;
		snprintf(v, sizeof(v), "%u", prob);
		if ((e = fault_set(d, "probability", v)))
			return e;
		fault_set(d, "interval", "1");
		snprintf(v, sizeof(v), "%d", times ? (int)times : -1);
		fault_set(d, "times", v);
		fault_set(d, "task-filter", "Y");
		fault_set(d, "verbose", "0");
		fault_set(d, "ignore-gfp-wait", "N");
		if (i == 1) {
			fault_set(d, "ignore-gfp-highmem", "N");
			fault_set(d, "min-order", "0");
		}
	}
	return 0;
}

/* Turn fault injection on or off for this task (and the tasks it creates). */
int fault_task(bool on)
{
	if (!fault_on[0] && !fault_on[1])
		return 0;
	return sysfs_write("/proc/thread-self/make-it-fail", on ? "1" : "0");
}

void fault_teardown(void)
{
	fault_task(false);
	for (int i = 0; i < 2; i++)
		if (fault_on[i])
			fault_set(fault_dirs[i], "probability", "0");
}

/* ------------------------------------------------------------ which firmware */
/*
 * The last "FW version" line the driver logged. The clean-room firmware logs
 * "(build 1 OS)"; $LFWT_CLEAN_FW overrides the substring that identifies it.
 * Anything else, or no line at all, is treated as the proprietary firmware:
 * its output must not reach the clean room (README, "Clean-room note").
 */
enum fw_kind fw_identify(char *line, size_t len)
{
	const char *clean = getenv("LFWT_CLEAN_FW");
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	char buf[2048], last[2048] = "";
	bool found = false;

	if (!clean || !*clean)
		clean = "(build 1 OS)";
	if (line && len)
		line[0] = 0;
	if (fd < 0)
		return FW_UNKNOWN;
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf) - 1);

		if (n < 0 && errno == EPIPE)
			continue;
		if (n <= 0)
			break;
		buf[n] = 0;
		char *msg = strchr(buf, ';');

		msg = msg ? msg + 1 : buf;
		char *nl = strchr(msg, '\n');

		if (nl)
			*nl = 0;
		if (strstr(msg, "powervr") && strstr(msg, "FW version")) {
			found = true;
			snprintf(last, sizeof(last), "%s", msg);
		}
	}
	close(fd);
	if (!found)
		return FW_UNKNOWN;
	if (line && len)
		snprintf(line, len, "%s", last);
	return strstr(last, clean) ? FW_CLEAN : FW_PROPRIETARY;
}

const char *fw_kind_name(enum fw_kind k)
{
	return k == FW_CLEAN ? "clean-room" : k == FW_PROPRIETARY ? "PROPRIETARY" : "unknown (treated as proprietary)";
}

void fw_result_header(FILE *f)
{
	char line[256];
	enum fw_kind k = fw_identify(line, sizeof(line));

	fprintf(f, "# firmware: %s%s%s\n", fw_kind_name(k), line[0] ? " -- " : "", line);
	if (k != FW_CLEAN)
		fprintf(f, "# PROPRIETARY FIRMWARE RESULTS: test-tooling use only; never commit, document,\n"
			   "# or pass to the clean-room team.\n");
}

/* ------------------------------------------------------------ kernel log follower */
static const char kmsg_marker[] = "linuxfwtest: kmsg follow mark";

int kmsg_follow_open(struct kfollow *k)
{
	memset(k, 0, sizeof(*k));
	k->fd = open("/dev/kmsg", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (k->fd < 0)
		k->fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (k->fd < 0)
		return -errno;
	if (lseek(k->fd, 0, SEEK_END) < 0) {
		int e = -errno;

		close(k->fd);
		k->fd = -1;
		return e;
	}
	k->marked = write(k->fd, kmsg_marker, sizeof(kmsg_marker) - 1) > 0;
	return 0;
}

void kmsg_follow_read(struct kfollow *k, void (*cb)(double ms, const char *msg, void *arg), void *arg)
{
	char buf[2048];

	if (k->fd < 0)
		return;
	for (;;) {
		ssize_t n = read(k->fd, buf, sizeof(buf) - 1);

		if (n < 0 && errno == EPIPE)
			continue;       /* records were overwritten: go on with the next */
		if (n <= 0)
			break;
		buf[n] = 0;
		/* "prio,seq,usec,flags[,...];text\n[ KEY=value...]" */
		char *semi = strchr(buf, ';');
		unsigned long long us = 0;

		if (!semi || sscanf(buf, "%*u,%*u,%llu", &us) != 1)
			continue;
		char *msg = semi + 1, *nl = strchr(msg, '\n');

		if (nl)
			*nl = 0;
		if (!k->t0_us && (!k->marked || strstr(msg, kmsg_marker))) {
			k->t0_us = us;
			if (k->marked)
				continue;
		}
		if (cb)
			cb(((double)us - (double)k->t0_us) / 1000.0, msg, arg);
	}
}

void kmsg_follow_close(struct kfollow *k)
{
	if (k->fd >= 0)
		close(k->fd);
	k->fd = -1;
}
