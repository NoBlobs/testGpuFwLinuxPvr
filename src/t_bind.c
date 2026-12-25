// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * DRM_IOCTL_PVR_VM_BIND: map and unmap operations that the kernel executes
 * between the sync objects they wait for and those they signal. What an address maps is
 * read with the timestamp of an all-zero compute job, which the firmware writes through
 * the page tables: the buffer object that changed is the one that was mapped then.
 */
#include "lfwt.h"
#include "stream.h"
#include "uapi_vk1.4.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <drm/drm.h>

static constexpr uint64_t PG = 4096;

static uint64_t to_ns(const struct opts *o)
{
	return (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
}

/* The version of the driver doesn't tell: a call that does nothing only succeeds if the ioctl is there. */
static bool has_vm_bind(int fd)
{
	struct drm_pvr_ioctl_create_vm_context_args vm = { 0 };
	struct vm_bind_args a = { 0 };
	bool has;

	if (xioctl(fd, DRM_IOCTL_PVR_CREATE_VM_CONTEXT, &vm))
		return false;
	a.vm_context_handle = vm.handle;
	has = !xioctl(fd, IOCTL_VM_BIND, &a);
	xioctl(fd, DRM_IOCTL_PVR_DESTROY_VM_CONTEXT,
	       &(struct drm_pvr_ioctl_destroy_vm_context_args){ .handle = vm.handle });
	return has;
}

static bool has_timestamps(int fd)
{
	struct drm_pvr_dev_query_fw_info fi = { 0 };
	uint32_t sz = sizeof(fi);

	return !pvr_query(fd, DRM_PVR_DEV_QUERY_FW_INFO_GET, &fi, &sz) && (fi._padding_4 & FW_INFO_TIMESTAMPS);
}

static struct drm_pvr_sync_op wait_op(uint32_t so)
{
	return (struct drm_pvr_sync_op){ .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_WAIT };
}

static struct drm_pvr_sync_op signal_op(uint32_t so)
{
	return (struct drm_pvr_sync_op){ .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };
}

static struct vm_bind_op map_op(uint64_t va, uint32_t bo, uint64_t offset, uint64_t size)
{
	return (struct vm_bind_op){ .type = BIND_MAP, .device_addr = va, .size = size, .handle = bo,
				    .offset = offset };
}

static struct vm_bind_op unmap_op(uint64_t va, uint64_t size)
{
	return (struct vm_bind_op){ .type = BIND_UNMAP, .device_addr = va, .size = size };
}

static int bind_ops(int fd, uint32_t vm, const struct vm_bind_op *ops, uint32_t n,
		    const struct drm_pvr_sync_op *syncs, uint32_t ns)
{
	struct vm_bind_args a = {
		.vm_context_handle = vm,
		.ops = DRM_PVR_OBJ_ARRAY(n, ops),
		.sync_ops = DRM_PVR_OBJ_ARRAY(ns, syncs),
	};

	return xioctl(fd, IOCTL_VM_BIND, &a);
}

/* One operation; waits for `in` and signals `out` (0: none). */
static int bind1(int fd, uint32_t vm, struct vm_bind_op op, uint32_t in, uint32_t out)
{
	struct drm_pvr_sync_op s[2];
	uint32_t n = 0;

	if (in)
		s[n++] = wait_op(in);
	if (out)
		s[n++] = signal_op(out);
	return bind_ops(fd, vm, &op, 1, s, n);
}

/* The same, waited for on the CPU. */
static int bind_sync(int fd, uint32_t vm, const struct vm_bind_op *ops, uint32_t n, uint64_t timeout_ns)
{
	struct drm_pvr_sync_op s;
	uint32_t so;
	int e;

	if ((e = syncobj_create(fd, false, &so)))
		return e;
	s = signal_op(so);
	e = bind_ops(fd, vm, ops, n, &s, 1);
	if (!e)
		e = syncobj_wait(fd, so, timeout_ns);
	if (!e) {
		e = syncobj_status(fd, so);
		e = e < 0 ? e : 0;
	}
	syncobj_destroy(fd, so);
	return e;
}

/* An all-zero compute job on `ctx` whose end is written to `addr`. */
static int ts_job(struct dev *d, int fd, struct null_env *n, uint32_t ctx, uint64_t addr, uint32_t in,
		  uint32_t out)
{
	const uint32_t len = n->s.len[DRM_PVR_JOB_TYPE_COMPUTE];
	struct drm_pvr_sync_op s[2];
	uint32_t ns = 0;

	if (in)
		s[ns++] = wait_op(in);
	if (out)
		s[ns++] = signal_op(out);
	stream_fill_zero(d, DRM_PVR_JOB_TYPE_COMPUTE, len, n->buf, sizeof(n->buf));
	struct job_ts j = {
		.job = {
			.type = DRM_PVR_JOB_TYPE_COMPUTE,
			.context_handle = ctx,
			.cmd_stream = (uint64_t)(uintptr_t)n->buf,
			.cmd_stream_len = stream_size(d, DRM_PVR_JOB_TYPE_COMPUTE, len),
			.sync_ops = DRM_PVR_OBJ_ARRAY(ns, s),
		},
		.timestamp_addr = addr,
	};
	struct drm_pvr_ioctl_submit_jobs_args a = { .jobs = { .stride = sizeof(j), .count = 1,
							      .array = (uint64_t)(uintptr_t)&j } };

	return xioctl(fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &a);
}

/* ts_job, waited for: 1 if `at` (CPU address) was written, 0 if not, or an error. */
static int probe(struct dev *d, int fd, struct null_env *n, uint64_t addr, void *at, uint64_t timeout_ns)
{
	volatile struct job_timestamp *t = at;
	uint32_t so, ctx;
	int e;

	t->available = 0;
	atomic_thread_fence(memory_order_seq_cst);
	if ((e = ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, n->vm, &ctx)))
		return e;
	if (!(e = syncobj_create(fd, false, &so))) {
		e = ts_job(d, fd, n, ctx, addr, 0, so);
		if (!e)
			e = syncobj_wait(fd, so, timeout_ns);
		syncobj_destroy(fd, so);
	}
	ctx_destroy(fd, ctx);
	return e ? e : t->available == 1;
}

