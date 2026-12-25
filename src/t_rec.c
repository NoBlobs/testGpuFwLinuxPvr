// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Tests on a recording (--rec FILE): replays in several ways, and replays
 * interrupted at a submission, each followed by a clean replay that must
 * still match.
 */
#include "lfwt.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static struct replay_opts base_opts(const struct opts *o)
{
	return (struct replay_opts){ .timeout_s = o->timeout_s, .verbose = o->verbose,
				     .prio_override = INT32_MIN, .mask = replay_default_mask(o->rec) };
}

static void describe(struct report *r, const struct replay_stats *st)
{
	snprintf(r->detail, sizeof(r->detail),
		 "%llu submits, %llu jobs, %llu/%llu pages bad, %llu ioctl mismatches, %llu job errors",
		 (unsigned long long)st->submits, (unsigned long long)st->jobs,
		 (unsigned long long)st->bad_pages, (unsigned long long)st->compared_pages,
		 (unsigned long long)st->ioctl_mismatch, (unsigned long long)st->job_errors);
}

/* A replay whose outcome the caller judges itself (expected failures). */
static enum result run_quiet(struct dev *d, const struct opts *o, struct replay_opts *ro,
			     struct replay_stats *st)
{
	const int v = ro->verbose;

	if (o->verbose <= 0)
		ro->verbose = -1;       /* no per-page lines for the expected differences */
	enum result res = replay_file(d->path, o->rec, ro, st);

	ro->verbose = v;
	return res;
}

/* A replay counts as one check; its result becomes the test's worst result. */
static enum result run(struct dev *d, const struct opts *o, struct report *r,
		       const struct replay_opts *ro, const char *what)
{
	struct replay_stats st = { 0 };
	enum result res = replay_file(d->path, o->rec, ro, &st);

	r->checks++;
	if (res == R_FAIL || res == R_SETUP)
		check_fail(r, __FILE__, __LINE__, "%s: %s (%llu bad pages, %llu ioctl mismatches)", what,
			   result_name(res), (unsigned long long)st.bad_pages,
			   (unsigned long long)st.ioctl_mismatch);
	else if (res != R_PASS)
		r->worst = result_worse(r->worst, res);
	if (st.records)
		describe(r, &st);
	return res;
}

enum result t_rec_replay(struct dev *d, const struct opts *o, struct report *r)
{
	struct replay_opts ro = base_opts(o);

	run(d, o, r, &ro, "replay");
	return R_PASS;
}

enum result t_rec_serial(struct dev *d, const struct opts *o, struct report *r)
{
	struct replay_opts ro = base_opts(o);

	ro.serialize = true;
	run(d, o, r, &ro, "serialized replay");
	return R_PASS;
}

enum result t_rec_repeat(struct dev *d, const struct opts *o, struct report *r)
{
	struct replay_opts ro = base_opts(o);
	const uint32_t n = OPT(o->iters, 5u);

	for (uint32_t i = 0; i < n; i++) {
		char what[32];

		snprintf(what, sizeof(what), "replay %u of %u", i + 1, n);
		if (run(d, o, r, &ro, what) != R_PASS && !o->keep_going)
			break;
	}
	return R_PASS;
}

/* Run `n` replays in child processes at the same time; prio[i] per child. */
static void parallel(struct dev *d, const struct opts *o, struct report *r, uint32_t n,
		     const int32_t *prio)
{
	pid_t *pids = calloc(n, sizeof(*pids));

	fflush(nullptr);
	for (uint32_t i = 0; i < n; i++) {
		pids[i] = fork();
		if (pids[i] == 0) {
			struct replay_opts ro = base_opts(o);
			struct replay_stats st = { 0 };

			if (prio)
				ro.prio_override = prio[i];
			_exit((int)replay_file(d->path, o->rec, &ro, &st));
		}
	}
	for (uint32_t i = 0; i < n; i++) {
		int s = 0;

		r->checks++;
		if (pids[i] <= 0 || waitpid(pids[i], &s, 0) != pids[i]) {
			check_fail(r, __FILE__, __LINE__, "process %u: fork/wait failed", i);
			continue;
		}
		if (!WIFEXITED(s)) {
			check_fail(r, __FILE__, __LINE__, "process %u: killed by signal %d", i,
				   WIFSIGNALED(s) ? WTERMSIG(s) : 0);
			continue;
		}
		enum result res = (enum result)WEXITSTATUS(s);

		if (res == R_FAIL || res == R_SETUP)
			check_fail(r, __FILE__, __LINE__, "process %u: %s", i, result_name(res));
		else if (res != R_PASS)
			r->worst = result_worse(r->worst, res);
	}
	free(pids);
}

