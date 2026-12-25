// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Firmware commands the kernel never sends (plan steps 4.3, 4.c, 4.f), through
 * the test-only kernel patch patch/linux/1001, which adds
 * /sys/kernel/debug/dri/N/pvr_test/kccb_inject. This file only writes text
 * lines ("<command> key=value ..."); the kernel builds the commands.
 *
 * For every command: the valid case must be executed; out-of-range values must
 * be consumed without the firmware stopping (executed or ignored, never a
 * timeout); the command repeated 50 times; and, with --rec, sent while a
 * replay runs, which must still match. Afterwards a HEALTH_CHECK must still
 * execute and contexts must work. The oracles are generic on purpose: no
 * expectation comes from another firmware's behaviour.
 */
#include "lfwt.h"
#include "stream.h"
#include "inject.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct fwcmd {
	const char *name;
	const char *valid;
	const char *bad[4];     /* out-of-range or unusual values */
};

/*
 * Left out on purpose: "os_state osid=0 state=2" (takes this OS offline) and
 * "regconfig op=101" (adds register writes to every kick; which registers are
 * harmless is not known here).
 */
static const struct fwcmd fwcmds[] = {
	{ "slcflushinval", "slcflushinval inval=1",
	  { "slcflushinval inval=0 addr=0x8000000000 size=0x1000", "slcflushinval dm_context=1 ctx=0",
	    "slcflushinval addr=0xffffffffffff size=0xffffffffffffffff" } },
	{ "bp", "bp flags=0",
	  { "bp flags=0 dm=99 bp_dm=99", "bp flags=0 mem_ctx=0xffffffff" } },
	{ "zs_backing", "zs_backing addr=0 done=0", { "zs_backing addr=0xdeadbeef done=1" } },
	{ "zs_unbacking", "zs_unbacking addr=0 done=0", { "zs_unbacking addr=0xdeadbeef done=1" } },
	{ "regconfig", "regconfig op=102",
	  { "regconfig op=103", "regconfig op=104", "regconfig op=99 type=99" } },
	{ "hwperf_update", "hwperf_update opcode=1 mask=0",
	  { "hwperf_update opcode=2", "hwperf_update opcode=99 mask=0xffffffffffffffff" } },
	{ "hwperf_ctrl_blks", "hwperf_ctrl_blks enable=0 num=0",
	  { "hwperf_ctrl_blks enable=1 num=1 block=0xffff", "hwperf_ctrl_blks enable=1 num=99" } },
	{ "hwperf_custom", "hwperf_custom num=0", { "hwperf_custom block=0xffff num=8 addr=0" } },
	{ "hwperf_enable_blks", "hwperf_enable_blks num=0", { "hwperf_enable_blks num=4 addr=0" } },
	{ "hwperf_da_blks", "hwperf_da_blks num=0", { "hwperf_da_blks num=4 addr=0" } },
	{ "coreclk", "coreclk speed=1000000000", { "coreclk speed=0", "coreclk speed=0xffffffff" } },
	{ "pdvfs_max", "pdvfs_max opp=0", { "pdvfs_max opp=0xffffffff" } },
	{ "pdvfs_min", "pdvfs_min opp=0", { "pdvfs_min opp=0xffffffff" } },
	{ "os_state", "os_state osid=1 state=1", { "os_state osid=1 state=2", "os_state osid=99 state=1",
						   "os_state osid=1 state=99" } },
	{ "counter_dump", "counter_dump req=3", { "counter_dump req=1", "counter_dump req=2",
						   "counter_dump req=99" } },
	{ "force_update", "force_update ctx=0 offset=0", { "force_update ctx=0xffffffff offset=0xffffffff" } },
	{ "notify_woff", "notify_woff ctx=0", { "notify_woff ctx=0xffffffff" } },
	{ "phr_cfg", "phr_cfg", { nullptr } },
	{ "wdg_cfg", "wdg_cfg", { nullptr } },
	/*
	 * The named command carries zeros, which is "replace every flag, by none": the
	 * firmware would run without its configuration until the next boot. Raw instead:
	 * set (1) or clear (2) no flag.
	 */
	{ "stateflags", "raw 0x2abc00d1 0 1", { "raw 0x2abc00d1 0 2" } },
	{ "osid_prio", "osid_prio", { nullptr } },
	/* command types no firmware knows, and a command without the magic word */
	{ "raw", "raw 0x2abc00fa", { "raw 0x2abc0000", "raw 0x2abc7fff 1 2 3 4", "raw 0" } },
};

