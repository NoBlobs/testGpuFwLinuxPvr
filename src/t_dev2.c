// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Runtime PM under load (plan step 6.2), the kernel watchdog against a
 * firmware that stops answering (6.4), module reloads alternating firmwares
 * (6.6), several different recordings at once (7.2) and generated replay
 * scenarios (7.5).
 */
#include "lfwt.h"

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static struct replay_opts rec_opts(const struct opts *o, const char *file)
{
	return (struct replay_opts){ .timeout_s = o->timeout_s, .verbose = o->verbose,
				     .prio_override = INT32_MIN, .mask = replay_default_mask(file) };
}

static pid_t fork_replay(struct dev *d, const char *file, const struct replay_opts *ro, bool loop)
{
	fflush(nullptr);
	pid_t pid = fork();

	if (pid == 0) {
		enum result res;

		do {
			struct replay_stats st = { 0 };

			res = replay_file(d->path, file, ro, &st);
		} while (loop);
		_exit((int)res);
	}
	return pid;
}

static enum result wait_replay(pid_t pid)
{
	int s = 0;

	if (pid <= 0 || waitpid(pid, &s, 0) != pid)
		return R_SETUP;
	return WIFEXITED(s) ? (enum result)WEXITSTATUS(s) : R_FAIL;
}

/* ------------------------------------------------------------ 6.2 */
/*
 * Runtime PM changed under load: two background replays with their waits
 * skipped keep jobs in flight while power/control switches between on and
 * auto and the autosuspend delay between 0, 1 and 10 ms every 20 ms; a
 * foreground replay must still give the recorded pages. The background unmaps
 * memory that its jobs still use, since it skips the waits. The reset after such a
 * page fault can take a job of the foreground too, which is then told (EIO): start
 * it again.
 */
enum result t_pm_load(struct dev *d, const struct opts *o, struct report *r)
{
	char ctl[16], delay[16];
	static const char *const delays[] = { "0", "1", "10" };

	if (dev_power_read(d->path, "control", ctl, sizeof(ctl)) ||
	    dev_power_read(d->path, "autosuspend_delay_ms", delay, sizeof(delay)) ||
	    dev_power_write(d->path, "autosuspend_delay_ms", delay))
		return R_SKIP;  /* no runtime PM, or not root */
	struct replay_opts bg = rec_opts(o, o->rec);

	bg.no_wait = bg.no_compare = true;
	bg.verbose = -1;
	pid_t b1 = fork_replay(d, o->rec, &bg, true), b2 = fork_replay(d, o->rec, &bg, true);
	struct replay_opts fg = rec_opts(o, o->rec);
	pid_t f = fork_replay(d, o->rec, &fg, false);
	uint32_t flips = 0, lost = 0;

	for (;;) {
		int s;

		if (waitpid(f, &s, WNOHANG) == f) {
			enum result res = WIFEXITED(s) ? (enum result)WEXITSTATUS(s) : R_FAIL;

			if (res == R_JOBERR && lost < 20) {
				lost++;
				f = fork_replay(d, o->rec, &fg, false);
				continue;
			}
			EXPECT(r, res == R_PASS, "foreground replay under PM changes: %s", result_name(res));
			break;
		}
		dev_power_write(d->path, "control", flips & 1 ? "on" : "auto");
		dev_power_write(d->path, "autosuspend_delay_ms", delays[flips % 3]);
		flips++;
		usleep(20 * 1000);
	}
	kill(b1, SIGKILL);
	kill(b2, SIGKILL);
	waitpid(b1, nullptr, 0);
	waitpid(b2, nullptr, 0);
	dev_power_write(d->path, "autosuspend_delay_ms", delay);
	dev_power_write(d->path, "control", ctl);
	snprintf(r->detail, sizeof(r->detail), "%u runtime PM setting changes during a replay with 2 loads, %u replays lost a job to a reset",
		 flips, lost);
	dev_health(d, o, r, "runtime PM changes under load");
	return R_PASS;
}

/* ------------------------------------------------------------ module reload with a firmware directory */
static const char fw_path_param[] = "/sys/module/firmware_class/parameters/path";

/*
 * Reload powervr with firmware_class.path set to `dir` ("" = the default
 * search path). The device is closed first and reopened after.
 */