/* ------------------------------------------------------------ arguments, contents and order */
enum result t_vm_bind(struct dev *d, const struct opts *o, struct report *r)
{
	constexpr uint32_t PAGES = 8;
	constexpr uint32_t MANY = 1000;
	const uint32_t chain = OPT(o->iters, 100u);
	const uint64_t to = to_ns(o);
	static struct null_env n;
	struct bo a, b;
	uint32_t so, zero;
	const int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	if (!has_vm_bind(fd)) {
		close(fd);
		snprintf(r->detail, sizeof(r->detail), "the driver has no VM_BIND");
		return R_SKIP;
	}
	const bool ts = has_timestamps(fd);

	SETUP(null_init(d, fd, &n, false));
	SETUP(bo_new(d, fd, n.vm, DRM_PVR_HEAP_GENERAL, PAGES * PG, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &a));
	SETUP(bo_new(d, fd, n.vm, DRM_PVR_HEAP_GENERAL, PAGES * PG, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &b));
	SETUP(syncobj_create(fd, false, &so));
	const uint64_t va = va_alloc(d, DRM_PVR_HEAP_GENERAL, 8 << 20);
	const uint64_t len = PAGES * PG;
	const struct drm_pvr_heap *h = &d->heaps[DRM_PVR_HEAP_GENERAL];

	SETUP(va ? 0 : -ENOMEM);

