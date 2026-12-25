// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * More firmware paths through the UAPI alone, with all-zero jobs (stream.h): many
 * contexts with a job each, deep queues on one render target, what the kernel reports
 * about a lost context, and job timestamps. Every job here may fault the GPU: group
 * hwr, never in `all`.
 */
#include "lfwt.h"
#include "stream.h"
#include "uapi_vk1.4.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t to_ns(const struct opts *o)
{
	return (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
}

/* ------------------------------------------------------------ many contexts */
/*
 * -n contexts (default 80) of alternating priorities in 10 VMs, all alive, each with
 * one all-zero compute job: more firmware contexts than a small table holds and more
 * address spaces than MMU slots. A last job waits for all of them, so its fence
 * command has to be split. Every job must end.
 */
enum result t_ctx_table(struct dev *d, const struct opts *o, struct report *r)
{
	constexpr uint32_t VMS = 10;
	const uint32_t n = OPT(o->iters, 80u);
	static struct null_env e;
	uint32_t vm[VMS], made = 0, sent = 0, stuck = 0, first = 0, last;
	uint32_t *ctx = calloc(n, sizeof(*ctx)), *so = calloc(n, sizeof(*so));
	struct drm_pvr_sync_op *ops = calloc(n + 1, sizeof(*ops));
	const int fd = dev_fd(d);

	SETUP(!ctx || !so || !ops ? -ENOMEM : fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &e, false));
	for (uint32_t i = 0; i < VMS; i++)
		SETUP(vm_create(fd, &vm[i]));
	for (; made < n; made++) {
		SETUP(syncobj_create(fd, false, &so[made]));
		if (EXPECT_OK(r, ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE,
						 made % 2 ? DRM_PVR_CTX_PRIORITY_LOW :
							    DRM_PVR_CTX_PRIORITY_NORMAL,
						 vm[made % VMS], &ctx[made])))
			break;
	}
	const uint32_t own = e.cc;

	for (; sent < made; sent++) {
		e.cc = ctx[sent];
		if (EXPECT_OK(r, null_submit(d, fd, &e, DRM_PVR_JOB_TYPE_COMPUTE, so[sent])))
			break;
		ops[sent] = (struct drm_pvr_sync_op){ .handle = so[sent], .flags = DRM_PVR_SYNC_OP_FLAG_WAIT };
	}
	e.cc = own;
	SETUP(syncobj_create(fd, false, &last));
	ops[sent] = (struct drm_pvr_sync_op){ .handle = last, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };
	EXPECT_OK(r, null_submit_ops(d, fd, &e, DRM_PVR_JOB_TYPE_COMPUTE, ops, sent + 1));
	EXPECT(r, syncobj_wait(fd, last, 4 * to_ns(o)) == 0, "the job that waits for all the others did not end");
	for (uint32_t i = 0; i < sent; i++)
		if (syncobj_wait(fd, so[i], stuck ? 1000000 : to_ns(o)) != 0) {
			first = stuck++ ? first : i + 1;
		}
	EXPECT(r, stuck == 0, "%u of %u jobs did not end, the first of context %u", stuck, sent, first);
	for (uint32_t i = 0; i < made; i++)
		EXPECT_OK(r, ctx_destroy(fd, ctx[i]));
	null_fini(fd, &e);
	close(fd);
	free(ctx);
	free(so);
	free(ops);
	snprintf(r->detail, sizeof(r->detail), "%u contexts in %u VMs with an all-zero job each, %u stuck", sent,
		 VMS, stuck);
	dev_health(d, o, r, "many contexts with jobs");
	return R_PASS;
}

/* ------------------------------------------------------------ deep queues on one render target */
/*
 * 12 geometry and 12 fragment jobs on one HWRT dataset, all queued in the firmware
 * behind a fence: the first waits for an all-zero transfer job, which runs until the
 * lockup detection (about 30 s). The dataset and the free lists are destroyed at once,
 * while the jobs that use them wait. Every job must end, and the kernel must find the
 * dataset idle when the last one is done (it logs a WARNING otherwise).
 */