static int reload_with(struct dev *d, const char *dir)
{
	char hw[8] = "N";

	sysfs_read("/sys/module/powervr/parameters/exp_hw_support", hw, sizeof(hw));
	const char *param = hw[0] == 'Y' ? "exp_hw_support=1" : nullptr;
	const char *rm[] = { "modprobe", "-r", "powervr", nullptr };
	const char *add[] = { "modprobe", "powervr", param, nullptr };

	dev_close(d);
	if (run_cmd(rm))
		return -EBUSY;
	/*
	 * An empty value is a zero-length write, which sysfs ignores: write a
	 * newline instead. The loader tries "\n/powervr/...", which does not
	 * exist, and falls back to the default directories.
	 */
	if (sysfs_write(fw_path_param, dir[0] ? dir : "\n"))
		return -EACCES;
	if (run_cmd(add))
		return -EIO;
	return wait_device(d, 15000) == R_PASS ? 0 : -ENODEV;
}

/*
 * Module reloads alternating firmwares (6.6): $LFWT_FW_DIRS is a ':'-separated
 * list of directories, each with powervr/<firmware file> inside (for example
 * the clean-room build and the manufacturer's). Each reload sets
 * firmware_class.path to the next one; the loaded firmware is identified from
 * the log, contexts must work, and a replay of --rec must end (not compared:
 * the recording may come from the other firmware). The default path and
 * firmware are restored at the end.
 *
 * Results on the proprietary firmware stay test-tooling data (the runner marks
 * them); only the clean-room results may be documented.
 */
enum result t_fw_swap(struct dev *d, const struct opts *o, struct report *r)
{
	const char *dirs = getenv("LFWT_FW_DIRS");
	const uint32_t n = OPT(o->iters, 4u);
	char orig[256] = "", list[512], seq[160] = "";

	if (!dirs || !strchr(dirs, ':') || sysfs_read(fw_path_param, orig, sizeof(orig))) {
		snprintf(r->detail, sizeof(r->detail), "set LFWT_FW_DIRS=dirA:dirB (and run as root)");
		return R_SKIP;
	}
	snprintf(list, sizeof(list), "%s", dirs);
	char *dv[8];
	uint32_t nd = 0;

	for (char *t = strtok(list, ":"); t && nd < 8; t = strtok(nullptr, ":"))
		dv[nd++] = t;
	for (uint32_t i = 0; i < n; i++) {
		const char *dir = dv[i % nd];
		int e = reload_with(d, dir);

		if (!EXPECT(r, e == 0, "reload with firmware from %s: %s", dir, errname(e)))
			break;
		enum fw_kind k = fw_identify(nullptr, 0);
		size_t l = strlen(seq);

		snprintf(seq + l, sizeof(seq) - l, "%s%s", l ? " -> " : "",
			 k == FW_CLEAN ? "clean-room" : k == FW_PROPRIETARY ? "proprietary" : "unknown");
		dev_sanity(d, r);
		if (o->rec) {
			struct replay_opts ro = rec_opts(o, o->rec);
			struct replay_stats st = { 0 };

			ro.no_compare = true;
			ro.mask = nullptr;
			enum result res = replay_file(d->path, o->rec, &ro, &st);

			EXPECT(r, res == R_PASS || res == R_JOBERR, "replay after loading %s: %s", dir,
			       result_name(res));
		}
	}
	EXPECT_OK(r, reload_with(d, orig));
	snprintf(r->detail, sizeof(r->detail), "%u reloads: %s", n, seq);
	return R_PASS;
}

/* ------------------------------------------------------------ 6.4 */
struct stall_ev {
	double stalled, reset, lost;
};

static void stall_event(double ms, const char *msg, void *arg)
{
	struct stall_ev *s = arg;

	if (strstr(msg, "FW stalled") && s->stalled < 0)
		s->stalled = ms;
	if (strstr(msg, "reset") && s->reset < 0 && !strstr(msg, "context reset"))
		s->reset = ms;
	if (strstr(msg, "lost") && s->lost < 0)
		s->lost = ms;
}

/*
 * The kernel watchdog (6.4) against a firmware that stops answering: needs a
 * firmware build that stops reading the KCCB, in $LFWT_FW_STALL_DIR/powervr/
 * (patch/Imagination_BXE-2-32/0001, built with TEST_FW_STALL_ON_CLEANUP: it
 * stops at the CLEANUP of the context created and destroyed below). The module is reloaded with
 * it, a context is created and destroyed (a CLEANUP command that is never
 * read), and within 10 s the watchdog (every 500 ms) must log "FW stalled"
 * and hard-reset the GPU; the device then recovers or is declared lost, but
 * the kernel must stay clean. The normal firmware is reloaded at the end.
 */
