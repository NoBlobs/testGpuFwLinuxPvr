// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Hardware recovery (plan phase 5), the scheduler timeout (3.4) and threads
 * submitting on one context (7.1). Every test here makes the GPU fault or
 * lock up on purpose with all-zero jobs (stream.h), or replays a recording
 * that does: group hwr, never in `all`.
 *
 * A guilty job must end (with a fence error or not) and an innocent replay
 * running beside it must still give the recorded pages.
 */
#include "lfwt.h"
#include "stream.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static struct replay_opts rec_opts(const struct opts *o)
{
	return (struct replay_opts){ .timeout_s = o->timeout_s, .verbose = o->verbose,
				     .prio_override = INT32_MIN, .mask = replay_default_mask(o->rec) };
}

/* Fork a process that replays o->rec with `ro`; its exit code is the result. */
static pid_t replay_child(struct dev *d, const struct opts *o, const struct replay_opts *ro)
{
	fflush(nullptr);
	pid_t pid = fork();

	if (pid == 0) {
		struct replay_stats st = { 0 };

		_exit((int)replay_file(d->path, o->rec, ro, &st));
	}
	return pid;
}

/* Wait for a replay_child; a check that it passed, or with lost_ok that it reported its lost jobs. */
static void replay_child_check(struct report *r, pid_t pid, const char *what, bool lost_ok)
{
	int s = 0;

	r->checks++;
	if (pid <= 0 || waitpid(pid, &s, 0) != pid) {
		check_fail(r, __FILE__, __LINE__, "%s: fork/wait failed", what);
		return;
	}
	if (!WIFEXITED(s)) {
		check_fail(r, __FILE__, __LINE__, "%s: killed by signal %d", what,
			   WIFSIGNALED(s) ? WTERMSIG(s) : 0);
		return;
	}
	enum result res = (enum result)WEXITSTATUS(s);

	/*
	 * A reset also loses the innocent jobs that run at that moment, or whose
	 * geometry was done: fine when the replay is told (EIO), never in silence.
	 */
	if (res != R_PASS && !(lost_ok && res == R_JOBERR))
		check_fail(r, __FILE__, __LINE__, "%s: %s", what, result_name(res));
}

/*
 * One guilty all-zero job of `type` on n, waited for. Returns 0 when it
 * ended (`*ms` its time, `*fence` the syncobj status), -ETIME when not.
 * A context that is lost because of it (driver 1.2) is replaced.
 */
static int guilty(struct dev *d, int fd, struct null_env *n, uint32_t type, uint64_t timeout_ns,
		  double *ms, int *fence)
{
	uint32_t so;
	int e;

	if ((e = syncobj_create(fd, false, &so)))
		return e;
	const uint64_t t0 = now_ns();

	const struct drm_pvr_sync_op op = { .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };

	if ((e = null_submit_renew(d, fd, n, type, &op, 1)) == 0) {
		e = syncobj_wait(fd, so, timeout_ns);
		if (ms)
			*ms = (double)(now_ns() - t0) / 1e6;
		if (fence)
			*fence = syncobj_status(fd, so);
		const uint32_t had = n->n_old;

		if (e == 0 && (e = null_renew(d, fd, n, type)) == 0 && n->n_old > had)
			ctx_destroy(fd, n->old[--n->n_old]);    /* nothing queued: no need to keep it */
	}
	syncobj_destroy(fd, so);
	return e;
}

/* ------------------------------------------------------------ 3.4 / 5.1 */
struct hang_events {
	double fw_reset, watchdog, sched_timeout, lost, first_fault;
};

static void hang_event(double ms, const char *msg, void *arg)
{
	struct hang_events *h = arg;
	double *slot = nullptr;

	if (strstr(msg, "context reset notification"))
		slot = &h->fw_reset;
	else if (strstr(msg, "FW stalled"))
		slot = &h->watchdog;
	else if (strstr(msg, "Job timeout") || strstr(msg, "job timed out"))
		slot = &h->sched_timeout;
	else if (strstr(msg, "lost") && strstr(msg, "evice"))
		slot = &h->lost;
	else if (strstr(msg, "Page fault") || strstr(msg, "page fault"))
		slot = &h->first_fault;
	if (slot && *slot < 0)
		*slot = ms;
}