enum result t_queue_deep(struct dev *d, const struct opts *o, struct report *r)
{
	constexpr uint32_t PAIRS = 12;
	const uint64_t to = 5 * to_ns(o);
	static struct null_env n;
	uint32_t gate, so[2 * PAIRS], sent = 0, stuck = 0;
	const int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &n, true));
	SETUP(syncobj_create(fd, false, &gate));
	const uint64_t t0 = now_ns();

	EXPECT_OK(r, null_submit(d, fd, &n, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, gate));
	for (; sent < 2 * PAIRS; sent++) {
		SETUP(syncobj_create(fd, false, &so[sent]));
		struct drm_pvr_sync_op ops[2] = {
			{ .handle = so[sent], .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL },
			{ .handle = sent ? so[sent - 1] : gate, .flags = DRM_PVR_SYNC_OP_FLAG_WAIT },
		};

		/* when the first job already failed, so may have an earlier one of these */
		if (EXPECT_OK(r, null_submit_renew(d, fd, &n, sent % 2 ? DRM_PVR_JOB_TYPE_FRAGMENT :
									DRM_PVR_JOB_TYPE_GEOMETRY, ops, 2)))
			break;
	}
	const bool early = syncobj_status(fd, gate) != 0;

	EXPECT_OK(r, hwrt_destroy(fd, n.hwrt));
	n.hwrt = 0;
	for (uint32_t i = 0; i < 2; i++) {
		EXPECT_OK(r, freelist_destroy(fd, n.rt.fl[i]));
		n.rt.fl[i] = 0;
	}
	for (uint32_t i = 0; i < sent; i++)
		stuck += syncobj_wait(fd, so[i], stuck ? 1000000 : to) != 0;
	EXPECT(r, stuck == 0, "%u of %u queued jobs did not end", stuck, sent);
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%u jobs on one dataset, ended in %.1f s%s", sent,
		 (double)(now_ns() - t0) / 1e9, early ? "; NOT queued: the first job ended at once" : "");
	dev_health(d, o, r, "deep queues");
	return R_PASS;
}

/* ------------------------------------------------------------ lost contexts */
/*
 * What the firmware's reset notification says (needs the driver patch 01-context-state).
 * After an all-zero job of each type: a job that failed must leave its context lost and
 * refusing jobs; a job that did not, usable. A context that never had a job must not be
 * lost, and a fault address may only come with the page-fault flag.
 */
enum result t_ctx_lost(struct dev *d, const struct opts *o, struct report *r)
{
	static struct null_env n;
	uint32_t lost = 0, faults = 0, by;
	const int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	SETUP(null_init(d, fd, &n, true));
	struct ctx_state_args s = { .handle = n.cc };

	if (xioctl(fd, IOCTL_GET_CONTEXT_STATE, &s)) {
		null_fini(fd, &n);
		close(fd);
		snprintf(r->detail, sizeof(r->detail), "the driver has no GET_CONTEXT_STATE (1.2)");
		return R_SKIP;
	}
	EXPECT(r, s.flags == 0 && s.fault_address == 0, "a new context: flags 0x%x", s.flags);
	SETUP(ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, n.vm, &by));
	/* the fragment job shares the context of the geometry job: not run */
	static const uint32_t types[] = { DRM_PVR_JOB_TYPE_COMPUTE, DRM_PVR_JOB_TYPE_GEOMETRY,
					  DRM_PVR_JOB_TYPE_TRANSFER_FRAG };

	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		const char *what = job_type_name(types[i]);
		uint32_t so;

		SETUP(syncobj_create(fd, false, &so));
		if (EXPECT_OK(r, null_submit(d, fd, &n, types[i], so)))
			continue;
		EXPECT(r, syncobj_wait(fd, so, 3 * to_ns(o)) == 0, "the all-zero %s job did not end", what);
		const bool failed = syncobj_status(fd, so) < 0;

		s = (struct ctx_state_args){ .handle = types[i] == DRM_PVR_JOB_TYPE_COMPUTE  ? n.cc :
						       types[i] == DRM_PVR_JOB_TYPE_GEOMETRY ? n.rc : n.tc };
		if (EXPECT_OK(r, xioctl(fd, IOCTL_GET_CONTEXT_STATE, &s)))
			continue;
		EXPECT(r, failed == !!(s.flags & STATE_LOST), "%s: the job %s, but the context is%s lost", what,
		       failed ? "failed" : "did not fail", s.flags & STATE_LOST ? "" : " not");
		EXPECT(r, !(s.flags & (STATE_GUILTY | STATE_PAGE_FAULT)) || (s.flags & STATE_LOST),
		       "%s: flags 0x%x without LOST", what, s.flags);
		EXPECT(r, !failed || (s.flags & STATE_GUILTY), "%s: the only job there, and not guilty", what);
		EXPECT(r, !s.fault_address || (s.flags & STATE_PAGE_FAULT),
		       "%s: a fault address without a page fault", what);
		lost += !!(s.flags & STATE_LOST);
		faults += !!(s.flags & STATE_PAGE_FAULT);
		if (s.flags & STATE_LOST)
			EXPECT_ERR(r, null_submit(d, fd, &n, types[i], 0), EIO);
		s = (struct ctx_state_args){ .handle = by };
		EXPECT_OK(r, xioctl(fd, IOCTL_GET_CONTEXT_STATE, &s));
		EXPECT(r, s.flags == 0, "a context without jobs after the %s job: flags 0x%x", what, s.flags);
		syncobj_destroy(fd, so);
	}
	s = (struct ctx_state_args){ .handle = 0xdead };
	EXPECT_ERR(r, xioctl(fd, IOCTL_GET_CONTEXT_STATE, &s), EINVAL);
	EXPECT_OK(r, ctx_destroy(fd, by));
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "3 guilty jobs: %u contexts lost, %u with a page fault", lost,
		 faults);
	dev_health(d, o, r, "lost contexts");
	return R_PASS;
}

