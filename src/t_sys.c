// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * System suspend (plan step 6.3) and object churn beside real jobs (7.3).
 */
#include "lfwt.h"
#include "stream.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static bool mem_sleep_supported(void)
{
	char st[128];

	return sysfs_read("/sys/power/state", st, sizeof(st)) == 0 && strstr(st, "mem");
}

/* Suspend to RAM for `secs` seconds with rtcwake; 0, or -ENOENT without rtcwake. */
static int suspend_mem(uint32_t secs)
{
	char s[16];

	snprintf(s, sizeof(s), "%u", secs);
	const char *const argv[] = { "rtcwake", "-m", "mem", "-s", s, nullptr };

	return run_cmd(argv);
}

static pid_t replay_child(struct dev *d, const struct opts *o)
{
	fflush(nullptr);
	pid_t pid = fork();

	if (pid == 0) {
		struct replay_opts ro = { .timeout_s = o->timeout_s, .verbose = o->verbose,
					  .prio_override = INT32_MIN, .mask = replay_default_mask(o->rec) };
		struct replay_stats st = { 0 };

		_exit((int)replay_file(d->path, o->rec, &ro, &st));
	}
	return pid;
}

static enum result child_result(pid_t pid)
{
	int s = 0;

	if (pid <= 0 || waitpid(pid, &s, 0) != pid)
		return R_SETUP;
	return WIFEXITED(s) ? (enum result)WEXITSTATUS(s) : R_FAIL;
}

/*
 * Suspend to RAM and back (rtcwake -m mem), three times: with live objects
 * on an fd and the GPU idle; right after a burst of contexts were destroyed
 * (cleanup commands possibly in flight); and, with --rec, while a replay
 * runs (jobs in flight). Afterwards every object must still work, and the
 * replay must still give the recorded pages.
 */
enum result t_sys_suspend(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t secs = OPT(o->iters, 5u);

	if (!mem_sleep_supported())
		return R_SKIP;
	int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(populate(d, fd));
	int e = suspend_mem(secs);

	if (e == -ENOENT || e == 127) {
		close(fd);
		snprintf(r->detail, sizeof(r->detail), "rtcwake not installed");
		return R_SKIP;
	}
	EXPECT(r, e == 0, "rtcwake -m mem with idle objects: exit %d", e);
	/* the objects of the fd survived: they can still be used and destroyed */
	uint32_t vm, h;

	if (EXPECT_OK(r, vm_create(fd, &vm)) == 0) {
		if (EXPECT_OK(r, ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, vm, &h)) == 0)
			EXPECT_OK(r, ctx_destroy(fd, h));
		EXPECT_OK(r, vm_destroy(fd, vm));
	}
	close(fd);

	/* cleanup commands in flight */
	fd = dev_fd(d);
	SETUP(fd < 0 ? fd : 0);
	if (EXPECT_OK(r, vm_create(fd, &vm)) == 0) {
		for (int i = 0; i < 32; i++)
			if (ctx_create_zero(d, fd, (uint32_t)i % 3, 0, vm, &h) == 0)
				ctx_destroy(fd, h);
	}
	close(fd);
	EXPECT(r, suspend_mem(secs) == 0, "rtcwake -m mem right after context cleanups");
	dev_sanity(d, r);

	if (o->rec) {
		pid_t pid = replay_child(d, o);

		usleep(200 * 1000);
		EXPECT(r, suspend_mem(secs) == 0, "rtcwake -m mem during a replay");
		enum result res = child_result(pid);

		EXPECT(r, res == R_PASS, "replay across system suspend: %s", result_name(res));
	}
	snprintf(r->detail, sizeof(r->detail), "%s suspends to RAM of %u s", o->rec ? "3" : "2", secs);
	dev_health(d, o, r, "system suspend");
	return R_PASS;
}

/*
 * Objects created and destroyed while real jobs run (7.3): -t replays of
 * --rec (default 2) in child processes, and meanwhile, on other fds, contexts
 * of every type, free lists with HWRT datasets, and fds closed with every
 * object alive. The firmware cleans up contexts while others are busy; the
 * replays must still give the recorded pages.
 */
enum result t_rec_churn(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t nrep = OPT(o->threads, 2u);
	pid_t *pids = calloc(nrep, sizeof(*pids));
	uint32_t cycles = 0, fails = 0;

	for (uint32_t i = 0; i < nrep; i++)
		pids[i] = replay_child(d, o);
	for (;;) {
		bool running = false;

		for (uint32_t i = 0; i < nrep; i++) {
			int s;

			if (pids[i] > 0 && waitpid(pids[i], &s, WNOHANG) == 0)
				running = true;
			else if (pids[i] > 0) {
				r->checks++;
				enum result res = WIFEXITED(s) ? (enum result)WEXITSTATUS(s) : R_FAIL;

				if (res != R_PASS)
					check_fail(r, __FILE__, __LINE__, "replay %u beside the churn: %s", i,
						   result_name(res));
				pids[i] = 0;
			}
		}
		if (!running)
			break;
		/* one churn cycle */
		int fd = dev_fd(d);
		uint32_t vm, h;
		struct rt_env e;
		struct drm_pvr_ioctl_create_hwrt_dataset_args a;

		if (fd < 0) {
			fails++;
			break;
		}
		if (vm_create(fd, &vm) == 0) {
			for (uint32_t t = 0; t < 3; t++)
				if (ctx_create_zero(d, fd, t, 0, vm, &h) == 0)
					fails += ctx_destroy(fd, h) != 0;
				else
					fails++;
			fails += vm_destroy(fd, vm) != 0;
		}
		if (rt_env_init(d, fd, &e, 0) == 0) {
			rt_args(&e, &a);
			if (hwrt_create(fd, &a) == 0)
				fails += hwrt_destroy(fd, a.handle) != 0;
			else
				fails++;
			rt_env_fini(fd, &e);
		}
		close(fd);
		fd = dev_fd(d);
		if (fd >= 0) {
			fails += populate(d, fd) != 0;
			close(fd);      /* everything alive: cleanup by fd close */
		}
		cycles++;
	}
	EXPECT(r, fails == 0, "%u churn operations failed", fails);
	free(pids);
	snprintf(r->detail, sizeof(r->detail), "%u replays, %u churn cycles beside them", nrep, cycles);
	dev_health(d, o, r, "object churn beside replays");
	return R_PASS;
}
