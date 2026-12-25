// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Job dependencies (plan step 3.2), the faulty context (3.5), priorities with
 * latency (3.6) and the free-list reconstruction event (4.2).
 *
 * deps, ctx-faulty and hwr-recon use all-zero jobs (each one faults or locks
 * up a data master), so they are in the hwr group. prio-latency replays a
 * recording.
 */
#include "lfwt.h"
#include "stream.h"
#include "uapi_vk1.4.h"

#include <errno.h>
#include <linux/sync_file.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* ------------------------------------------------------------ helpers */
/* A sync_file of a binary syncobj's fence; the fd or -errno. */
static int export_sync_file(int fd, uint32_t so)
{
	struct drm_syncobj_handle h = {
		.handle = so, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1,
	};
	int e = xioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h);

	return e ? e : h.fd;
}

/* Put a sync_file's fence into syncobj `so` of fd. */
static int import_sync_file(int fd, uint32_t so, int sf)
{
	struct drm_syncobj_handle h = {
		.handle = so, .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE, .fd = sf,
	};

	return xioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &h);
}

/* The signal time of a signalled binary syncobj's fence (CLOCK_MONOTONIC ns), 0 if unknown. */
static uint64_t fence_time(int fd, uint32_t so)
{
	int sf = export_sync_file(fd, so);
	struct sync_fence_info fi[4];
	struct sync_file_info info = { .num_fences = 4, .sync_fence_info = (uint64_t)(uintptr_t)fi };
	uint64_t t = 0;

	if (sf < 0)
		return 0;
	memset(fi, 0, sizeof(fi));
	if (xioctl(sf, SYNC_IOC_FILE_INFO, &info) == 0)
		for (uint32_t i = 0; i < info.num_fences && i < 4; i++)
			if (fi[i].timestamp_ns > t)
				t = fi[i].timestamp_ns;
	close(sf);
	return t;
}

/*
 * One all-zero compute job on context `*ctx` of n, with extra wait ops, signalling
 * `out`. A context lost to an earlier job (driver 1.2) is replaced, in `*ctx` too.
 */
static int dep_job(struct dev *d, int fd, struct null_env *n, uint32_t *ctx,
		   const struct drm_pvr_sync_op *waits, uint32_t nwaits, uint32_t out)
{
	struct drm_pvr_sync_op ops[8];
	uint32_t k = 0;

	for (uint32_t i = 0; i < nwaits && k < 7; i++)
		ops[k++] = waits[i];
	ops[k++] = (struct drm_pvr_sync_op){ .handle = out, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };
	const uint32_t save = n->cc;

	n->cc = *ctx;
	const int e = null_submit_renew(d, fd, n, DRM_PVR_JOB_TYPE_COMPUTE, ops, k);

	if (ctx != &n->cc) {
		*ctx = n->cc;
		n->cc = save;
	}
	return e;
}

static struct drm_pvr_sync_op wait_on(uint32_t so)
{
	return (struct drm_pvr_sync_op){ .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_WAIT };
}

/* B must end no earlier than A. */
static void check_order(struct report *r, const char *what, uint64_t ta, uint64_t tb)
{
	if (!ta || !tb) {
		r->checks++;
		return;         /* no timestamps on this kernel: nothing to compare */
	}
	EXPECT(r, tb >= ta, "%s: the dependent job ended %.3f ms before the one it waits for", what,
	       (double)(ta - tb) / 1e6);
}

/* ------------------------------------------------------------ 3.2 */
/*
 * Dependencies between all-zero compute jobs:
 *   - another context of the same fd (a native dependency: a firmware fence wait);
 *   - another fd, through a sync_file (a non-native dependency, waited by the kernel);
 *   - another process, through a sync_file inherited across fork();
 *   - a timeline point, waited before and after it signalled;
 *   - a syncobj created signalled (already signalled);
 *   - a chain of -n jobs on alternating contexts, each waiting for the previous;
 *   - a future timeline point that nothing will signal yet: refused at submission.
 * Every waiting job must end, no earlier than the job it waits for.
 */