int inject_path(char *out, size_t len)
{
	glob_t g;

	if (glob("/sys/kernel/debug/dri/*/pvr_test/kccb_inject", 0, nullptr, &g) || !g.gl_pathc) {
		globfree(&g);
		return -ENOENT;
	}
	snprintf(out, len, "%s", g.gl_pathv[0]);
	globfree(&g);
	return 0;
}

/* Send one line; 0 when executed, -errno otherwise (-ETIMEDOUT: not executed in time). */
int inject(const char *path, const char *line)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	ssize_t n = write(fd, line, strlen(line));
	int e = n < 0 ? -errno : 0;

	close(fd);
	if (lfwt_trace)
		fprintf(stderr, "  > kccb_inject: %s -> %s\n", line, errname(e));
	return e;
}

static enum result fwcmd_run(struct dev *d, const struct opts *o, struct report *r, const char *name)
{
	const struct fwcmd *c = nullptr;
	char path[256];

	for (size_t i = 0; i < sizeof(fwcmds) / sizeof(fwcmds[0]); i++)
		if (!strcmp(fwcmds[i].name, name))
			c = &fwcmds[i];
	if (!c)
		return R_SETUP;
	if (inject_path(path, sizeof(path))) {
		snprintf(r->detail, sizeof(r->detail),
			 "needs the test-only kernel patch patch/linux/1001 (and root)");
		return R_SKIP;
	}
	/* the firmware answers at all */
	SETUP(inject(path, "health"));
	EXPECT_OK(r, inject(path, c->valid));
	uint32_t bad = 0;

	for (int i = 0; i < 4 && c->bad[i]; i++) {
		int e = inject(path, c->bad[i]);

		bad++;
		EXPECT(r, e == 0, "\"%s\": %s (the firmware must consume or ignore it)", c->bad[i],
		       e == -ETIMEDOUT ? "not executed in time" : errname(e));
		EXPECT(r, inject(path, "health") == 0, "the firmware stopped answering after \"%s\"", c->bad[i]);
	}
	uint32_t reps = 0;

	for (; reps < 50; reps++)
		if (EXPECT_OK(r, inject(path, c->valid)))
			break;
	if (o->rec) {
		struct replay_opts ro = { .timeout_s = o->timeout_s, .verbose = o->verbose,
					  .prio_override = INT32_MIN, .mask = replay_default_mask(o->rec) };

		fflush(nullptr);
		pid_t pid = fork();

		if (pid == 0) {
			struct replay_stats st = { 0 };

			_exit((int)replay_file(d->path, o->rec, &ro, &st));
		}
		uint32_t during = 0, fails = 0;

		for (;;) {
			int s;

			if (waitpid(pid, &s, WNOHANG) == pid) {
				enum result res = WIFEXITED(s) ? (enum result)WEXITSTATUS(s) : R_FAIL;

				EXPECT(r, res == R_PASS, "replay while sending %s: %s", c->name, result_name(res));
				break;
			}
			fails += inject(path, c->valid) != 0;
			during++;
			usleep(2000);
		}
		EXPECT(r, fails == 0, "%u of %u commands during the replay not executed", fails, during);
	}
	EXPECT_OK(r, inject(path, "health"));
	snprintf(r->detail, sizeof(r->detail), "valid, %u out-of-range, %u repeats%s", bad, reps,
		 o->rec ? ", and during a replay" : "");
	dev_sanity(d, r);
	return R_PASS;
}