static void ev(char *buf, size_t len, const char *name, double ms)
{
	size_t l = strlen(buf);

	if (ms >= 0)
		snprintf(buf + l, len - l, "%s%s %.0f ms", l ? ", " : "", name, ms);
}

/*
 * A recording with a job that faults or never ends (vkfwtest hwr-lockup,
 * hwr-fault, hwr-3d-fault, hwr-frag). Which mechanism ends it first: the
 * firmware's lockup detection (a context reset notification), the kernel
 * watchdog (FW stalled, hard reset) or the drm_sched job timeout? Every one
 * is timed from the start of the replay. The replay must end and the device
 * must work afterwards.
 */
enum result t_rec_hang(struct dev *d, const struct opts *o, struct report *r)
{
	struct replay_opts ro = rec_opts(o);
	struct hang_events h = { -1, -1, -1, -1, -1 };
	struct kfollow kf;
	const bool follow = kmsg_follow_open(&kf) == 0;

	ro.no_compare = true;
	ro.mask = nullptr;
	ro.timeout_s = OPT(o->timeout_s, 30u) < 120 ? 120 : o->timeout_s;
	const uint64_t t0 = now_ns();
	pid_t pid = replay_child(d, o, &ro);
	int s = 0;

	r->checks++;
	if (pid <= 0 || waitpid(pid, &s, 0) != pid) {
		check_fail(r, __FILE__, __LINE__, "fork/wait failed");
		return R_PASS;
	}
	const double total = (double)(now_ns() - t0) / 1e6;
	enum result res = WIFEXITED(s) ? (enum result)WEXITSTATUS(s) : R_FAIL;

	/* a fence error is what a hang should give; a timeout means nothing ended it */
	EXPECT(r, res == R_PASS || res == R_JOBERR, "replay of the hanging recording: %s after %.0f ms",
	       result_name(res), total);
	if (follow) {
		kmsg_follow_read(&kf, hang_event, &h);
		kmsg_follow_close(&kf);
	}
	char evs[160] = "";

	ev(evs, sizeof(evs), "firmware reset", h.fw_reset);
	ev(evs, sizeof(evs), "kernel watchdog", h.watchdog);
	ev(evs, sizeof(evs), "drm_sched timeout", h.sched_timeout);
	ev(evs, sizeof(evs), "page fault", h.first_fault);
	ev(evs, sizeof(evs), "device lost", h.lost);
	snprintf(r->detail, sizeof(r->detail), "replay %s in %.0f ms; %s", result_name(res), total,
		 evs[0] ? evs : (follow ? "no recovery event in the kernel log" : "kernel log not readable"));
	EXPECT(r, h.lost < 0, "the device was lost");
	dev_sanity(d, r);
	return R_PASS;
}

/* ------------------------------------------------------------ 5.2 / 5.3 */
/*
 * Guilty data master x innocent replay: an all-zero job of each type (compute,
 * transfer, geometry, fragment) while a replay of --rec runs in another
 * process; once with the recorded free lists, once with --shrink-freelists so
 * that grown free lists must be reconstructed after the reset (5.3). The
 * guilty job must end, the innocent replay must give the recorded pages.
 */
enum result t_hwr_matrix(struct dev *d, const struct opts *o, struct report *r)
{
	static const uint32_t types[] = { DRM_PVR_JOB_TYPE_COMPUTE, DRM_PVR_JOB_TYPE_GEOMETRY,
					  DRM_PVR_JOB_TYPE_FRAGMENT, DRM_PVR_JOB_TYPE_TRANSFER_FRAG };
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 2 * 1000000000ull;
	static struct null_env n;
	uint32_t cells = 0, ended = 0;
	char det[200] = "";