enum result t_rec_parallel(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->threads, 4u);

	parallel(d, o, r, n, nullptr);
	snprintf(r->detail, sizeof(r->detail), "%u replays at once", n);
	return R_PASS;
}

enum result t_rec_low(struct dev *d, const struct opts *o, struct report *r)
{
	const int32_t prio[2] = { DRM_PVR_CTX_PRIORITY_LOW, DRM_PVR_CTX_PRIORITY_NORMAL };

	parallel(d, o, r, 2, prio);
	snprintf(r->detail, sizeof(r->detail), "LOW and NORMAL replays at once");
	return R_PASS;
}

static enum result interrupted(struct dev *d, const struct opts *o, struct report *r, int mode,
			       const char *name)
{
	struct replay_opts ro = base_opts(o);
	uint32_t n = 0;

	if (replay_count_submits(o->rec, &n) || !n)
		return R_SETUP;
	ro.abort_mode = mode;
	ro.abort_at = o->abort_at ? o->abort_at : (n / 2 ? n / 2 : 1);
	ro.no_compare = true;
	struct replay_stats st = { 0 };
	enum result res = replay_file(d->path, o->rec, &ro, &st);

	r->checks++;
	if (res != R_PASS)
		check_fail(r, __FILE__, __LINE__, "%s at submission %u: %s", name, ro.abort_at,
			   result_name(res));
	/* give the kernel and the firmware the time to clean up, then replay */
	usleep(100 * 1000);
	struct replay_opts clean = base_opts(o);

	run(d, o, r, &clean, "clean replay afterwards");
	char head[64];
	size_t hl;

	snprintf(head, sizeof(head), "%s at %u of %u; then ", name, ro.abort_at, n);
	hl = strlen(head);
	memmove(r->detail + hl, r->detail, sizeof(r->detail) - hl - 1);
	r->detail[sizeof(r->detail) - 1] = 0;
	memcpy(r->detail, head, hl);
	return R_PASS;
}

enum result t_rec_close(struct dev *d, const struct opts *o, struct report *r)
{
	return interrupted(d, o, r, ABORT_CLOSE, "fd closed");
}

enum result t_rec_kill(struct dev *d, const struct opts *o, struct report *r)
{
	return interrupted(d, o, r, ABORT_KILL, "SIGKILL");
}

enum result t_rec_destroy(struct dev *d, const struct opts *o, struct report *r)
{
	return interrupted(d, o, r, ABORT_DESTROY, "contexts destroyed");
}

/* ------------------------------------------------------------ recombined replays */
static enum result variant(struct dev *d, const struct opts *o, struct report *r,
			   void (*set)(struct replay_opts *), const char *what)
{
	struct replay_opts ro = base_opts(o);
	struct replay_stats st = { 0 };

	set(&ro);
	enum result res = replay_file(d->path, o->rec, &ro, &st);

	r->checks++;
	if (res == R_FAIL || res == R_SETUP)
		check_fail(r, __FILE__, __LINE__, "%s: %s (%llu bad pages, %llu ioctl mismatches)", what,
			   result_name(res), (unsigned long long)st.bad_pages,
			   (unsigned long long)st.ioctl_mismatch);
	else if (res != R_PASS)
		r->worst = result_worse(r->worst, res);
	describe(r, &st);
	if (st.pm_waits || st.pm_missed) {
		size_t l = strlen(r->detail);

		snprintf(r->detail + l, sizeof(r->detail) - l, ", %llu suspends (%llu missed)",
			 (unsigned long long)st.pm_waits, (unsigned long long)st.pm_missed);
	}
	return res;
}