/* ------------------------------------------------------------ job timestamps */
static uint64_t raw_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC_RAW, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* One all-zero compute job on a context of its own, with a timestamp; waited for. */
static int ts_job(struct dev *d, int fd, struct null_env *n, uint64_t addr, uint64_t timeout_ns)
{
	const uint32_t len = n->s.len[DRM_PVR_JOB_TYPE_COMPUTE];
	uint32_t so, ctx;
	int e;

	if ((e = ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, n->vm, &ctx)))
		return e;
	if ((e = syncobj_create(fd, false, &so))) {
		ctx_destroy(fd, ctx);
		return e;
	}
	stream_fill_zero(d, DRM_PVR_JOB_TYPE_COMPUTE, len, n->buf, sizeof(n->buf));
	const struct drm_pvr_sync_op op = { .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };
	struct job_ts j = {
		.job = {
			.type = DRM_PVR_JOB_TYPE_COMPUTE,
			.context_handle = ctx,
			.cmd_stream = (uint64_t)(uintptr_t)n->buf,
			.cmd_stream_len = stream_size(d, DRM_PVR_JOB_TYPE_COMPUTE, len),
			.sync_ops = DRM_PVR_OBJ_ARRAY(1, &op),
		},
		.timestamp_addr = addr,
	};
	struct drm_pvr_ioctl_submit_jobs_args a = { .jobs = { .stride = sizeof(j), .count = 1,
							      .array = (uint64_t)(uintptr_t)&j } };

	e = xioctl(fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &a);
	if (!e)
		e = syncobj_wait(fd, so, timeout_ns);
	syncobj_destroy(fd, so);
	ctx_destroy(fd, ctx);
	return e;
}

/*
 * The firmware walks the page tables itself to write the time a job ended (needs the
 * driver patch 03-job-timestamp and a firmware that offers it). Written: at the first
 * and last place of a page and of the buffer, between the times read on the CPU before
 * and after, growing from job to job, also across a runtime suspend, which restarts the
 * GPU's timer. The job must also end when the address cannot be written: where nothing
 * is mapped, where a map was removed (its old memory must not change), and in memory
 * that only the parameter manager may write (which the CPU cannot read back: only the
 * end of the job is checked there).
 */
enum result t_job_timestamp(struct dev *d, const struct opts *o, struct report *r)
{
	constexpr uint64_t SZ = 3 << 20;        /* more than one page table */
	constexpr int64_t SLACK = 1000000;      /* the two clocks, in ns */
	struct drm_pvr_dev_query_fw_info fi = { 0 };
	uint32_t sz = sizeof(fi), written = 0;
	static struct null_env n;
	struct bo b, gone, pm;
	uint64_t prev = 0;
	char ctl[32];
	const int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	if (pvr_query(fd, DRM_PVR_DEV_QUERY_FW_INFO_GET, &fi, &sz) || !(fi._padding_4 & FW_INFO_TIMESTAMPS)) {
		close(fd);
		snprintf(r->detail, sizeof(r->detail), "the driver or the firmware has no job timestamps (1.2)");
		return R_SKIP;
	}
	SETUP(null_init(d, fd, &n, false));
	SETUP(bo_new(d, fd, n.vm, DRM_PVR_HEAP_GENERAL, SZ, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &b));
	SETUP(bo_new(d, fd, n.vm, DRM_PVR_HEAP_GENERAL, 4096, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &gone));
	SETUP(bo_new(d, fd, n.vm, DRM_PVR_HEAP_GENERAL, 65536, DRM_PVR_BO_PM_FW_PROTECT, &pm));
	memset(b.map, 0xa5, SZ);
	memset(gone.map, 0xa5, 4096);