	for (int shrink = 0; shrink < 2; shrink++) {
		for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++) {
			char what[96];
			int fd = dev_fd(d);

			snprintf(what, sizeof(what), "guilty %s, innocent replay%s", job_type_name(types[t]),
				 shrink ? " with growing free lists" : "");
			if (fd < 0 || null_init(d, fd, &n, true)) {
				check_fail(r, __FILE__, __LINE__, "%s: setup failed", what);
				if (fd >= 0)
					close(fd);
				continue;
			}
			struct replay_opts ro = rec_opts(o);

			ro.shrink_freelists = shrink;
			pid_t pid = replay_child(d, o, &ro);

			usleep(20 * 1000);      /* let the innocent replay start submitting */
			double ms = 0;
			int fence = 0;
			int e = guilty(d, fd, &n, types[t], to, &ms, &fence);

			cells++;
			if (EXPECT(r, e == 0, "%s: the guilty job %s", what,
				   e == -ETIME ? "did not end" : errname(e)))
				ended++;
			replay_child_check(r, pid, what, true);
			if (lfwt_trace || o->verbose > 0)
				fprintf(stderr, "  %s: guilty ended in %.1f ms, fence %s\n", what, ms,
					fence == 1 ? "ok" : errname(fence));
			null_fini(fd, &n);
			close(fd);
			dev_sanity(d, r);
		}
	}
	snprintf(det, sizeof(det), "%u guilty x innocent cells, %u guilty jobs ended", cells, ended);
	snprintf(r->detail, sizeof(r->detail), "%s", det);
	return R_PASS;
}

/* ------------------------------------------------------------ 5.4 */
/*
 * A guilty job that arrives while the GPU powers down or up: the GPU is
 * runtime-suspended, then a guilty compute job resumes it; and a guilty job
 * submitted just as the autosuspend delay of the previous one runs out.
 * Under autosuspend delays 0, 10 and 50 ms.
 */
enum result t_hwr_pm(struct dev *d, const struct opts *o, struct report *r)
{
	static const uint32_t delays[] = { 0, 10, 50 };
	const uint32_t rounds = OPT(o->iters, 5u);
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
	char orig[32], ctl[16];
	static struct null_env n;
	uint32_t suspended = 0, jobs = 0;

	if (dev_power_read(d->path, "autosuspend_delay_ms", orig, sizeof(orig)) ||
	    dev_power_read(d->path, "control", ctl, sizeof(ctl)) || strcmp(ctl, "auto") != 0)
		return R_SKIP;
	if (dev_power_write(d->path, "autosuspend_delay_ms", orig))
		return R_SKIP;  /* not root */
	int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &n, false));
	for (size_t k = 0; k < sizeof(delays) / sizeof(delays[0]); k++) {
		char v[16];

		snprintf(v, sizeof(v), "%u", delays[k]);
		EXPECT_OK(r, dev_power_write(d->path, "autosuspend_delay_ms", v));
		for (uint32_t i = 0; i < rounds; i++) {
			/* from runtime suspend */
			if (wait_runtime_status(d->path, "suspended", delays[k] + 2000) == 0)
				suspended++;
			jobs++;
			EXPECT_OK(r, guilty(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, to, nullptr, nullptr));
			/* racing the autosuspend timer of that job */
			usleep(delays[k] * 1000);
			jobs++;
			EXPECT_OK(r, guilty(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, to, nullptr, nullptr));
		}
	}
	dev_power_write(d->path, "autosuspend_delay_ms", orig);
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%u guilty jobs around runtime suspend (%u from suspended)",
		 jobs, suspended);
	dev_health(d, o, r, "guilty jobs around runtime suspend");
	return R_PASS;
}

/* ------------------------------------------------------------ 5.5 */
/*
 * Recoveries in a row: -n guilty compute jobs one after the other (default
 * 100); then two guilty data masters at the same time (compute with
 * geometry, compute with fragment, geometry with fragment).
 */