enum result t_deps(struct dev *d, const struct opts *o, struct report *r)
{
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
	const uint32_t chain = OPT(o->iters, 32u);
	static struct null_env n, n2;
	uint32_t cc2, a, b, c;
	int fd = dev_fd(d), fd2 = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(fd2 < 0 ? fd2 : 0);
	SETUP(null_init(d, fd, &n, false));
	SETUP(null_init(d, fd2, &n2, false));
	SETUP(ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, n.vm, &cc2));
	if (!n.s.len[DRM_PVR_JOB_TYPE_COMPUTE])
		return R_SKIP;

	/* another context, same fd */
	SETUP(syncobj_create(fd, false, &a));
	SETUP(syncobj_create(fd, false, &b));
	EXPECT_OK(r, dep_job(d, fd, &n, &n.cc, nullptr, 0, a));
	struct drm_pvr_sync_op w = wait_on(a);

	EXPECT_OK(r, dep_job(d, fd, &n, &cc2, &w, 1, b));
	EXPECT_OK(r, syncobj_wait(fd, b, to));
	check_order(r, "other context", fence_time(fd, a), fence_time(fd, b));

	/* another fd, through a sync_file */
	uint32_t a2, b2;

	SETUP(syncobj_create(fd, false, &a2));
	SETUP(syncobj_create(fd2, false, &b2));
	SETUP(syncobj_create(fd2, false, &c));
	EXPECT_OK(r, dep_job(d, fd, &n, &n.cc, nullptr, 0, a2));
	int sf = export_sync_file(fd, a2);

	if (EXPECT(r, sf >= 0, "export sync_file: %s", errname(sf))) {
		EXPECT_OK(r, import_sync_file(fd2, c, sf));
		w = wait_on(c);
		EXPECT_OK(r, dep_job(d, fd2, &n2, &n2.cc, &w, 1, b2));
		EXPECT_OK(r, syncobj_wait(fd2, b2, to));
		check_order(r, "other fd", fence_time(fd, a2), fence_time(fd2, b2));
	}

	/* another process, through the same sync_file */
	uint32_t a3;

	SETUP(syncobj_create(fd, false, &a3));
	EXPECT_OK(r, dep_job(d, fd, &n, &n.cc, nullptr, 0, a3));
	int sf3 = export_sync_file(fd, a3), pipefd[2];

	if (EXPECT(r, sf3 >= 0 && pipe(pipefd) == 0, "export sync_file / pipe")) {
		fflush(nullptr);
		pid_t pid = fork();

		if (pid == 0) {
			static struct null_env nc;
			uint64_t tb = 0;
			uint32_t in, out;
			int cfd = dev_fd(d);

			if (cfd >= 0 && null_init(d, cfd, &nc, false) == 0 && syncobj_create(cfd, false, &in) == 0 &&
			    syncobj_create(cfd, false, &out) == 0 && import_sync_file(cfd, in, sf3) == 0) {
				struct drm_pvr_sync_op cw = wait_on(in);

				if (dep_job(d, cfd, &nc, &nc.cc, &cw, 1, out) == 0 && syncobj_wait(cfd, out, to) == 0)
					tb = fence_time(cfd, out);
			}
			if (write(pipefd[1], &tb, sizeof(tb)) != sizeof(tb))
				_exit(2);
			_exit(tb ? 0 : 1);
		}
		uint64_t tb = 0;
		int s = 0;

		close(pipefd[1]);
		EXPECT(r, read(pipefd[0], &tb, sizeof(tb)) == sizeof(tb) && tb,
		       "the job of the other process did not end");
		close(pipefd[0]);
		waitpid(pid, &s, 0);
		check_order(r, "other process", fence_time(fd, a3), tb);
		close(sf3);
	}

	/* a timeline point: waited before and after it signalled */
	uint32_t tl, b4, b5;

	SETUP(syncobj_create(fd, false, &tl));
	SETUP(syncobj_create(fd, false, &b4));
	SETUP(syncobj_create(fd, false, &b5));
	{
		struct drm_pvr_sync_op ops[2] = {
			{ .handle = tl, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL |
						 DRM_PVR_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ, .value = 1 },
			{ .handle = b4, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL },
		};

		EXPECT_OK(r, null_submit_renew(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, ops, 2));
		struct drm_pvr_sync_op tw = { .handle = tl, .value = 1,
					      .flags = DRM_PVR_SYNC_OP_FLAG_WAIT |
						       DRM_PVR_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ };

		EXPECT_OK(r, dep_job(d, fd, &n, &cc2, &tw, 1, b5));
		EXPECT_OK(r, syncobj_wait(fd, b5, to));
		check_order(r, "timeline point", fence_time(fd, b4), fence_time(fd, b5));
		/* the same point, already signalled */
		uint32_t b6;

		SETUP(syncobj_create(fd, false, &b6));
		EXPECT_OK(r, dep_job(d, fd, &n, &n.cc, &tw, 1, b6));
		EXPECT_OK(r, syncobj_wait(fd, b6, to));
		/* a point nothing has submitted yet */
		tw.value = 5;
		EXPECT_OK(r, null_renew(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE));   /* not refused for that */
		EXPECT_FAIL(r, dep_job(d, fd, &n, &n.cc, &tw, 1, b6));
	}

	/* a syncobj created signalled */
	uint32_t sig, b7;

	SETUP(syncobj_create(fd, true, &sig));
	SETUP(syncobj_create(fd, false, &b7));
	w = wait_on(sig);
	EXPECT_OK(r, dep_job(d, fd, &n, &n.cc, &w, 1, b7));
	EXPECT_OK(r, syncobj_wait(fd, b7, to));

	/* a chain on alternating contexts */
	uint32_t *links = calloc(chain, sizeof(*links));
	uint32_t made = 0;

	for (uint32_t i = 0; i < chain; i++) {
		if (syncobj_create(fd, false, &links[i]))
			break;
		struct drm_pvr_sync_op cw = wait_on(i ? links[i - 1] : sig);

		if (EXPECT_OK(r, dep_job(d, fd, &n, i & 1 ? &cc2 : &n.cc, &cw, 1, links[i])))
			break;
		made++;
	}
	if (made)
		EXPECT_OK(r, syncobj_wait(fd, links[made - 1], to * 2));
	uint32_t misordered = 0;

	for (uint32_t i = 1; i < made; i++) {
		uint64_t t0 = fence_time(fd, links[i - 1]), t1 = fence_time(fd, links[i]);

		misordered += t0 && t1 && t1 < t0;
	}
	EXPECT(r, misordered == 0, "%u links of the chain ended before the job they wait for", misordered);
	free(links);

	ctx_destroy(fd, cc2);
	null_fini(fd, &n);
	null_fini(fd2, &n2);
	close(fd);
	close(fd2);
	snprintf(r->detail, sizeof(r->detail),
		 "context, fd, process, timeline (pending and signalled), signalled syncobj, chain of %u; "
		 "future point refused", made);
	dev_health(d, o, r, "dependencies between all-zero jobs");
	return R_PASS;
}