#define FWCMD(id, name)                                                         \
	enum result t_fwcmd_##id(struct dev *d, const struct opts *o, struct report *r) \
	{                                                                       \
		return fwcmd_run(d, o, r, name);                                \
	}
FWCMD(slcflushinval, "slcflushinval")
FWCMD(bp, "bp")
FWCMD(zs_backing, "zs_backing")
FWCMD(zs_unbacking, "zs_unbacking")
FWCMD(regconfig, "regconfig")
FWCMD(hwperf_update, "hwperf_update")
FWCMD(hwperf_ctrl_blks, "hwperf_ctrl_blks")
FWCMD(hwperf_custom, "hwperf_custom")
FWCMD(hwperf_enable_blks, "hwperf_enable_blks")
FWCMD(hwperf_da_blks, "hwperf_da_blks")
FWCMD(coreclk, "coreclk")
FWCMD(pdvfs_max, "pdvfs_max")
FWCMD(pdvfs_min, "pdvfs_min")
FWCMD(os_state, "os_state")
FWCMD(counter_dump, "counter_dump")
FWCMD(force_update, "force_update")
FWCMD(notify_woff, "notify_woff")
FWCMD(phr_cfg, "phr_cfg")
FWCMD(wdg_cfg, "wdg_cfg")
FWCMD(stateflags, "stateflags")
FWCMD(osid_prio, "osid_prio")
FWCMD(raw, "raw")

/* ------------------------------------------------------------ helpers for the hooks below */
static int pvr_test_file(char *out, size_t len, const char *leaf)
{
	char p[200];

	if (inject_path(p, sizeof(p)))
		return -ENOENT;
	char *slash = strrchr(p, '/');

	*slash = 0;
	snprintf(out, len, "%.200s/%.40s", p, leaf);
	return 0;
}

/* The scratch UFO words from a read of kccb_inject ("ufo a b c d"). */
int read_ufos(const char *path, uint32_t w[4])
{
	FILE *f = fopen(path, "re");
	char line[256];
	int got = -ENOENT;

	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "ufo %x %x %x %x", &w[0], &w[1], &w[2], &w[3]) == 4)
			got = 0;
	fclose(f);
	return got;
}

/* Highest context id of `type` in the contexts file, or -1. */
static long newest_ctx(uint32_t type)
{
	char p[256], line[128];
	long best = -1;

	if (pvr_test_file(p, sizeof(p), "contexts"))
		return -1;
	FILE *f = fopen(p, "re");

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		unsigned long id;
		unsigned t;
		int faulty;

		if (sscanf(line, "%lu %u %d", &id, &t, &faulty) == 3 && t == type && (long)id > best)
			best = (long)id;
	}
	fclose(f);
	return best;
}

#define NEED_PATCH(r, path)                                                                     \
	do {                                                                                    \
		if (inject_path(path, sizeof(path))) {                                          \
			snprintf((r)->detail, sizeof((r)->detail),                              \
				 "needs patch/linux/1001 (test-only kernel patch) and root");    \
			return R_SKIP;                                                          \
		}                                                                               \
	} while (0)

/* ------------------------------------------------------------ 4.3: client CCB commands */
/*
 * Every client CCB command type the kernel never writes, into the ring of a
 * fresh context of each type (compute, transfer, render: geometry and
 * fragment rings), through `ccb cmd=...`: each must be consumed (the
 * firmware's read offset reaches the write offset). The update commands must
 * write their value into the scratch UFO page, and each fence waits for the value
 * that is there: one that is not would stop the ring for good (fwcmd-fence has
 * fences that wait). Then the contexts must still
 * be usable and destroyable, and a replay of --rec must match.
 */