static void set_split(struct replay_opts *ro) { ro->split = true; }
static void set_merge(struct replay_opts *ro) { ro->merge = true; }
static void set_shrink(struct replay_opts *ro) { ro->shrink_freelists = true; }
static void set_churn(struct replay_opts *ro) { ro->vm_churn = true; }
static void set_trace(struct replay_opts *ro) { ro->trace_toggle = true; }
static void set_pm(struct replay_opts *ro) { ro->pm_pause = 1; }

enum result t_rec_split(struct dev *d, const struct opts *o, struct report *r)
{
	variant(d, o, r, set_split, "split replay");
	return R_PASS;
}

enum result t_rec_merge(struct dev *d, const struct opts *o, struct report *r)
{
	variant(d, o, r, set_merge, "merged replay");
	return R_PASS;
}

enum result t_rec_shrink(struct dev *d, const struct opts *o, struct report *r)
{
	variant(d, o, r, set_shrink, "replay with minimal free lists");
	return R_PASS;
}

enum result t_rec_vmchurn(struct dev *d, const struct opts *o, struct report *r)
{
	variant(d, o, r, set_churn, "replay with VM churn");
	return R_PASS;
}

enum result t_rec_trace(struct dev *d, const struct opts *o, struct report *r)
{
	char dir[256];

	if (fw_debugfs_dir(dir, sizeof(dir)))
		return R_SKIP;
	variant(d, o, r, set_trace, "replay with trace mask changes");
	return R_PASS;
}

enum result t_rec_pm(struct dev *d, const struct opts *o, struct report *r)
{
	char st[32];

	if (dev_power_read(d->path, "runtime_status", st, sizeof(st)))
		return R_SKIP;
	variant(d, o, r, set_pm, "replay suspending before every submission");
	return R_PASS;
}

/*
 * Every job alone, and after every geometry job (-n, default 64 of them) a pause with
 * nothing to do, longer than the autosuspend delay (20 ms here, as root). What the
 * geometry left for its fragment job must survive it: the pages must match, whether
 * the GPU stayed on or not. rec-split has no pause, and rec-pm pauses only between
 * submissions. With the clean-room firmware the GPU has to stay on, which needs
 * Imagination_Rogue's patchs-bug-fix/06-power-between-geometry-and-fragment.
 */
enum result t_rec_gap(struct dev *d, const struct opts *o, struct report *r)
{
	struct replay_opts ro = base_opts(o);
	struct replay_stats st = { 0 };
	char ctl[16], delay[32];

	if (dev_power_read(d->path, "control", ctl, sizeof(ctl)) || strcmp(ctl, "auto") ||
	    dev_power_read(d->path, "autosuspend_delay_ms", delay, sizeof(delay))) {
		snprintf(r->detail, sizeof(r->detail), "needs runtime power management (power/control = auto)");
		return R_SKIP;
	}
	const bool changed = dev_power_write(d->path, "autosuspend_delay_ms", "20") == 0;

	ro.gap_ms = autosuspend_delay_ms(d->path) + 130;
	ro.gap_max = OPT(o->iters, 64u);
	enum result res = replay_file(d->path, o->rec, &ro, &st);