/* ------------------------------------------------------------ 3.5 */
struct sched_ev {
	uint32_t timeouts, resets;
};

static void sched_event(double ms, const char *msg, void *arg)
{
	struct sched_ev *s = arg;

	(void)ms;
	if (strstr(msg, "Job timeout") || strstr(msg, "job timed out"))
		s->timeouts++;
	if (strstr(msg, "context reset notification"))
		s->resets++;
}

/*
 * The faulty context: the kernel marks a context faulty when the scheduler
 * times out (2 x 30 s) with its jobs unfinished, and every later submission
 * on it gets EIO. Since driver 1.2 a reset by the firmware marks it too, and
 * GET_CONTEXT_STATE tells; before, it did not. An all-zero transfer job runs
 * until the firmware's lockup detection or the scheduler timeout ends it; then
 * a second job on the same context must be refused exactly when the driver
 * says that it is lost (1.2), or when a scheduler timeout was logged. Another context of the fd must
 * keep working, and a new context must work. With the clean-room firmware the
 * lockup detection (about 30 s) comes first; a build with
 * patch/Imagination_BXE-2-32/0002 (TEST_FW_NO_LOCKUP_DETECT) reaches the
 * scheduler timeout and the EIO case.
 */
enum result t_ctx_faulty(struct dev *d, const struct opts *o, struct report *r)
{
	const uint64_t to = 150ull * 1000000000ull;
	static struct null_env n;
	struct sched_ev ev = { 0 };
	struct kfollow kf;
	int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &n, false));
	const bool follow = kmsg_follow_open(&kf) == 0;
	uint32_t so;

	SETUP(syncobj_create(fd, false, &so));
	const uint64_t t0 = now_ns();

	EXPECT_OK(r, null_submit(d, fd, &n, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, so));
	int e = syncobj_wait(fd, so, to);
	const double ms = (double)(now_ns() - t0) / 1e6;

	EXPECT(r, e == 0, "the all-zero transfer job did not end in 150 s");
	if (follow) {
		kmsg_follow_read(&kf, sched_event, &ev);
		kmsg_follow_close(&kf);
	}
	struct ctx_state_args cs = { .handle = n.tc };
	const bool has_state = xioctl(fd, IOCTL_GET_CONTEXT_STATE, &cs) == 0;
	const bool lost = has_state && (cs.flags & STATE_LOST);
	/* a second job on the same context */
	uint32_t so2;

	SETUP(syncobj_create(fd, false, &so2));
	int e2 = null_submit_ops(d, fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, nullptr, 0);   /* other context */

	EXPECT(r, e2 == 0, "a compute job on another context of the fd: %s", errname(e2));
	if (follow || has_state) {      /* otherwise there is nothing to compare with */
		struct drm_pvr_sync_op op = { .handle = so2, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };
		int e3 = null_submit_ops(d, fd, &n, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, &op, 1);

		if (has_state)
			EXPECT(r, e3 == (lost ? -EIO : 0), "the context is%s lost, and a new job got %s",
			       lost ? "" : " not", errname(e3));
		if (ev.timeouts)
			EXPECT(r, e3 == -EIO, "after a scheduler timeout the context must be faulty: got %s",
			       errname(e3));
		else if (!has_state)
			EXPECT(r, e3 == 0, "no scheduler timeout, so the context is not faulty: got %s", errname(e3));
		if (e3 == 0)
			syncobj_wait(fd, so2, to);
		/* a new transfer context works */
		uint32_t tc2;

		if (EXPECT_OK(r, ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_TRANSFER_FRAG, 0, n.vm, &tc2)) == 0) {
			EXPECT_OK(r, ctx_destroy(fd, tc2));
		}
	}
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail),
		 "all-zero transfer ended in %.0f ms; %u firmware resets, %u scheduler timeouts: context %s",
		 ms, ev.resets, ev.timeouts, ev.timeouts || lost ? "faulty (EIO)" : "not faulty");
	dev_health(d, o, r, "a faulty context");
	return R_PASS;
}