enum result t_fwcmd_ccb(struct dev *d, const struct opts *o, struct report *r)
{
	/* with a UFO: the kernel refuses a key that the command does not use */
	static const struct { const char *name; enum { NO_UFO, WAITS, SETS, ADDS } ufo; } cmds[] = {
		{ "null", NO_UFO }, { "update", SETS }, { "fence", WAITS }, { "rmw_update", ADDS },
		{ "fence_pr", WAITS }, { "unfenced_update", SETS }, { "unfenced_rmw_update", ADDS },
		{ "pre_timestamp", NO_UFO }, { "post_timestamp", NO_UFO }, { "fbsc_invalidate", NO_UFO },
		{ "priority", NO_UFO }, { "tq_2d", NO_UFO }, { "tq_tdm", NO_UFO }, { "abort", NO_UFO },
	};
	static const struct { uint32_t ctx, job; } rings[] = {
		{ DRM_PVR_CTX_TYPE_COMPUTE, DRM_PVR_JOB_TYPE_COMPUTE },
		{ DRM_PVR_CTX_TYPE_TRANSFER_FRAG, DRM_PVR_JOB_TYPE_TRANSFER_FRAG },
		{ DRM_PVR_CTX_TYPE_RENDER, DRM_PVR_JOB_TYPE_GEOMETRY },
		{ DRM_PVR_CTX_TYPE_RENDER, DRM_PVR_JOB_TYPE_FRAGMENT },
	};
	char path[256], line[160];
	uint32_t vm, sent = 0, consumed = 0;

	NEED_PATCH(r, path);
	SETUP(vm_create(d->fd, &vm));
	for (size_t k = 0; k < sizeof(rings) / sizeof(rings[0]); k++) {
		uint32_t h;

		if (EXPECT_OK(r, ctx_create_zero(d, d->fd, rings[k].ctx, 0, vm, &h)))
			continue;
		const long id = newest_ctx(rings[k].ctx);

		if (!EXPECT(r, id >= 0, "context not in pvr_test/contexts")) {
			ctx_destroy(d->fd, h);
			continue;
		}
		for (size_t c = 0; c < sizeof(cmds) / sizeof(cmds[0]); c++) {
			const char *name = cmds[c].name;
			uint32_t value = 0x100 * (uint32_t)(k + 1) + (uint32_t)c, w[4] = { 0 };

			int l = snprintf(line, sizeof(line), "ccb ctx=%ld job=%u cmd=%s", id, rings[k].job, name);

			if (cmds[c].ufo == WAITS) {
				if (EXPECT_OK(r, read_ufos(path, w)))
					continue;
				value = w[1];
			}
			if (cmds[c].ufo != NO_UFO)
				snprintf(line + l, sizeof(line) - (size_t)l, " ufo=1 value=%u", value);
			int e = inject(path, line);

			sent++;
			if (EXPECT(r, e == 0, "%s ring, %s: %s", job_type_name(rings[k].job), name,
				   e == -ETIMEDOUT ? "not consumed in time" : errname(e)))
				consumed++;
			if (e == 0 && cmds[c].ufo == SETS) {
				if (EXPECT_OK(r, read_ufos(path, w)) == 0)
					EXPECT(r, w[1] == value, "%s did not write its UFO: 0x%x, expected 0x%x",
					       name, w[1], value);
			}
		}
		/* an out-of-range payload size and an unknown command type */
		snprintf(line, sizeof(line), "ccb ctx=%ld job=%u cmd=null size=248", id, rings[k].job);
		EXPECT_OK(r, inject(path, line));
		snprintf(line, sizeof(line), "ccb ctx=%ld job=%u cmd=null type=0x2abc80fe size=8", id,
			 rings[k].job);
		EXPECT_OK(r, inject(path, line));
		EXPECT_OK(r, ctx_destroy(d->fd, h));
	}
	EXPECT_OK(r, vm_destroy(d->fd, vm));
	EXPECT_OK(r, inject(path, "health"));
	snprintf(r->detail, sizeof(r->detail), "%u client CCB commands on 4 rings, %u consumed", sent, consumed);
	dev_health(d, o, r, "client CCB commands");
	return R_PASS;
}