	/* refused, each behind a good first operation, which must not happen either */
	const struct {
		const char *what;
		struct vm_bind_op op;
		int err;
	} bad[] = {
		{ "an unknown type", { .type = 2, .device_addr = va, .size = PG }, EINVAL },
		{ "flags", { .type = BIND_MAP, .flags = 1, .device_addr = va, .size = PG, .handle = a.handle }, EINVAL },
		{ "padding", { .type = BIND_MAP, .device_addr = va, .size = PG, .handle = a.handle, ._padding_1c = 1 }, EINVAL },
		{ "no object", map_op(va, 0xdead, 0, PG), ENOENT },
		{ "an unaligned address", map_op(va + 16, a.handle, 0, PG), EINVAL },
		{ "an unaligned size", map_op(va, a.handle, 0, PG + 16), EINVAL },
		{ "an unaligned offset", map_op(va, a.handle, 16, PG), EINVAL },
		{ "a size of zero", map_op(va, a.handle, 0, 0), EINVAL },
		{ "more than the object", map_op(va, a.handle, PG, len), EINVAL },
		{ "an offset that overflows", map_op(va, a.handle, ~(PG - 1), 2 * PG), EINVAL },
		{ "an address outside the heaps", map_op(PG, a.handle, 0, PG), EINVAL },
		{ "the end of a heap", map_op(h->base + h->size - PG, a.handle, 0, 2 * PG), EINVAL },
		{ "an unmap with an object", { .type = BIND_UNMAP, .device_addr = va, .size = PG, .handle = a.handle }, EINVAL },
		{ "an unmap with an offset", { .type = BIND_UNMAP, .device_addr = va, .size = PG, .offset = PG }, EINVAL },
		{ "an unmap of nothing", unmap_op(va, 0), EINVAL },
		{ "an unmap outside the heaps", unmap_op(PG, PG), EINVAL },
	};
	const struct drm_pvr_sync_op out = signal_op(so);

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		const struct vm_bind_op ops[2] = { map_op(va, a.handle, 0, len), bad[i].op };
		const int e = bind_ops(fd, n.vm, ops, 2, &out, 1);