	if (changed)
		dev_power_write(d->path, "autosuspend_delay_ms", delay);
	if (!st.gaps && res == R_PASS) {
		snprintf(r->detail, sizeof(r->detail), "the recording has no geometry job");
		return R_SKIP;
	}
	r->checks++;
	if (res != R_PASS)
		check_fail(r, __FILE__, __LINE__, "%s: %llu bad pages, %llu job errors; the GPU was off in %llu "
			   "of %llu pauses%s", result_name(res), (unsigned long long)st.bad_pages,
			   (unsigned long long)st.job_errors, (unsigned long long)st.gaps_off,
			   (unsigned long long)st.gaps,
			   st.gaps_off ? " (is the kernel patch 06-power-between-geometry-and-fragment there?)" : "");
	snprintf(r->detail, sizeof(r->detail),
		 "%llu pauses of %u ms after a geometry job, the GPU off in %llu; %llu/%llu pages bad, "
		 "%llu job errors", (unsigned long long)st.gaps, ro.gap_ms, (unsigned long long)st.gaps_off,
		 (unsigned long long)st.bad_pages, (unsigned long long)st.compared_pages,
		 (unsigned long long)st.job_errors);
	return R_PASS;
}

/* Interrupt the replay at every submission in turn (-n: how many points). */
enum result t_rec_sweep(struct dev *d, const struct opts *o, struct report *r)
{
	uint32_t n = 0;

	if (replay_count_submits(o->rec, &n) || !n)
		return R_SETUP;
	const uint32_t points = OPT(o->iters, n < 32 ? n : 32u);
	const uint32_t step = n / points ? n / points : 1;
	static const int modes[3] = { ABORT_CLOSE, ABORT_KILL, ABORT_DESTROY };
	uint32_t done = 0;

	for (uint32_t at = 1; at <= n && (!r->failures || o->keep_going); at += step, done++) {
		struct replay_opts ro = base_opts(o);
		struct replay_stats st = { 0 };

		ro.abort_mode = modes[done % 3];
		ro.abort_at = at;
		ro.no_compare = true;
		ro.verbose = -1;
		enum result res = replay_file(d->path, o->rec, &ro, &st);

		r->checks++;
		if (res != R_PASS && res != R_SKIP)
			check_fail(r, __FILE__, __LINE__, "abort mode %d at submission %u: %s", ro.abort_mode,
				   at, result_name(res));
		/* every 8 points, and at the end: a clean replay must still match */
		if (done % 8 == 7 || at + step > n) {
			usleep(100 * 1000);
			struct replay_opts clean = base_opts(o);

			run(d, o, r, &clean, "clean replay during the sweep");
		}
	}
	char head[80];
	size_t hl;

	snprintf(head, sizeof(head), "%u interruptions over %u submissions; ", done, n);
	hl = strlen(head);
	memmove(r->detail + hl, r->detail, sizeof(r->detail) - hl - 1);
	r->detail[sizeof(r->detail) - 1] = 0;
	memcpy(r->detail, head, hl);
	return R_PASS;
}

/* ------------------------------------------------------------ stream fuzzing */
/*
 * N mutated replays (-n, default 20), each with its own seed: register bits,
 * job flags and static context state. The outputs are not compared; every
 * job must end (with an error or not), and a clean replay must still match
 * afterwards.
 */
static bool mutation_failed(enum result res)
{
	return res == R_TIMEOUT || res == R_SETUP;
}

/*
 * Minimize a failing mutated replay (plan step 8.4): the mutation generator is
 * reseeded per submission, so --mutate-only N repeats exactly what submission
 * N got. Each mutated submission is tried alone; then the context mutations
 * alone. Prints the smallest command that still fails.
 */