/* ------------------------------------------------------------ 5.6: forced resets */
/*
 * Soft and hard GPU resets forced by the kernel (pvr_power_reset), -n of each
 * (default 5), with objects alive on an fd and, with --rec, a replay running:
 * afterwards everything works without reloading the module, and the replay
 * matches (or ends with fence errors for the jobs the reset killed).
 */
enum result t_hwr_reset(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 5u);
	char path[256];
	int fd;

	NEED_PATCH(r, path);
	fd = dev_fd(d);
	SETUP(fd < 0 ? fd : 0);
	SETUP(populate(d, fd));
	pid_t pid = -1;

	if (o->rec) {
		/* a job that a hard reset kills ends with the 30 s timeout of the driver */
		struct replay_opts ro = { .timeout_s = o->timeout_s > 60 ? o->timeout_s : 60, .verbose = -1,
					  .prio_override = INT32_MIN, .no_compare = true };

		fflush(nullptr);
		pid = fork();
		if (pid == 0) {
			struct replay_stats st = { 0 };

			_exit((int)replay_file(d->path, o->rec, &ro, &st));
		}
	}
	for (uint32_t i = 0; i < 2 * n; i++) {
		EXPECT_OK(r, inject(path, i & 1 ? "reset hard=1" : "reset hard=0"));
		EXPECT_OK(r, inject(path, "health"));
		usleep(50 * 1000);
	}
	if (pid > 0) {
		int s = 0;

		waitpid(pid, &s, 0);
		enum result res = WIFEXITED(s) ? (enum result)WEXITSTATUS(s) : R_FAIL;

		EXPECT(r, res == R_PASS || res == R_JOBERR, "replay across the resets: %s", result_name(res));
	}
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%u soft and %u hard resets%s", n, n,
		 o->rec ? " during a replay" : "");
	dev_health(d, o, r, "forced resets");
	return R_PASS;
}

/* ------------------------------------------------------------ 6.4 / 3.4: commands the firmware never sees */
struct stall_events {
	double stalled, timeout, reset;
};

static void stall_ev(double ms, const char *msg, void *arg)
{
	struct stall_events *s = arg;

	if (strstr(msg, "FW stalled") && s->stalled < 0)
		s->stalled = ms;
	if ((strstr(msg, "Job timeout") || strstr(msg, "job timed out")) && s->timeout < 0)
		s->timeout = ms;
	if (strstr(msg, "context reset notification") && s->reset < 0)
		s->reset = ms;
}

/*
 * The firmware never sees a command (its doorbell is skipped: "stall n=1"):
 *   1. a lone command (HEALTH_CHECK): it must time out; whether the kernel
 *      watchdog notices is recorded (it only runs while a PM reference is
 *      held, so a lone command may stay unseen);
 *   2. the kick of an all-zero compute job (a job holds a PM reference):
 *      the watchdog must log "FW stalled" and reset, and the job must end;
 *      which comes first, the watchdog or the drm_sched timeout (60 s), is
 *      timed (plan steps 6.4 and 3.4).
 */