		EXPECT(r, e == -bad[i].err, "%s: got %s, expected %s", bad[i].what, errname(e),
		       errname(-bad[i].err));
		EXPECT_ERR(r, vm_unmap(fd, n.vm, va, len), ENOENT);
	}
	EXPECT(r, syncobj_wait(fd, so, 0) != 0, "a refused call has signalled its syncobj");

	const struct vm_bind_op one = map_op(va, a.handle, 0, len);
	struct vm_bind_args g = { .vm_context_handle = n.vm, .ops = DRM_PVR_OBJ_ARRAY(1, &one), .sync_ops = NO_SYNC_OPS };

	g.flags = 1;
	EXPECT_ERR(r, xioctl(fd, IOCTL_VM_BIND, &g), EINVAL);
	g.flags = 0;
	g.vm_context_handle = 0xdead;
	EXPECT_ERR(r, xioctl(fd, IOCTL_VM_BIND, &g), EINVAL);
	g.vm_context_handle = n.vm;
	g.ops.array = 16;
	EXPECT_ERR(r, xioctl(fd, IOCTL_VM_BIND, &g), EFAULT);
	g.ops.array = (uint64_t)(uintptr_t)&one;
	g.ops.stride = 8;
	EXPECT_ERR(r, xioctl(fd, IOCTL_VM_BIND, &g), EINVAL);
	const struct drm_pvr_sync_op bad_sync[] = {
		signal_op(0xdead), wait_op(0xdead), wait_op(so),        /* so has no fence */
		{ .handle = so, .flags = 1u << 30 },
	};
	for (size_t i = 0; i < sizeof(bad_sync) / sizeof(bad_sync[0]); i++)
		EXPECT_FAIL(r, bind_ops(fd, n.vm, &one, 1, &bad_sync[i], 1));
	EXPECT_ERR(r, vm_unmap(fd, n.vm, va, len), ENOENT);

	/* only sync objects */
	EXPECT_OK(r, bind_ops(fd, n.vm, nullptr, 0, &out, 1));
	EXPECT_OK(r, syncobj_wait(fd, so, to));

	/* map, map over it, and holes: what each page maps */
	const struct {
		struct vm_bind_op ops[3];
		uint32_t n;
		char want[PAGES + 1];   /* a, b: this page of a or b; -: nothing */
	} steps[] = {
		{ { map_op(va, a.handle, 0, len) }, 1, "aaaaaaaa" },
		{ { map_op(va + 2 * PG, b.handle, 2 * PG, 3 * PG) }, 1, "aabbbaaa" },
		{ { unmap_op(va + 3 * PG, PG) }, 1, "aab-baaa" },
		{ { unmap_op(va + PG, 4 * PG), map_op(va + 2 * PG, a.handle, 2 * PG, PG) }, 2, "a-a--aaa" },
		{ { map_op(va, b.handle, 0, len), unmap_op(va, 2 * PG), unmap_op(va + 7 * PG, PG) }, 3, "--bbbbb-" },
		{ { unmap_op(va, len), unmap_op(va, len) }, 2, "--------" },
	};
	uint32_t seen = 0;

	for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		EXPECT_OK(r, bind_sync(fd, n.vm, steps[i].ops, steps[i].n, to));
		for (uint32_t p = 0; ts && p < PAGES; p++) {
			struct job_timestamp *ta = (void *)((uint8_t *)a.map + p * PG),
					     *tb = (void *)((uint8_t *)b.map + p * PG);

			ta->available = tb->available = 0;
			const int e = probe(d, fd, &n, va + p * PG, ta, to);
			const char got = ta->available ? 'a' : tb->available ? 'b' : '-';

			EXPECT(r, e >= 0 && got == steps[i].want[p], "step %zu, page %u: maps %c, expected %c (%s)",
			       i, p, got, steps[i].want[p], errname(e < 0 ? e : 0));
			seen++;
		}
	}
	/* nothing is left */
	EXPECT_ERR(r, vm_unmap(fd, n.vm, va, len), ENOENT);

	/* the handle may be closed while the map is queued */
	SETUP(bo_create(fd, len, 0, &zero));
	EXPECT_OK(r, bind1(fd, n.vm, map_op(va, zero, 0, len), 0, so));
	EXPECT_OK(r, gem_close(fd, zero));
	EXPECT_OK(r, syncobj_wait(fd, so, to));
	EXPECT_OK(r, vm_unmap(fd, n.vm, va, len));

	/* many operations in one call, over four page tables */
	struct vm_bind_op *ops = calloc(MANY, sizeof(*ops));

	SETUP(ops ? 0 : -ENOMEM);
	for (uint32_t i = 0; i < MANY; i++)
		ops[i] = map_op(va + 2 * i * PG, a.handle, (i % PAGES) * PG, PG);
	EXPECT_OK(r, bind_sync(fd, n.vm, ops, MANY, to));
	for (uint32_t i = 0; i < MANY; i += 333)
		EXPECT_OK(r, vm_unmap(fd, n.vm, va + 2 * i * PG, PG));
	ops[0] = unmap_op(va, 8 << 20);
	EXPECT_OK(r, bind_sync(fd, n.vm, ops, 1, to));
	EXPECT_ERR(r, vm_unmap(fd, n.vm, va + 2 * PG, PG), ENOENT);
	free(ops);

	/*
	 * bind, job, bind, job... each waits for the one before, none is waited for by the
	 * CPU. The binds alternate between a and b, and job i writes to slot i. An all-zero
	 * job may fault and lose its context, so each has its own.
	 */
	uint32_t *cs = calloc(2 * chain, sizeof(*cs)), *ctx = calloc(chain, sizeof(*ctx)), wrong = 0, sent = 0;

	SETUP(cs && ctx && chain * 16 <= len ? 0 : -ENOMEM);
	for (uint32_t i = 0; ts && i < chain; i++)
		SETUP(ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, n.vm, &ctx[i]));
	memset(a.map, 0, len);
	memset(b.map, 0, len);
	for (; ts && sent < chain; sent++) {
		const uint32_t i = sent;

		SETUP(syncobj_create(fd, false, &cs[2 * i]));
		SETUP(syncobj_create(fd, false, &cs[2 * i + 1]));
		if (EXPECT_OK(r, bind1(fd, n.vm, map_op(va, i % 2 ? b.handle : a.handle, 0, len),
				       i ? cs[2 * i - 1] : 0, cs[2 * i])) ||
		    EXPECT_OK(r, ts_job(d, fd, &n, ctx[i], va + 16 * i, cs[2 * i], cs[2 * i + 1])))
			break;
	}
	if (sent) {
		EXPECT(r, syncobj_wait(fd, cs[2 * sent - 1], to) == 0, "the chain did not end");
		for (uint32_t i = 0; i < sent; i++) {
			const struct job_timestamp *ta = (const struct job_timestamp *)a.map + i,
						   *tb = (const struct job_timestamp *)b.map + i;

			wrong += (ta->available == 1) != (i % 2 == 0) || (tb->available == 1) != (i % 2 == 1);
		}
		EXPECT(r, wrong == 0, "%u of %u jobs of the chain wrote through another map", wrong, sent);
	}
	for (uint32_t i = 0; i < 2 * chain; i++)
		if (cs[i])
			syncobj_destroy(fd, cs[i]);
	for (uint32_t i = 0; ts && i < chain; i++)
		ctx_destroy(fd, ctx[i]);
	free(cs);
	free(ctx);
	bo_free(fd, &a);
	bo_free(fd, &b);
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%zu refused, %u pages looked at, %u binds and jobs chained%s",
		 sizeof(bad) / sizeof(bad[0]), seen, 2 * sent, ts ? "" : "; NO timestamps: contents not checked");
	return dev_sanity(d, r);
}