/* ------------------------------------------------------------ 4.2 */
static bool trace_mentions(const char *path, const char *a, const char *b)
{
	FILE *f = fopen(path, "re");
	char line[512];
	bool hit = false;

	if (!f)
		return false;
	while (!hit && fgets(line, sizeof(line), f))
		hit = strcasestr(line, a) || (b && strcasestr(line, b));
	fclose(f);
	return hit;
}

/*
 * FWCCB FREELISTS_RECONSTRUCTION: a recovery while a geometry job holds free
 * lists makes the firmware ask the host to rebuild them, and the kernel must
 * answer (KCCB FREELISTS_RECONSTRUCTION_UPDATE) before geometry and 3D run
 * again. An all-zero geometry job on an HWRT dataset with growable free lists
 * faults with its free lists loaded. Afterwards the same free lists must work
 * in a new dataset, and a clean replay (--rec) must match. On the clean-room
 * firmware the firmware trace is read to tell whether the request was sent
 * (the kernel logs nothing for it).
 *
 * FWCCB GPU_RESTART (the firmware asking for a full restart) needs a firmware
 * that gives up on a recovery: not reachable with all-zero jobs.
 */
enum result t_hwr_recon(struct dev *d, const struct opts *o, struct report *r)
{
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 2 * 1000000000ull;
	static struct null_env n;
	char trace_old[32] = "", tpath[96];
	bool traced = false, seen = false;
	int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	if (fw_identify(nullptr, 0) == FW_CLEAN)
		traced = fw_trace_mask_set(0x80007ffeul, trace_old, sizeof(trace_old)) == 0;
	/* growable local free list: starts at the minimum */
	memset(&n, 0, sizeof(n));
	n.render = true;
	SETUP(rt_env_init(d, fd, &n.rt, (uint32_t)((d->rt.free_list_min_pages + 3) & ~3ull)));
	n.vm = n.rt.vm;
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;