enum result t_hwr_storm(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n_jobs = OPT(o->iters, 100u);
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
	static struct null_env n;
	uint32_t ended = 0, errors = 0;
	double worst = 0;
	int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &n, true));
	for (uint32_t i = 0; i < n_jobs; i++) {
		double ms = 0;
		int fence = 0;

		if (EXPECT_OK(r, guilty(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, to, &ms, &fence)))
			break;
		ended++;
		errors += fence != 1;
		if (ms > worst)
			worst = ms;
	}
	static const uint32_t pairs[][2] = {
		{ DRM_PVR_JOB_TYPE_COMPUTE, DRM_PVR_JOB_TYPE_GEOMETRY },
		{ DRM_PVR_JOB_TYPE_COMPUTE, DRM_PVR_JOB_TYPE_FRAGMENT },
		{ DRM_PVR_JOB_TYPE_GEOMETRY, DRM_PVR_JOB_TYPE_FRAGMENT },
	};
	for (size_t p = 0; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
		uint32_t so[2] = { 0, 0 };

		for (int k = 0; k < 2; k++) {
			SETUP(syncobj_create(fd, false, &so[k]));
			const struct drm_pvr_sync_op op = { .handle = so[k],
							    .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };

			EXPECT_OK(r, null_submit_renew(d, fd, &n, pairs[p][k], &op, 1));
		}
		for (int k = 0; k < 2; k++) {
			EXPECT(r, syncobj_wait(fd, so[k], to) == 0, "%s with %s at once: the %s job did not end",
			       job_type_name(pairs[p][0]), job_type_name(pairs[p][1]),
			       job_type_name(pairs[p][k]));
			syncobj_destroy(fd, so[k]);
		}
	}
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail),
		 "%u guilty compute jobs in a row (%u with a fence error, slowest %.1f ms); 3 pairs of guilty DMs",
		 ended, errors, worst);
	dev_health(d, o, r, "recoveries in a row");
	return R_PASS;
}

/* ------------------------------------------------------------ power between geometry and fragment */
/*
 * A geometry job whose fragment job has not been submitted: the clean-room firmware
 * loses the render if the GPU is powered off then, so the kernel must keep it on
 * (Imagination_Rogue's patchs-bug-fix/06-power-between-geometry-and-fragment), and let
 * it go when the fragment job ran, the dataset is destroyed or the fd is closed. The
 * all-zero geometry fails, but it counts all the same. A kernel without the patch fails
 * here: nothing in the UAPI tells it apart. rec-gap checks that the render survives.
 */