/* ------------------------------------------------------------ threads */
struct race {
	int fd;
	uint32_t vm, bo, iters, id;
	uint64_t va, seed, timeout_ns;
	uint32_t bad, calls;
	int err;
};

static void *race_thread(void *arg)
{
	struct race *c = arg;
	uint32_t own = 0, so;

	if (syncobj_create(c->fd, false, &so))
		return nullptr;
	for (uint32_t i = 0; i < c->iters; i++) {
		/* pages of the 2 MiB (one page table) that all the threads share */
		const uint64_t va = c->va + ((uint64_t)c->id * 32 + rng_below(&c->seed, 16)) * PG;
		const uint64_t size = (1 + rng_below(&c->seed, 16)) * PG;
		int e = 0;

		switch (rng_below(&c->seed, 6)) {
		case 0:
		case 1: e = bind1(c->fd, c->vm, map_op(va, c->bo, 0, size), 0, 0); break;
		case 2: e = bind1(c->fd, c->vm, unmap_op(va, size), 0, 0); break;
		case 3: e = vm_map(c->fd, c->vm, va, c->bo, 0, size); break;
		case 4: vm_unmap(c->fd, c->vm, va, size); break;
		case 5: /* a VM of its own, destroyed with the bind still queued */
			if (!(e = vm_create(c->fd, &own))) {
				e = bind1(c->fd, own, map_op(c->va, c->bo, 0, 16 * PG), 0, so);
				vm_destroy(c->fd, own);
				if (!e)
					e = syncobj_wait(c->fd, so, c->timeout_ns);
			}
			break;
		}
		c->calls++;
		if (e) {
			c->bad++;
			c->err = e;
		}
	}
	/* the last bind of this thread: everything before it is done */
	const struct vm_bind_op all = unmap_op(c->va + (uint64_t)c->id * 32 * PG, 32 * PG);
	const int e = bind_sync(c->fd, c->vm, &all, 1, c->timeout_ns);

	if (e) {
		c->bad++;
		c->err = e;
	}
	syncobj_destroy(c->fd, so);
	return nullptr;
}

enum result t_bind_race(struct dev *d, const struct opts *o, struct report *r)
{
	constexpr uint32_t MAX = 16;
	const uint32_t nt = OPT(o->threads, 8u) > MAX ? MAX : OPT(o->threads, 8u);
	const int fd = dev_fd(d);
	struct race c[MAX];
	pthread_t t[MAX];
	uint32_t vm, bo, calls = 0;

	SETUP(fd < 0 ? fd : 0);
	if (!has_vm_bind(fd)) {
		close(fd);
		snprintf(r->detail, sizeof(r->detail), "the driver has no VM_BIND");
		return R_SKIP;
	}
	const uint64_t va = va_alloc(d, DRM_PVR_HEAP_GENERAL, 4 << 20);