	rt_args(&n.rt, &a);
	SETUP(hwrt_create(fd, &a));
	n.hwrt = a.handle;
	SETUP(ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_RENDER, 0, n.vm, &n.rc));
	SETUP(ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, n.vm, &n.cc));
	SETUP(ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_TRANSFER_FRAG, 0, n.vm, &n.tc));
	SETUP(streams_probe(d, fd, n.cc, n.tc, n.rc, (struct drm_pvr_hwrt_data_ref){ .set_handle = n.hwrt },
			    &n.s));
	for (uint32_t type = DRM_PVR_JOB_TYPE_GEOMETRY; type <= DRM_PVR_JOB_TYPE_FRAGMENT; type++) {
		uint32_t so;

		SETUP(syncobj_create(fd, false, &so));
		const struct drm_pvr_sync_op op = { .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };

		/* the geometry job may have cost the context (driver 1.2) */
		EXPECT_OK(r, null_submit_renew(d, fd, &n, type, &op, 1));
		EXPECT(r, syncobj_wait(fd, so, to) == 0, "the all-zero %s job did not end", job_type_name(type));
		syncobj_destroy(fd, so);
	}
	if (traced) {
		snprintf(tpath, sizeof(tpath), "/tmp/lfwt-recon-trace-%d.txt", (int)getpid());
		if (fw_trace_copy(tpath) == 0) {
			seen = trace_mentions(tpath, "reconstruct", "freelist recon");
			unlink(tpath);
		}
		fw_trace_mask_restore(trace_old);
	}
	/* the reconstructed free lists in a new dataset */
	struct drm_pvr_ioctl_create_hwrt_dataset_args a2;

	rt_args(&n.rt, &a2);
	if (EXPECT_OK(r, hwrt_create(fd, &a2)) == 0)
		EXPECT_OK(r, hwrt_destroy(fd, a2.handle));
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "all-zero geometry and fragment jobs on growable free lists; "
		 "reconstruction request in the firmware trace: %s",
		 !traced ? "not readable (proprietary firmware or no debugfs)" : seen ? "yes" : "not found");
	dev_health(d, o, r, "a recovery with free lists loaded");
	return R_PASS;
}

/* ------------------------------------------------------------ 3.6 */
/* A child replaying --rec in a loop, waits skipped, until killed. */
static pid_t background(struct dev *d, const struct opts *o, int32_t prio)
{
	fflush(nullptr);
	pid_t pid = fork();

	if (pid == 0) {
		struct replay_opts ro = { .timeout_s = o->timeout_s, .verbose = -1, .prio_override = prio,
					  .no_wait = true, .no_compare = true };

		for (;;) {
			struct replay_stats st = { 0 };

			replay_file(d->path, o->rec, &ro, &st);
		}
	}
	return pid;
}

static double foreground(struct dev *d, const struct opts *o, struct report *r, int32_t prio,
			 const char *what)
{
	struct replay_opts ro = { .timeout_s = o->timeout_s, .verbose = o->verbose, .prio_override = prio,
				  .mask = replay_default_mask(o->rec) };
	struct replay_stats st = { 0 };
	enum result res;

	/*
	 * The background unmaps memory that its jobs still use, since it skips the
	 * waits. The reset after such a page fault can take a job of this replay
	 * too, which is then told (EIO): start again.
	 */
	for (uint32_t i = 0; i < 20; i++) {
		st = (struct replay_stats){ 0 };
		res = replay_file(d->path, o->rec, &ro, &st);
		if (res != R_JOBERR)
			break;
	}
	EXPECT(r, res == R_PASS, "%s: %s", what, result_name(res));
	return st.lat_waits ? (double)st.lat_ns / (double)st.lat_waits / 1e6 : 0;
}

/*
 * Priorities with latency (3.6): the mean wait latency of a replay of --rec
 *   alone; at HIGH beside a LOW background load; at LOW beside a HIGH load.
 * The background replays the same recording with its waits skipped, in a
 * loop. Every foreground replay must match. Priorities are not a contract,
 * so the latencies are reported, and only a HIGH replay slower than twice the
 * LOW one fails.
 */
enum result t_prio_latency(struct dev *d, const struct opts *o, struct report *r)
{
	const double alone = foreground(d, o, r, INT32_MIN, "replay alone");
	pid_t bg = background(d, o, DRM_PVR_CTX_PRIORITY_LOW);

	usleep(100 * 1000);
	const double high = foreground(d, o, r, DRM_PVR_CTX_PRIORITY_HIGH, "HIGH replay beside a LOW load");

	kill(bg, SIGKILL);
	waitpid(bg, nullptr, 0);
	bg = background(d, o, DRM_PVR_CTX_PRIORITY_HIGH);
	usleep(100 * 1000);
	const double low = foreground(d, o, r, DRM_PVR_CTX_PRIORITY_LOW, "LOW replay beside a HIGH load");

	kill(bg, SIGKILL);
	waitpid(bg, nullptr, 0);
	if (high > 0 && low > 0)
		EXPECT(r, high <= 2 * low, "the HIGH replay (%.3f ms per wait) is more than twice as slow as the "
		       "LOW one (%.3f ms)", high, low);
	snprintf(r->detail, sizeof(r->detail), "mean wait latency: alone %.3f ms, HIGH under load %.3f ms, "
		 "LOW under load %.3f ms", alone, high, low);
	dev_health(d, o, r, "priority load");
	return R_PASS;
}