static void minimize(struct dev *d, const struct opts *o, struct report *r, const struct replay_opts *full,
		     const struct replay_stats *fst)
{
	struct replay_opts clean = base_opts(o);

	for (uint32_t k = 0; k < fst->n_mut_subs; k++) {
		struct replay_opts ro = *full;
		struct replay_stats st = { 0 };

		ro.mutate_ctx = false;
		ro.mutate_only = fst->mut_subs[k];
		ro.verbose = -1;
		enum result res = replay_file(d->path, o->rec, &ro, &st);

		if (mutation_failed(res)) {
			fprintf(stderr, "  minimal: submission %u alone fails (%s): replay --mutate 0x%llx "
				"--mutate-regs --mutate-flags --mutate-rate %u --mutate-only %u --no-compare\n",
				ro.mutate_only, result_name(res), (unsigned long long)ro.mutate_seed,
				OPT(ro.mutate_rate, 10u), ro.mutate_only);
			run(d, o, r, &clean, "clean replay after minimizing");
			return;
		}
	}
	if (fst->mut_ctx) {
		struct replay_opts ro = *full;
		struct replay_stats st = { 0 };

		ro.mutate_regs = ro.mutate_flags = false;
		ro.verbose = -1;
		enum result res = replay_file(d->path, o->rec, &ro, &st);

		if (mutation_failed(res)) {
			fprintf(stderr, "  minimal: the context state mutations alone fail (%s): replay --mutate 0x%llx "
				"--mutate-ctx --mutate-rate %u --no-compare\n", result_name(res),
				(unsigned long long)ro.mutate_seed, OPT(ro.mutate_rate, 10u));
			run(d, o, r, &clean, "clean replay after minimizing");
			return;
		}
	}
	fprintf(stderr, "  minimal: no single submission (of %u mutated) fails alone; the failure needs several\n",
		fst->n_mut_subs);
}

enum result t_fuzz_stream(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 20u);
	uint64_t seed = o->seed ? o->seed : (now_ns() | 1);
	uint64_t muts = 0;

	for (uint32_t i = 0; i < n && (!r->failures || o->keep_going); i++) {
		struct replay_opts ro = base_opts(o);
		struct replay_stats st = { 0 };
		uint64_t s = seed + i;

		ro.mutate_seed = s;
		ro.mutate_regs = ro.mutate_flags = ro.mutate_ctx = true;
		ro.mutate_rate = 5;
		ro.no_compare = true;
		/* the driver ends a long job after 30 s: wait for longer than that */
		ro.timeout_s = o->timeout_s > 60 ? o->timeout_s : 60;
		enum result res = replay_file(d->path, o->rec, &ro, &st);

		muts += st.mutations;
		r->checks++;
		if (mutation_failed(res))
			check_fail(r, __FILE__, __LINE__, "seed 0x%llx: %s after %llu mutations "
				   "(repeat: replay --mutate 0x%llx --mutate-regs --mutate-flags --mutate-ctx "
				   "--mutate-rate 5 --no-compare)", (unsigned long long)s, result_name(res),
				   (unsigned long long)st.mutations, (unsigned long long)s);
		struct replay_opts clean = base_opts(o);

		run(d, o, r, &clean, "clean replay after a mutated one");
		if (mutation_failed(res))
			minimize(d, o, r, &ro, &st);
	}
	snprintf(r->detail, sizeof(r->detail), "%u mutated replays (seeds 0x%llx..), %llu mutations", n,
		 (unsigned long long)seed, (unsigned long long)muts);
	return R_PASS;
}

/*
 * Negative controls: proof that a replay would notice a wrong GPU output.
 *   1. a clean replay compares pages, and not all of them are zero;
 *   2. --corrupt-expect: every page compared against a flipped byte is reported,
 *      and no other (the comparison and its reporting work);
 *   3. --drop-job: a few compute or transfer jobs left out one at a time; the
 *      output they did not write must show as bad pages in at least one case
 *      (the recorded pages are real GPU output, and the replay sees the GPU's).
 */
enum result t_rec_detect(struct dev *d, const struct opts *o, struct report *r)
{
	struct replay_opts ro = base_opts(o);
	struct replay_stats st0 = { 0 };

	if (run_quiet(d, o, &ro, &st0) != R_PASS || !st0.records) {
		check_fail(r, __FILE__, __LINE__, "the clean replay does not pass: no control possible");
		return R_PASS;
	}
	EXPECT(r, st0.compared_pages > 0, "the recording has no EXPECT pages: nothing is compared");
	EXPECT(r, st0.zero_pages < st0.compared_pages,
	       "all %llu compared pages are zero: the comparison cannot tell output from no output",
	       (unsigned long long)st0.compared_pages);