enum result t_stall_kick(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	char path[256];
	struct kfollow kf;
	struct stall_events lone = { -1, -1, -1 }, kick = { -1, -1, -1 };
	static struct null_env n;

	NEED_PATCH(r, path);
	/* 1. a lone command */
	bool follow = kmsg_follow_open(&kf) == 0;

	EXPECT_OK(r, inject(path, "stall n=1"));
	int e = inject(path, "health timeout_ms=3000");

	const bool polls = e == 0;

	EXPECT(r, polls || e == -ETIMEDOUT, "a HEALTH_CHECK without its doorbell: %s", errname(e));
	if (follow) {
		kmsg_follow_read(&kf, stall_ev, &lone);
		kmsg_follow_close(&kf);
	}
	EXPECT_OK(r, inject(path, "health"));   /* the next doorbell flushes it */
	if (polls) {
		/* it reads the queue whenever it is awake, so nothing stays unseen */
		snprintf(r->detail, sizeof(r->detail), "the firmware found the command without its doorbell");
		dev_health(d, o, r, "a command without its doorbell");
		return R_PASS;
	}

	/* 2. a job kick */
	int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &n, false));
	follow = kmsg_follow_open(&kf) == 0;
	uint32_t so;

	SETUP(syncobj_create(fd, false, &so));
	EXPECT_OK(r, inject(path, "stall n=1"));
	const uint64_t t0 = now_ns();

	EXPECT_OK(r, null_submit(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, so));
	e = syncobj_wait(fd, so, 90ull * 1000000000ull);
	const double ms = (double)(now_ns() - t0) / 1e6;

	EXPECT(r, e == 0, "the job whose kick was never seen did not end in 90 s");
	if (follow) {
		kmsg_follow_read(&kf, stall_ev, &kick);
		kmsg_follow_close(&kf);
	}
	EXPECT(r, kick.stalled >= 0 || kick.timeout >= 0, "neither the watchdog nor the scheduler noticed");
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail),
		 "lone command: watchdog %s; job kick: ended in %.0f ms, watchdog at %.0f ms, sched timeout at %.0f ms",
		 lone.stalled >= 0 ? "noticed" : "did not notice", ms, kick.stalled, kick.timeout);
	dev_health(d, o, r, "an unseen kick");
	return R_PASS;
}

/* ------------------------------------------------------------ 4.2: FWCCB messages */
struct fwccb_events {
	uint32_t unknown, badmagic, reset;
};

static void fwccb_ev(double ms, const char *msg, void *arg)
{
	struct fwccb_events *s = arg;

	(void)ms;
	if (strstr(msg, "unknown FWCCB"))
		s->unknown++;
	if (strstr(msg, "bad magic"))
		s->badmagic++;
	if (strstr(msg, "reset") || strstr(msg, "Reset"))
		s->reset++;
}

/*
 * FWCCB messages handled as if the firmware had sent them: REQUEST_GPU_RESTART
 * (the kernel soft-resets the GPU), an unknown command type and a bad magic
 * word (the kernel logs and ignores them). With objects alive and, with --rec,
 * a replay afterwards; the device must keep working.
 */
enum result t_fwccb_restart(struct dev *d, const struct opts *o, struct report *r)
{
	char path[256];
	struct kfollow kf;
	struct fwccb_events ev = { 0 };
	int fd;

	NEED_PATCH(r, path);
	fd = dev_fd(d);
	SETUP(fd < 0 ? fd : 0);
	SETUP(populate(d, fd));
	const bool follow = kmsg_follow_open(&kf) == 0;

	for (int i = 0; i < 3; i++) {
		EXPECT_OK(r, inject(path, "fwccb type=gpu_restart"));
		EXPECT_OK(r, inject(path, "health"));
	}
	EXPECT_OK(r, inject(path, "fwccb type=unknown"));
	EXPECT_OK(r, inject(path, "fwccb type=badmagic"));
	EXPECT_OK(r, inject(path, "health"));
	if (follow) {
		kmsg_follow_read(&kf, fwccb_ev, &ev);
		kmsg_follow_close(&kf);
		EXPECT(r, ev.unknown > 0, "the kernel did not log the unknown FWCCB command");
	}
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "3 GPU restart requests, an unknown and a bad-magic message; "
		 "%u unknown and %u bad-magic log lines", ev.unknown, ev.badmagic);
	dev_health(d, o, r, "FWCCB messages");
	return R_PASS;
}