enum result t_fw_stall(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	const char *dir = getenv("LFWT_FW_STALL_DIR");
	char orig[256] = "", ctl[16] = "auto";
	struct stall_ev ev = { -1, -1, -1 };
	struct kfollow kf;

	if (!dir || sysfs_read(fw_path_param, orig, sizeof(orig))) {
		snprintf(r->detail, sizeof(r->detail), "set LFWT_FW_STALL_DIR (firmware built with patch/Imagination_BXE-2-32/0001)");
		return R_SKIP;
	}
	int e = reload_with(d, dir);

	if (!EXPECT(r, e == 0, "reload with the stalling firmware: %s", errname(e))) {
		reload_with(d, orig);
		return R_PASS;
	}
	/*
	 * Keep the GPU on: the watchdog only looks while it is in use. Otherwise the
	 * autosuspend fails first, and the driver recovers from that on the next use.
	 * The setting belongs to the device, so a reload of the module keeps it.
	 */
	dev_power_read(d->path, "control", ctl, sizeof(ctl));
	dev_power_write(d->path, "control", "on");
	const bool follow = kmsg_follow_open(&kf) == 0;
	uint32_t vm, h;

	if (vm_create(d->fd, &vm) == 0) {
		if (ctx_create_zero(d, d->fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, vm, &h) == 0)
			ctx_destroy(d->fd, h);
		vm_destroy(d->fd, vm);
	}
	for (int i = 0; i < 100 && follow && ev.stalled < 0; i++) {
		usleep(100 * 1000);
		kmsg_follow_read(&kf, stall_event, &ev);
	}
	if (follow)
		kmsg_follow_close(&kf);
	EXPECT(r, ev.stalled >= 0, "the watchdog did not report the stalled firmware in 10 s");
	snprintf(r->detail, sizeof(r->detail), "FW stalled at %.0f ms, reset at %.0f ms, %s", ev.stalled,
		 ev.reset, ev.lost >= 0 ? "device lost" : "device not lost");
	EXPECT_OK(r, reload_with(d, orig));
	dev_power_write(d->path, "control", ctl);
	dev_sanity(d, r);
	return R_PASS;
}

/* ------------------------------------------------------------ 7.2 */
/*
 * Different recordings at once (7.2): every *.lfwt of --recs DIR replayed in
 * its own process at the same time (at most -t, default 8), each with its own
 * mask; every one must give its recorded pages.
 */
enum result t_rec_mix(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t max = OPT(o->threads, 8u);
	DIR *dir = o->recs ? opendir(o->recs) : nullptr;
	char (*files)[512] = calloc(max, sizeof(*files));
	pid_t *pids = calloc(max, sizeof(*pids));
	uint32_t n = 0;

	if (!dir) {
		free(files);
		free(pids);
		snprintf(r->detail, sizeof(r->detail), "needs --recs DIR");
		return R_SKIP;
	}
	for (struct dirent *e; n < max && (e = readdir(dir));) {
		size_t l = strlen(e->d_name);

		if (l > 5 && strcmp(e->d_name + l - 5, ".lfwt") == 0)
			snprintf(files[n++], sizeof(files[0]), "%s/%s", o->recs, e->d_name);
	}
	closedir(dir);
	for (uint32_t i = 0; i < n; i++) {
		struct replay_opts ro = rec_opts(o, files[i]);

		pids[i] = fork_replay(d, files[i], &ro, false);
	}
	uint32_t passed = 0;

	for (uint32_t i = 0; i < n; i++) {
		enum result res = wait_replay(pids[i]);

		if (EXPECT(r, res == R_PASS, "%s beside the others: %s", files[i], result_name(res)))
			passed++;
	}
	free(files);
	free(pids);
	snprintf(r->detail, sizeof(r->detail), "%u different recordings at once, %u matched", n, passed);
	if (!n)
		return R_SKIP;
	dev_sanity(d, r);
	return R_PASS;
}

