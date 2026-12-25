// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Lifecycle tests: firmware objects created and destroyed in bulk, by fd
 * close, by process exit and from several threads at once; and the hwr
 * group, which runs jobs with all-zero registers.
 */
#include "lfwt.h"
#include "stream.h"
#include "leak.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

/* Every object type can still be created and destroyed. */
enum result dev_sanity(struct dev *d, struct report *r)
{
	struct rt_env e;
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;
	uint32_t h;

	if (EXPECT_OK(r, rt_env_init(d, d->fd, &e, 0)) != 0) {
		rt_env_fini(d->fd, &e);
		return R_FAIL;
	}
	for (uint32_t t = 0; t < 3; t++)
		if (EXPECT_OK(r, ctx_create_zero(d, d->fd, t, 0, e.vm, &h)) == 0)
			EXPECT_OK(r, ctx_destroy(d->fd, h));
	rt_args(&e, &a);
	if (EXPECT_OK(r, hwrt_create(d->fd, &a)) == 0)
		EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
	rt_env_fini(d->fd, &e);
	return R_PASS;
}

/* Sanity, then a clean replay of --rec when given: the GPU still renders correctly. */
void dev_health(struct dev *d, const struct opts *o, struct report *r, const char *after)
{
	dev_sanity(d, r);
	if (!o->rec)
		return;
	struct replay_opts ro = { .timeout_s = o->timeout_s, .verbose = o->verbose,
				  .prio_override = INT32_MIN };
	struct replay_stats st = { 0 };
	enum result res = replay_file(d->path, o->rec, &ro, &st);

	EXPECT(r, res == R_PASS, "clean replay after %s: %s (%llu bad pages, %llu job errors, %llu timeouts)",
	       after, result_name(res), (unsigned long long)st.bad_pages,
	       (unsigned long long)st.job_errors, (unsigned long long)st.timeouts);
}

/* ------------------------------------------------------------ churn */
enum result t_ctx_churn(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 300u);
	static const int32_t prios[] = { DRM_PVR_CTX_PRIORITY_NORMAL, DRM_PVR_CTX_PRIORITY_LOW,
					 DRM_PVR_CTX_PRIORITY_HIGH };
	uint32_t vm, h, fails = 0;
	bool high = geteuid() == 0;

	SETUP(vm_create(d->fd, &vm));
	uint64_t t0 = now_ns();

	for (uint32_t i = 0; i < n; i++) {
		int32_t p = prios[(i / 3) % (high ? 3 : 2)];

		if (ctx_create_zero(d, d->fd, i % 3, p, vm, &h) != 0 || ctx_destroy(d->fd, h) != 0)
			fails++;
	}
	EXPECT(r, fails == 0, "%u of %u create/destroy cycles failed", fails, n);
	snprintf(r->detail, sizeof(r->detail), "%u contexts, %.1f us per cycle", n,
		 (double)(now_ns() - t0) / 1e3 / n);
	vm_destroy(d->fd, vm);
	dev_sanity(d, r);
	return R_PASS;
}

enum result t_rt_churn(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 100u);
	uint32_t fails = 0;

	for (uint32_t i = 0; i < n; i++) {
		struct rt_env e;
		struct drm_pvr_ioctl_create_hwrt_dataset_args a;

		if (rt_env_init(d, d->fd, &e, 0) == 0) {
			rt_args(&e, &a);
			if (hwrt_create(d->fd, &a) != 0 || hwrt_destroy(d->fd, a.handle) != 0)
				fails++;
		} else {
			fails++;
		}
		rt_env_fini(d->fd, &e);
	}
	EXPECT(r, fails == 0, "%u of %u free list + HWRT cycles failed", fails, n);
	snprintf(r->detail, sizeof(r->detail), "%u cycles", n);
	dev_sanity(d, r);
	return R_PASS;
}

/* ------------------------------------------------------------ fd close / process exit */
/* Create one of everything on fd and leave it all alive. */
int populate(struct dev *d, int fd)
{
	struct rt_env e;
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;
	uint32_t h, so;
	struct bo b;
	int err;

	if ((err = rt_env_init(d, fd, &e, 0)))
		return err;
	rt_args(&e, &a);
	if ((err = hwrt_create(fd, &a)))
		return err;
	for (uint32_t t = 0; t < 3; t++)
		if ((err = ctx_create_zero(d, fd, t, 0, e.vm, &h)))
			return err;
	if ((err = bo_new(d, fd, e.vm, DRM_PVR_HEAP_GENERAL, 1 << 20,
			  DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &b)))
		return err;
	memset(b.map, 0x5a, 1 << 20);
	/* a mapping left behind would keep the file open after close(fd): nothing would be cleaned up */
	munmap(b.map, 1 << 20);
	return syncobj_create(fd, true, &so);
}