	SETUP(va ? 0 : -ENOMEM);
	SETUP(vm_create(fd, &vm));
	SETUP(bo_create(fd, 16 * PG, 0, &bo));
	for (uint32_t i = 0; i < nt; i++) {
		c[i] = (struct race){ .fd = fd, .vm = vm, .bo = bo, .iters = OPT(o->iters, 500u), .id = i,
				      .va = (va + (2 << 20) - 1) & ~((2ull << 20) - 1),
				      .seed = (o->seed ? o->seed : now_ns()) + 977 * i, .timeout_ns = to_ns(o) };
		SETUP(-pthread_create(&t[i], nullptr, race_thread, &c[i]));
	}
	for (uint32_t i = 0; i < nt; i++) {
		pthread_join(t[i], nullptr);
		calls += c[i].calls;
		EXPECT(r, c[i].bad == 0, "thread %u: %u calls failed, the last with %s", i, c[i].bad,
		       errname(c[i].err));
	}
	/* fds closed with binds queued */
	for (uint32_t i = 0; i < 50; i++) {
		const int f2 = dev_fd(d);
		uint32_t v2, b2;

		SETUP(f2 < 0 ? f2 : 0);
		SETUP(vm_create(f2, &v2));
		SETUP(bo_create(f2, 1 << 20, 0, &b2));
		for (uint32_t k = 0; k < 20; k++)
			EXPECT_OK(r, bind1(f2, v2, map_op(c[0].va + (uint64_t)k * (1 << 20), b2, 0, 1 << 20), 0, 0));
		close(f2);
	}
	EXPECT_OK(r, vm_destroy(fd, vm));
	EXPECT_OK(r, gem_close(fd, bo));
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "%u threads, %u calls, 50 fds closed with 20 binds each", nt, calls);
	return dev_sanity(d, r);
}

/* ------------------------------------------------------------ behind a job that hangs */
enum result t_bind_gate(struct dev *d, const struct opts *o, struct report *r)
{
	constexpr uint64_t LEN = 16 * PG;
	const uint64_t to = 3 * to_ns(o);
	static struct null_env n;
	uint32_t gate, done, vm2;
	struct bo a, b;
	const int fd = dev_fd(d);

	SETUP(fd < 0 ? fd : 0);
	if (!has_vm_bind(fd)) {
		close(fd);
		snprintf(r->detail, sizeof(r->detail), "the driver has no VM_BIND");
		return R_SKIP;
	}
	const bool ts = has_timestamps(fd);

	SETUP(null_init(d, fd, &n, false));
	SETUP(bo_new(d, fd, n.vm, DRM_PVR_HEAP_GENERAL, LEN, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &a));
	SETUP(bo_new(d, fd, n.vm, DRM_PVR_HEAP_GENERAL, LEN, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &b));
	SETUP(vm_create(fd, &vm2));
	const uint64_t va = va_alloc(d, DRM_PVR_HEAP_GENERAL, LEN);
	uint32_t early = 0, pending = 0;