/* ------------------------------------------------------------ 7.5 */
/* Describe a scenario as the replay options that repeat one of its replays. */
static void describe_opts(const struct replay_opts *ro, char *buf, size_t len)
{
	snprintf(buf, len, "%s%s%s%s%s%s%s", ro->serialize ? " --serialize" : "", ro->split ? " --split" : "",
		 ro->merge ? " --merge" : "", ro->shrink_freelists ? " --shrink-freelists" : "",
		 ro->vm_churn ? " --vm-churn" : "", ro->trace_toggle ? " --trace-toggle" : "",
		 ro->prio_override == DRM_PVR_CTX_PRIORITY_LOW ? " --priority low" :
		 ro->prio_override == DRM_PVR_CTX_PRIORITY_HIGH ? " --priority high" : "");
	if (ro->pm_pause) {
		size_t l = strlen(buf);

		snprintf(buf + l, len - l, " --pm-pause %u", ro->pm_pause);
	}
}

/*
 * Generated scenarios (7.5): -n scenarios (default 20) from seed -S. Each one
 * draws a combination of replay recombinations (serialize, split or merge,
 * growing free lists, VM churn, trace toggles, runtime suspends, priority),
 * 1 to 3 copies at once, and in half of them an interruption (fd close,
 * SIGKILL or context destroy) at a random submission of one copy. Every copy
 * that is not interrupted must give the recorded pages, and a clean replay
 * must match after each scenario. Each scenario is printed with the options
 * that repeat it.
 */
enum result t_rec_scenario(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 20u);
	uint64_t seed = o->seed ? o->seed : (now_ns() | 1), rng = seed;
	uint32_t submits = 0;

	SETUP(replay_count_submits(o->rec, &submits));
	for (uint32_t s = 0; s < n && (!r->failures || o->keep_going); s++) {
		struct replay_opts ro = rec_opts(o, o->rec);
		const uint32_t copies = 1 + rng_below(&rng, 3);
		char desc[200];

		ro.serialize = rng_below(&rng, 4) == 0;
		switch (rng_below(&rng, 3)) {
		case 1: ro.split = true; break;
		case 2: ro.merge = true; break;
		}
		ro.shrink_freelists = rng_below(&rng, 2);
		ro.vm_churn = rng_below(&rng, 3) == 0;
		ro.trace_toggle = rng_below(&rng, 4) == 0;
		ro.pm_pause = rng_below(&rng, 4) == 0 ? 1 + rng_below(&rng, 8) : 0;
		const uint32_t pr = rng_below(&rng, 3);

		ro.prio_override = pr == 0 ? INT32_MIN : pr == 1 ? DRM_PVR_CTX_PRIORITY_LOW : DRM_PVR_CTX_PRIORITY_HIGH;
		describe_opts(&ro, desc, sizeof(desc));
		struct replay_opts ab = ro;
		const bool interrupt = rng_below(&rng, 2) && submits > 1;

		if (interrupt) {
			ab.abort_mode = 1 + rng_below(&rng, 3);
			ab.abort_at = 1 + rng_below(&rng, submits - 1);
			ab.no_compare = true;
		}
		fprintf(stderr, "  scenario %u: %u cop%s of replay%s%s\n", s + 1, copies, copies > 1 ? "ies" : "y",
			desc, interrupt ? (ab.abort_mode == ABORT_KILL ? " + one killed" :
					   ab.abort_mode == ABORT_DESTROY ? " + one with contexts destroyed" :
									    " + one with its fds closed") : "");
		pid_t pids[3];

		for (uint32_t c = 0; c < copies; c++)
			pids[c] = fork_replay(d, o->rec, c == 0 && interrupt ? &ab : &ro, false);
		for (uint32_t c = 0; c < copies; c++) {
			enum result res = wait_replay(pids[c]);

			if (c == 0 && interrupt)
				EXPECT(r, res == R_PASS || res == R_SKIP, "scenario %u, interrupted copy (at submission %u): %s",
				       s + 1, ab.abort_at, result_name(res));
			else
				EXPECT(r, res == R_PASS, "scenario %u, copy %u: %s (repeat: replay%s)", s + 1, c + 1,
				       result_name(res), desc);
		}
		struct replay_opts clean = rec_opts(o, o->rec);
		struct replay_stats st = { 0 };
		enum result res = replay_file(d->path, o->rec, &clean, &st);

		EXPECT(r, res == R_PASS, "clean replay after scenario %u: %s", s + 1, result_name(res));
	}
	snprintf(r->detail, sizeof(r->detail), "%u scenarios from seed 0x%llx (-S repeats them)", n,
		 (unsigned long long)seed);
	return R_PASS;
}