enum result t_fd_close(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 30u);

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	for (uint32_t i = 0; i < n; i++) {
		int fd = dev_fd(d);

		if (EXPECT(r, fd >= 0, "open: %s", errname(fd))) {
			EXPECT_OK(r, populate(d, fd));
			close(fd);
		}
	}
	snprintf(r->detail, sizeof(r->detail), "%u fds", n);
	dev_sanity(d, r);
	return R_PASS;
}

enum result t_fork_exit(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 20u);

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	fflush(nullptr);
	for (uint32_t i = 0; i < n; i++) {
		pid_t pid = fork();

		if (pid == 0) {
			int fd = dev_fd(d);

			if (fd < 0 || populate(d, fd) != 0)
				_exit(1);
			if (i & 1)
				raise(SIGKILL);
			_exit(0);
		}
		int st = 0;

		if (pid < 0 || waitpid(pid, &st, 0) != pid) {
			check_fail(r, __FILE__, __LINE__, "fork/waitpid failed");
			break;
		}
		r->checks++;
		bool ok = (i & 1) ? WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL
				  : WIFEXITED(st) && WEXITSTATUS(st) == 0;
		if (!ok)
			check_fail(r, __FILE__, __LINE__, "child %u: status 0x%x", i, st);
	}
	snprintf(r->detail, sizeof(r->detail), "%u processes (half killed)", n);
	dev_sanity(d, r);
	return R_PASS;
}

/* ------------------------------------------------------------ race */
struct race_arg {
	struct dev *d;
	int fd;
	uint32_t vm;
	uint32_t iters;
	uint32_t seed;
	uint32_t fails;
	pthread_barrier_t *bar;
};

static void *race_thread(void *p)
{
	struct race_arg *a = p;
	uint32_t live[8] = { 0 };
	uint32_t x = a->seed;

	pthread_barrier_wait(a->bar);
	for (uint32_t i = 0; i < a->iters; i++) {
		x = x * 1664525u + 1013904223u;
		uint32_t slot = (x >> 8) % 8;

		if (live[slot]) {
			if (ctx_destroy(a->fd, live[slot]))
				a->fails++;
			live[slot] = 0;
		} else if (ctx_create_zero(a->d, a->fd, (x >> 16) % 3, 0, a->vm, &live[slot])) {
			a->fails++;
			live[slot] = 0;
		}
	}
	for (int s = 0; s < 8; s++)
		if (live[s] && ctx_destroy(a->fd, live[s]))
			a->fails++;
	return nullptr;
}

enum result t_ctx_race(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t nt = OPT(o->threads, 4u), iters = OPT(o->iters, 400u);
	uint32_t shared_vm;

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	SETUP(vm_create(d->fd, &shared_vm));
	/* round 0: one fd per thread; round 1: every thread on the shared fd */
	for (int round = 0; round < 2; round++) {
		pthread_t *th = calloc(nt, sizeof(*th));
		struct race_arg *args = calloc(nt, sizeof(*args));
		pthread_barrier_t bar;

		pthread_barrier_init(&bar, nullptr, nt);
		for (uint32_t i = 0; i < nt; i++) {
			struct race_arg *a = &args[i];

			*a = (struct race_arg){ .d = d, .iters = iters, .seed = i * 7919 + 1 + round,
						.bar = &bar };
			if (round == 0) {
				a->fd = dev_fd(d);
				if (a->fd < 0 || vm_create(a->fd, &a->vm))
					return R_SETUP;
			} else {
				a->fd = d->fd;
				a->vm = shared_vm;
			}
			pthread_create(&th[i], nullptr, race_thread, a);
		}
		uint32_t fails = 0;

		for (uint32_t i = 0; i < nt; i++) {
			pthread_join(th[i], nullptr);
			fails += args[i].fails;
			if (round == 0) {
				vm_destroy(args[i].fd, args[i].vm);
				close(args[i].fd);
			}
		}
		EXPECT(r, fails == 0, "%s: %u failed ioctls", round ? "shared fd" : "fd per thread", fails);
		pthread_barrier_destroy(&bar);
		free(th);
		free(args);
	}
	vm_destroy(d->fd, shared_vm);
	snprintf(r->detail, sizeof(r->detail), "%u threads x %u operations, twice", nt, iters);
	dev_sanity(d, r);
	return R_PASS;
}

/* ------------------------------------------------------------ hwr: all-zero jobs */
static enum result null_job(struct dev *d, const struct opts *o, struct report *r, uint32_t type)
{
	static struct null_env n;
	uint32_t so;
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;

	SETUP(null_init(d, d->fd, &n, false));
	SETUP(syncobj_create(d->fd, false, &so));
	uint64_t t0 = now_ns();

	if (EXPECT_OK(r, null_submit(d, d->fd, &n, type, so)) != 0)
		return R_PASS;
	int e = syncobj_wait(d->fd, so, to);
	double ms = (double)(now_ns() - t0) / 1e6;