enum result t_geom_hold(struct dev *d, const struct opts *o, struct report *r)
{
	static const char *const ends[] = { "the fragment job", "destroying the dataset", "closing the fd" };
	const uint64_t to = 2 * (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
	static struct null_env n;
	uint32_t held = 0, released = 0;
	char ctl[16];

	if (dev_power_read(d->path, "control", ctl, sizeof(ctl)) || strcmp(ctl, "auto")) {
		snprintf(r->detail, sizeof(r->detail), "needs runtime power management (power/control = auto)");
		return R_SKIP;
	}
	const uint32_t off_ms = autosuspend_delay_ms(d->path) + 3000;

	for (size_t i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
		int fd = dev_fd(d);

		SETUP(fd < 0 ? fd : 0);
		SETUP(null_init(d, fd, &n, true));
		if (EXPECT_OK(r, wait_runtime_status(d->path, "suspended", off_ms))) {
			null_fini(fd, &n);      /* in use by something else: no answer to get */
			close(fd);
			break;
		}
		EXPECT_OK(r, guilty(d, fd, &n, DRM_PVR_JOB_TYPE_GEOMETRY, to, nullptr, nullptr));
		const bool on = wait_runtime_status(d->path, "suspended", off_ms - 2000) == -ETIME;

		held += on;
		EXPECT(r, on, "powered off after a geometry job without its fragment job (needs the kernel "
		       "patch 06-power-between-geometry-and-fragment)");
		if (i == 0)
			EXPECT_OK(r, guilty(d, fd, &n, DRM_PVR_JOB_TYPE_FRAGMENT, to, nullptr, nullptr));
		if (i == 1) {
			EXPECT_OK(r, hwrt_destroy(fd, n.hwrt));
			n.hwrt = 0;
		}
		if (i == 2) {
			free(n.old);
			n.old = nullptr;
			close(fd);
		}
		const bool off = wait_runtime_status(d->path, "suspended", off_ms) == 0;

		released += off;
		EXPECT(r, off, "the GPU stays on after %s", ends[i]);
		if (i < 2) {
			null_fini(fd, &n);
			close(fd);
		}
	}
	snprintf(r->detail, sizeof(r->detail),
		 "on after %u of 3 geometry jobs; off again after the fragment job, the dataset, the fd: %u of 3",
		 held, released);
	dev_health(d, o, r, "geometry jobs without fragment jobs");
	return R_PASS;
}

/* ------------------------------------------------------------ 7.1 */
struct sub_thread {
	struct dev *d;
	int fd;
	struct null_env *n;
	uint32_t count;
	uint32_t *so;
	uint32_t fails;
	pthread_barrier_t *bar;
	pthread_mutex_t *renew;
};

static void *sub_thread_fn(void *arg)
{
	struct sub_thread *t = arg;
	static thread_local uint8_t buf[8192];
	const uint32_t len = t->n->s.len[DRM_PVR_JOB_TYPE_COMPUTE];

	stream_fill_zero(t->d, DRM_PVR_JOB_TYPE_COMPUTE, len, buf, sizeof(buf));
	pthread_barrier_wait(t->bar);
	for (uint32_t i = 0; i < t->count; i++) {
		struct drm_pvr_sync_op op = { .handle = t->so[i], .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };
		struct drm_pvr_job j = {
			.type = DRM_PVR_JOB_TYPE_COMPUTE,
			.cmd_stream = (uint64_t)(uintptr_t)buf,
			.cmd_stream_len = stream_size(t->d, DRM_PVR_JOB_TYPE_COMPUTE, len),
			.sync_ops = DRM_PVR_OBJ_ARRAY(1, &op),
		};

		int e;

		/*
		 * A context lost to an earlier job (driver 1.2) takes no more: the first
		 * thread that notices puts a new one there for all. The others may lose
		 * that one before this job gets in, so more than one try is normal.
		 */
		for (uint32_t tries = 0; ; tries++) {
			pthread_mutex_lock(t->renew);
			j.context_handle = t->n->cc;
			pthread_mutex_unlock(t->renew);
			e = submit(t->fd, &j, 1);
			if (e != -EIO || tries == 100 || !ctx_is_lost(t->fd, j.context_handle))
				break;
			pthread_mutex_lock(t->renew);
			if (t->n->cc == j.context_handle)
				e = null_renew(t->d, t->fd, t->n, DRM_PVR_JOB_TYPE_COMPUTE);
			else
				e = 0;
			pthread_mutex_unlock(t->renew);
			if (e)
				break;
		}
		t->fails += e != 0;
	}
	return nullptr;
}

/*
 * Several threads submitting on the same fd and the same compute context at
 * once (-t threads, default 4; -n jobs each, default 25): the kernel's
 * locking around one queue and the order of its kicks. The jobs are all-zero
 * (each one faults), so this belongs to the hwr group.
 */
enum result t_null_threads(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t nt = OPT(o->threads, 4u), per = OPT(o->iters, 25u);
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
	static struct null_env n;
	int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &n, false));
	if (!n.s.len[DRM_PVR_JOB_TYPE_COMPUTE])
		return R_SKIP;
	struct sub_thread *th = calloc(nt, sizeof(*th));
	pthread_t *tid = calloc(nt, sizeof(*tid));
	pthread_barrier_t bar;
	pthread_mutex_t renew = PTHREAD_MUTEX_INITIALIZER;

	pthread_barrier_init(&bar, nullptr, nt);
	for (uint32_t i = 0; i < nt; i++) {
		th[i] = (struct sub_thread){ .d = d, .fd = fd, .n = &n, .count = per, .bar = &bar,
					    .renew = &renew };
		th[i].so = calloc(per, sizeof(uint32_t));
		for (uint32_t k = 0; k < per; k++)
			SETUP(syncobj_create(fd, false, &th[i].so[k]));
	}
	for (uint32_t i = 0; i < nt; i++)
		pthread_create(&tid[i], nullptr, sub_thread_fn, &th[i]);
	uint32_t fails = 0, hung = 0;

	for (uint32_t i = 0; i < nt; i++) {
		pthread_join(tid[i], nullptr);
		fails += th[i].fails;
	}
	for (uint32_t i = 0; i < nt; i++) {
		for (uint32_t k = 0; k < per; k++) {
			if (syncobj_wait(fd, th[i].so[k], to) == -ETIME)
				hung++;
			syncobj_destroy(fd, th[i].so[k]);
		}
		free(th[i].so);
	}
	EXPECT(r, fails == 0, "%u of %u submissions refused", fails, nt * per);
	EXPECT(r, hung == 0, "%u of %u jobs did not end", hung, nt * per);
	pthread_barrier_destroy(&bar);
	free(th);
	free(tid);
	const uint32_t lost = n.n_old;

	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%u threads x %u all-zero compute jobs on one context%s", nt, per,
		 lost ? " at a time, replaced when lost" : "");
	dev_health(d, o, r, "threads submitting on one context");
	return R_PASS;
}