	SETUP(va ? 0 : -ENOMEM);
	for (uint32_t round = 0; round < 5; round++) {
		SETUP(syncobj_create(fd, false, &gate));
		SETUP(syncobj_create(fd, false, &done));
		if (round)
			SETUP(null_renew(d, fd, &n, DRM_PVR_JOB_TYPE_TRANSFER_FRAG));
		SETUP(vm_map(fd, n.vm, va, a.handle, 0, LEN));

		/* the job hangs until the firmware resets the GPU; the bind waits for it */
		EXPECT_OK(r, null_submit(d, fd, &n, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, gate));
		EXPECT_OK(r, bind1(fd, n.vm, map_op(va, b.handle, 0, LEN), gate, done));

		/* a bind of another VM does not wait */
		const struct vm_bind_op op = map_op(va, a.handle, 0, LEN);
		const uint64_t t0 = now_ns();

		EXPECT_OK(r, bind_sync(fd, vm2, &op, 1, to));
		const double ms = (double)(now_ns() - t0) / 1e6;

		if (syncobj_status(fd, gate) == 0) {
			pending++;
			early += syncobj_status(fd, done) != 0;
		}
		EXPECT(r, syncobj_wait(fd, done, to) == 0, "round %u: the bind did not end", round);
		EXPECT(r, syncobj_status(fd, gate) != 0, "round %u: the bind ended before what it waits for", round);
		EXPECT(r, syncobj_status(fd, done) == 1, "round %u: the bind failed: %s", round,
		       errname(syncobj_status(fd, done)));
		if (ts) {
			struct job_timestamp *ta = a.map, *tb = b.map;

			ta->available = tb->available = 0;
			EXPECT(r, probe(d, fd, &n, va, tb, to) == 1 && !ta->available,
			       "round %u: the map after the reset is not the new one", round);
		}
		EXPECT(r, ms < 1000, "round %u: the bind of another VM took %.1f ms", round, ms);
		EXPECT_OK(r, vm_unmap(fd, n.vm, va, LEN));
		EXPECT_OK(r, vm_unmap(fd, vm2, va, LEN));
		syncobj_destroy(fd, gate);
		syncobj_destroy(fd, done);
	}
	EXPECT(r, early == 0, "%u binds ended while the job was running", early);
	EXPECT(r, pending > 0, "the job always ended before it could be looked at");

	/* what waits is cancelled with its VM: the fence signals with an error, after the job */
	SETUP(syncobj_create(fd, false, &gate));
	SETUP(syncobj_create(fd, false, &done));
	SETUP(null_renew(d, fd, &n, DRM_PVR_JOB_TYPE_TRANSFER_FRAG));
	EXPECT_OK(r, null_submit(d, fd, &n, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, gate));
	EXPECT_OK(r, bind1(fd, vm2, map_op(va, b.handle, 0, LEN), gate, done));
	EXPECT_OK(r, vm_destroy(fd, vm2));
	EXPECT_ERR(r, bind1(fd, vm2, map_op(va, b.handle, 0, LEN), 0, 0), EINVAL);
	EXPECT(r, syncobj_wait(fd, done, to) == 0, "the bind of the destroyed VM did not end");
	EXPECT(r, syncobj_status(fd, gate) != 0, "the cancelled bind ended before what it waits for");
	EXPECT(r, syncobj_status(fd, done) < 0, "the cancelled bind has no error");

	/* the fd is closed, then the process killed, while a bind waits */
	for (uint32_t how = 0; how < 2; how++) {
		const pid_t pid = fork();

		if (pid == 0) {
			static struct null_env m;
			const int f2 = dev_fd(d);
			uint32_t g2;
			bool ok = f2 >= 0 && !null_init(d, f2, &m, false) && !syncobj_create(f2, false, &g2) &&
				  !null_submit(d, f2, &m, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, g2);
			uint32_t h2;

			ok = ok && !bo_create(f2, LEN, 0, &h2) && !bind1(f2, m.vm, map_op(va, h2, 0, LEN), g2, 0);
			if (!ok)
				_exit(1);
			if (how)
				raise(SIGKILL);
			close(f2);
			_exit(0);
		}
		int st = 0;

		EXPECT(r, pid > 0 && waitpid(pid, &st, 0) == pid &&
			  (how ? WIFSIGNALED(st) : WIFEXITED(st) && !WEXITSTATUS(st)),
		       "the child that %s: status 0x%x", how ? "is killed" : "closes the fd", st);
	}
	bo_free(fd, &a);
	bo_free(fd, &b);
	null_fini(fd, &n);
	close(fd);
	snprintf(r->detail, sizeof(r->detail), "5 binds behind a hang (%u seen waiting), 1 cancelled, fd closed, process killed%s",
		 pending, ts ? "" : "; NO timestamps: contents not checked");
	/* the jobs of the children still hang: their reset may take a render of ours too (hwr-matrix) */
	usleep(1000 * 1000);
	dev_health(d, o, r, "binds behind a hang");
	return R_PASS;
}