	struct replay_stats sc = { 0 };

	ro.corrupt_expect = 7;
	run_quiet(d, o, &ro, &sc);
	ro.corrupt_expect = 0;
	EXPECT(r, sc.corrupted_pages > 0 && sc.bad_pages == sc.corrupted_pages,
	       "--corrupt-expect: %llu pages corrupted, %llu reported bad",
	       (unsigned long long)sc.corrupted_pages, (unsigned long long)sc.bad_pages);

	/* the first such job (an early part of the recording), then evenly spaced ones */
	const uint32_t total = (uint32_t)st0.droppable_jobs, k = total < 5 ? total : 5;
	uint32_t detected = 0;

	for (uint32_t i = 0; i < k; i++) {
		struct replay_stats sd = { 0 };

		ro.drop_job = i == 0 ? 1 : (uint32_t)((uint64_t)i * total / k);
		if (!ro.drop_job)
			ro.drop_job = 1;
		enum result res = run_quiet(d, o, &ro, &sd);

		EXPECT(r, sd.dropped_jobs == 1, "--drop-job %u: %llu jobs dropped", ro.drop_job,
		       (unsigned long long)sd.dropped_jobs);
		EXPECT(r, res == R_PASS || res == R_FAIL, "--drop-job %u: %s", ro.drop_job,
		       result_name(res));
		if (sd.bad_pages)
			detected++;
		if (o->verbose > 0)
			fprintf(stderr, "  drop-job %u of %u: %llu bad pages\n", ro.drop_job, total,
				(unsigned long long)sd.bad_pages);
	}
	EXPECT(r, k == 0 || detected > 0, "no dropped job changed a compared page (%u tried)", k);
	snprintf(r->detail, sizeof(r->detail),
		 "%llu pages compared (%llu all zero); %llu/%llu corrupted pages caught; "
		 "%u of %u dropped jobs caught",
		 (unsigned long long)st0.compared_pages, (unsigned long long)st0.zero_pages,
		 (unsigned long long)sc.bad_pages, (unsigned long long)sc.corrupted_pages, detected, k);
	return R_PASS;
}

/*
 * Full CCCBs (plan step 3.3): -n replays (default 3) with the recorded waits
 * skipped, so every submission of the recording is queued at once and each
 * context's command ring wraps (padding commands) and fills (jobs wait in the
 * scheduler for room). Every job must end; then a clean replay must match.
 */
enum result t_rec_flood(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 3u);
	struct replay_opts ro = base_opts(o);
	uint64_t skipped = 0, errors = 0;

	ro.no_wait = true;
	ro.no_compare = true;
	for (uint32_t i = 0; i < n; i++) {
		struct replay_stats st = { 0 };
		enum result res = replay_file(d->path, o->rec, &ro, &st);

		r->checks++;
		/*
		 * The recorded waits also protect the memory that the application
		 * unmaps, so without them jobs can fault. A driver 1.2 reports that
		 * in the fences; an older one says nothing.
		 */
		errors += st.job_errors;
		if (res != R_PASS && (res != R_JOBERR || st.timeouts))
			check_fail(r, __FILE__, __LINE__, "flooded replay %u: %s (%llu job errors, %llu timeouts)",
				   i + 1, result_name(res), (unsigned long long)st.job_errors,
				   (unsigned long long)st.timeouts);
		skipped += st.skipped_waits;
	}
	struct replay_opts clean = base_opts(o);

	run(d, o, r, &clean, "clean replay after the floods");
	size_t l = strlen(r->detail);

	snprintf(r->detail + l, sizeof(r->detail) - l, "; %u floods, %llu recorded waits skipped, %llu job errors", n,
		 (unsigned long long)skipped, (unsigned long long)errors);
	return R_PASS;
}