	if (e == -ETIME) {
		r->worst = R_TIMEOUT;
		snprintf(r->detail, sizeof(r->detail), "the job did not finish in %u s", OPT(o->timeout_s, 30u));
		return R_PASS;
	}
	EXPECT(r, e == 0, "wait: %s", errname(e));
	int st = syncobj_status(d->fd, so);

	snprintf(r->detail, sizeof(r->detail), "finished in %.1f ms, fence %s", ms,
		 st == 1 ? "ok" : errname(st));
	/* a second job on the same (possibly guilty) context must not hang either */
	uint32_t so2;

	SETUP(syncobj_create(d->fd, false, &so2));
	if (null_submit(d, d->fd, &n, type, so2) == 0) {
		e = syncobj_wait(d->fd, so2, to);
		if (e == -ETIME)
			r->worst = R_TIMEOUT;
	}
	ctx_destroy(d->fd, n.cc);
	ctx_destroy(d->fd, n.tc);
	vm_destroy(d->fd, n.vm);
	dev_health(d, o, r, "an all-zero job");
	return R_PASS;
}

enum result t_null_cdm(struct dev *d, const struct opts *o, struct report *r)
{
	return null_job(d, o, r, DRM_PVR_JOB_TYPE_COMPUTE);
}

enum result t_null_tq(struct dev *d, const struct opts *o, struct report *r)
{
	return null_job(d, o, r, DRM_PVR_JOB_TYPE_TRANSFER_FRAG);
}

enum result t_null_destroy(struct dev *d, const struct opts *o, struct report *r)
{
	static struct null_env n;
	const uint32_t jobs = OPT(o->iters, 8u);
	uint32_t queued = 0;
	int fd = dev_fd(d);

	if (fd < 0)
		return R_SETUP;
	SETUP(null_init(d, fd, &n, false));
	for (uint32_t i = 0; i < jobs; i++) {
		uint32_t so;

		SETUP(syncobj_create(fd, false, &so));
		int e = null_submit(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, so);

		/* lost to the first jobs already (driver 1.2): those are what there is to destroy */
		if (e == -EIO && queued && ctx_is_lost(fd, n.cc))
			break;
		EXPECT_OK(r, e);
		queued++;
	}
	EXPECT_OK(r, ctx_destroy(fd, n.cc));
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%u jobs queued, then context and fd destroyed", queued);
	dev_health(d, o, r, "destroying a context with queued all-zero jobs");
	return R_PASS;
}

/* ------------------------------------------------------------ leaks (7.4) */
/*
 * -n rounds (default 20) of everything the life group does, plus replays of
 * --rec, after one warm-up round; then, once the kernel has cleaned up, the
 * process's fds and mappings, the device's DRM clients and the system's
 * dma-bufs must be back where they were, and the kernel's Shmem and
 * unreclaimable slab within 16 MiB.
 */
enum result t_leaks(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t rounds = OPT(o->iters, 20u);
	struct leak_snap before, after;
	char det[160];

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	for (uint32_t i = 0; i <= rounds; i++) {
		uint32_t vm, h;
		struct rt_env e;
		struct drm_pvr_ioctl_create_hwrt_dataset_args a;
		int fd;

		if (EXPECT_OK(r, vm_create(d->fd, &vm)) == 0) {
			for (uint32_t t = 0; t < 3; t++)
				if (EXPECT_OK(r, ctx_create_zero(d, d->fd, t, 0, vm, &h)) == 0)
					EXPECT_OK(r, ctx_destroy(d->fd, h));
			EXPECT_OK(r, vm_destroy(d->fd, vm));
		}
		if (EXPECT_OK(r, rt_env_init(d, d->fd, &e, 0)) == 0) {
			rt_args(&e, &a);
			if (EXPECT_OK(r, hwrt_create(d->fd, &a)) == 0)
				EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
		}
		rt_env_fini(d->fd, &e);
		fd = dev_fd(d);
		if (EXPECT(r, fd >= 0, "open: %s", errname(fd))) {
			EXPECT_OK(r, populate(d, fd));
			close(fd);
		}
		if (o->rec && i % 4 == 0) {
			struct replay_opts ro = { .timeout_s = o->timeout_s, .verbose = -1,
						  .prio_override = INT32_MIN, .mask = replay_default_mask(o->rec) };
			struct replay_stats st = { 0 };

			EXPECT(r, replay_file(d->path, o->rec, &ro, &st) == R_PASS, "replay in round %u", i);
		}
		if (i == 0) {
			/* the first round allocates what stays cached (page tables, slab pages) */
			leak_settle(d);
			leak_snapshot(&before);
		}
	}
	leak_settle(d);
	leak_snapshot(&after);
	leak_compare(r, "after the rounds", &before, &after, 16 * 1024, det, sizeof(det));
	snprintf(r->detail, sizeof(r->detail), "%u rounds%s: %.200s", rounds, o->rec ? " with replays" : "",
		 det[0] ? det : "nothing measurable");
	return R_PASS;
}