	const uint64_t at[] = { 0, 4096 - 16, 4096, 65536 - 16, 65536, 2 << 20, SZ - 16, 16 };
	const size_t count = sizeof(at) / sizeof(at[0]);
	const bool can_suspend = !dev_power_read(d->path, "control", ctl, sizeof(ctl)) &&
				 !strncmp(ctl, "auto", 4);
	bool suspended = false;

	for (size_t i = 0; i < count; i++) {
		const volatile struct job_timestamp *t = (void *)((uint8_t *)b.map + at[i]);

		if (i == count - 1 && can_suspend)
			suspended = !wait_runtime_status(d->path, "suspended",
							 autosuspend_delay_ms(d->path) + 3000);
		const uint64_t t0 = raw_ns();

		if (EXPECT_OK(r, ts_job(d, fd, &n, b.va + at[i], 3 * to_ns(o))))
			continue;
		const uint64_t t1 = raw_ns(), ended = t->time_ns;

		if (!EXPECT(r, t->available == 1, "offset 0x%llx: available is 0x%x",
			    (unsigned long long)at[i], t->available))
			continue;
		written++;
		EXPECT(r, t->padding == 0, "offset 0x%llx: the padding is 0x%x", (unsigned long long)at[i],
		       t->padding);
		EXPECT(r, (int64_t)(ended - t0) >= -SLACK && (int64_t)(t1 - ended) >= -SLACK,
		       "offset 0x%llx: %.3f ms after the submission, the wait ended after %.3f ms",
		       (unsigned long long)at[i], (double)(int64_t)(ended - t0) / 1e6, (double)(t1 - t0) / 1e6);
		EXPECT(r, ended > prev, "offset 0x%llx: not after the previous job", (unsigned long long)at[i]);
		prev = ended;
	}
	/* nothing else was written */
	uint64_t stray = 0;

	for (uint64_t i = 0; i < SZ; i++) {
		bool mine = false;

		for (size_t k = 0; k < count; k++)
			mine |= i >= at[k] && i < at[k] + 16;
		stray += !mine && ((const volatile uint8_t *)b.map)[i] != 0xa5;
	}
	EXPECT(r, stray == 0, "%llu bytes written beside the timestamps", (unsigned long long)stray);

	/* where the GPU cannot write: the job ends all the same */
	EXPECT_OK(r, vm_unmap(fd, n.vm, gone.va, 4096));
	EXPECT_OK(r, ts_job(d, fd, &n, gone.va, 3 * to_ns(o)));
	EXPECT(r, *(volatile uint32_t *)gone.map == 0xa5a5a5a5u, "a timestamp written through a removed map");
	EXPECT_OK(r, vm_map(fd, n.vm, gone.va, gone.handle, 0, 4096));
	EXPECT_OK(r, ts_job(d, fd, &n, pm.va, 3 * to_ns(o)));
	EXPECT_OK(r, ts_job(d, fd, &n, d->heaps[DRM_PVR_HEAP_GENERAL].base +
				       d->heaps[DRM_PVR_HEAP_GENERAL].size - 4096, 3 * to_ns(o)));
	/* refused by the kernel */
	EXPECT_ERR(r, ts_job(d, fd, &n, b.va + 8, to_ns(o)), EINVAL);
	EXPECT_ERR(r, ts_job(d, fd, &n, 1ull << 40, to_ns(o)), EINVAL);
	bo_free(fd, &b);
	bo_free(fd, &gone);
	bo_free(fd, &pm);
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%u of %zu timestamps written, %s a runtime suspend", written,
		 count, suspended ? "also after" : "NOT tested across");
	dev_health(d, o, r, "job timestamps");
	return R_PASS;
}
