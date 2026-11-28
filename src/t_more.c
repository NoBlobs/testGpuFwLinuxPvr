// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * More kernel paths: query sizes, dma-buf, concurrent VM binds, a stateful
 * UAPI fuzzer; runtime PM and the watchdog; driver unbind and module reload;
 * a soak mixing everything.
 */
#include "lfwt.h"
#include "stream.h"
#include "leak.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/dma-buf.h>

static constexpr uint32_t BAD = 0xdead;

static uint64_t seed_of(const struct opts *o)
{
	return o->seed ? o->seed : (now_ns() ^ ((uint64_t)getpid() << 32)) | 1;
}

/* ------------------------------------------------------------ query sizes */
enum result t_query_size(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	struct {
		struct drm_pvr_dev_query_gpu_info gi;
		uint8_t tail[16];
	} big;
	uint32_t sz;

	/* a larger struct: the known part is written, the rest is cleared */
	memset(&big, 0xff, sizeof(big));
	sz = sizeof(big);
	if (EXPECT_OK(r, pvr_query(d->fd, DRM_PVR_DEV_QUERY_GPU_INFO_GET, &big, &sz)) == 0) {
		bool zero = true;

		for (size_t i = 0; i < sizeof(big.tail); i++)
			zero &= big.tail[i] == 0;
		EXPECT(r, big.gi.gpu_id == d->gpu_id, "gpu_id 0x%llx, expected 0x%llx",
		       (unsigned long long)big.gi.gpu_id, (unsigned long long)d->gpu_id);
		EXPECT(r, zero, "the bytes after the struct were not cleared");
		EXPECT(r, sz == sizeof(struct drm_pvr_dev_query_gpu_info),
		       "returned size %u, expected %zu", sz, sizeof(struct drm_pvr_dev_query_gpu_info));
	}
	/* smaller than the struct, bad pointers */
	static const uint32_t types[] = {
		DRM_PVR_DEV_QUERY_GPU_INFO_GET, DRM_PVR_DEV_QUERY_RUNTIME_INFO_GET,
		DRM_PVR_DEV_QUERY_QUIRKS_GET, DRM_PVR_DEV_QUERY_ENHANCEMENTS_GET,
		DRM_PVR_DEV_QUERY_HEAP_INFO_GET, DRM_PVR_DEV_QUERY_STATIC_DATA_AREAS_GET,
	};
	for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
		uint8_t buf[64] = { 0 };

		sz = 4;
		EXPECT_FAIL(r, pvr_query(d->fd, types[i], buf, &sz));
		sz = 64;
		EXPECT_ERR(r, pvr_query(d->fd, types[i], (void *)16, &sz), EFAULT);
	}
	/* heap array: bad pointer, and a count smaller than the number of heaps */
	struct drm_pvr_heap one;
	struct drm_pvr_dev_query_heap_info hi = { .heaps = { .stride = sizeof(one), .count = 1,
							     .array = (uint64_t)(uintptr_t)&one } };

	sz = sizeof(hi);
	EXPECT_OK(r, pvr_query(d->fd, DRM_PVR_DEV_QUERY_HEAP_INFO_GET, &hi, &sz));
	EXPECT(r, one.base == d->heaps[0].base, "first heap with count 1: base 0x%llx",
	       (unsigned long long)one.base);
	hi.heaps.array = 16;
	hi.heaps.count = MAX_HEAPS;
	sz = sizeof(hi);
	EXPECT_ERR(r, pvr_query(d->fd, DRM_PVR_DEV_QUERY_HEAP_INFO_GET, &hi, &sz), EFAULT);
	return R_PASS;
}

/* ------------------------------------------------------------ dma-buf */
static int prime_export(int fd, uint32_t h, int *out)
{
	struct drm_prime_handle a = { .handle = h, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1 };
	int e = xioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &a);

	if (!e)
		*out = a.fd;
	return e;
}

static int prime_import(int fd, int buf, uint32_t *h)
{
	struct drm_prime_handle a = { .fd = buf };
	int e = xioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &a);

	if (!e)
		*h = a.handle;
	return e;
}

enum result t_prime(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	const uint64_t CPU = DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, SZ = 1 << 20;
	uint32_t h, h2 = 0, hself, pm;
	int buf = -1;

	SETUP(bo_create(d->fd, SZ, CPU, &h));
	SETUP(bo_create(d->fd, 4096 * 16, DRM_PVR_BO_PM_FW_PROTECT, &pm));
	EXPECT_ERR(r, prime_export(d->fd, pm, &buf), EPERM);
	EXPECT_FAIL(r, prime_export(d->fd, BAD, &buf));
	if (EXPECT_OK(r, prime_export(d->fd, h, &buf)) != 0)
		return R_PASS;
	/* importing on the same fd gives the same handle */
	if (EXPECT_OK(r, prime_import(d->fd, buf, &hself)) == 0)
		EXPECT(r, hself == h, "self import: handle %u, expected %u", hself, h);
	/* another fd sees the same memory */
	int fd2 = dev_fd(d);

	SETUP(fd2 < 0 ? fd2 : 0);
	if (EXPECT_OK(r, prime_import(fd2, buf, &h2)) == 0) {
		uint32_t *a = nullptr, *b = nullptr;

		if (EXPECT_OK(r, bo_mmap(d->fd, h, SZ, (void **)&a)) == 0 &&
		    EXPECT_OK(r, bo_mmap(fd2, h2, SZ, (void **)&b)) == 0) {
			size_t bad = 0;

			for (size_t i = 0; i < SZ / 4; i++)
				a[i] = (uint32_t)i ^ 0xa5a5a5a5u;
			for (size_t i = 0; i < SZ / 4; i++)
				bad += b[i] != ((uint32_t)i ^ 0xa5a5a5a5u);
			EXPECT(r, bad == 0, "imported BO: %zu words differ", bad);
		}
		if (a)
			munmap(a, SZ);
		if (b)
			munmap(b, SZ);
		/* map the import in a VM of the other fd */
		uint32_t vm;

		if (EXPECT_OK(r, vm_create(fd2, &vm)) == 0) {
			uint64_t va = va_alloc(d, DRM_PVR_HEAP_GENERAL, SZ);

			if (EXPECT_OK(r, vm_map(fd2, vm, va, h2, 0, SZ)) == 0)
				EXPECT_OK(r, vm_unmap(fd2, vm, va, SZ));
			EXPECT_OK(r, vm_destroy(fd2, vm));
		}
	}
	/* the dma-buf itself: mmap with CPU access syncs */
	uint8_t *m = mmap(nullptr, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, buf, 0);

	if (EXPECT(r, m != MAP_FAILED, "mmap of the dma-buf fd: %s", errname(-errno))) {
		struct dma_buf_sync s = { .flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW };

		EXPECT_OK(r, xioctl(buf, DMA_BUF_IOCTL_SYNC, &s));
		m[0] = 0x42;
		s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
		EXPECT_OK(r, xioctl(buf, DMA_BUF_IOCTL_SYNC, &s));
		munmap(m, SZ);
	}
	/* the exporter's handle closed first: the import stays valid */
	EXPECT_OK(r, gem_close(d->fd, h));
	void *mm = nullptr;

	if (EXPECT_OK(r, bo_mmap(fd2, h2, SZ, &mm)) == 0) {
		EXPECT(r, ((uint8_t *)mm)[0] == 0x42, "contents lost after the exporter closed its handle");
		munmap(mm, SZ);
	}
	close(buf);
	close(fd2);
	gem_close(d->fd, pm);
	return R_PASS;
}

/* ------------------------------------------------------------ concurrent VM binds */
struct vmr_arg {
	int fd;
	uint32_t vm, bo;
	uint64_t base;
	uint32_t iters, fails;
	pthread_barrier_t *bar;
};

static void *vmr_thread(void *p)
{
	struct vmr_arg *a = p;

	pthread_barrier_wait(a->bar);
	for (uint32_t i = 0; i < a->iters; i++) {
		uint64_t va = a->base + (uint64_t)(i % 64) * 65536;

		if (vm_map(a->fd, a->vm, va, a->bo, 0, 65536) || vm_unmap(a->fd, a->vm, va, 65536))
			a->fails++;
	}
	return nullptr;
}

enum result t_vm_race(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t nt = OPT(o->threads, 4u), iters = OPT(o->iters, 500u);
	uint32_t vm, bo;
	pthread_t th[64];
	struct vmr_arg args[64];
	pthread_barrier_t bar;

	SETUP(vm_create(d->fd, &vm));
	SETUP(bo_create(d->fd, 65536, 0, &bo));
	pthread_barrier_init(&bar, nullptr, nt < 64 ? nt : 64);
	for (uint32_t i = 0; i < nt && i < 64; i++) {
		/* disjoint ranges, one VM: the page table levels are shared */
		args[i] = (struct vmr_arg){ .fd = d->fd, .vm = vm, .bo = bo, .iters = iters, .bar = &bar,
					    .base = va_alloc(d, DRM_PVR_HEAP_GENERAL, 64ull * 65536) };
		pthread_create(&th[i], nullptr, vmr_thread, &args[i]);
	}
	uint32_t fails = 0;

	for (uint32_t i = 0; i < nt && i < 64; i++) {
		pthread_join(th[i], nullptr);
		fails += args[i].fails;
	}
	pthread_barrier_destroy(&bar);
	EXPECT(r, fails == 0, "%u failed map/unmap pairs", fails);
	EXPECT_OK(r, gem_close(d->fd, bo));
	EXPECT_OK(r, vm_destroy(d->fd, vm));
	snprintf(r->detail, sizeof(r->detail), "%u threads x %u map/unmap", nt, iters);
	return R_PASS;
}

/* ------------------------------------------------------------ stateful UAPI fuzzer */
#define FZ_VM 16
#define FZ_BO 64
#define FZ_CTX 48
#define FZ_SLOTS 256

struct fz {
	int fd;
	uint32_t vm[FZ_VM], nvm;
	struct { uint32_t h; uint64_t size; } bo[FZ_BO];
	uint32_t nbo;
	uint32_t ctx[FZ_CTX], nctx;
	/* mapping slot s of VM i: bo size mapped there (0: free) */
	uint64_t map[FZ_VM][FZ_SLOTS];
	uint64_t base;
};

static void fz_drop_vm(struct fz *z, uint32_t i)
{
	z->vm[i] = z->vm[--z->nvm];
	memcpy(z->map[i], z->map[z->nvm], sizeof(z->map[i]));
	memset(z->map[z->nvm], 0, sizeof(z->map[z->nvm]));
}

static uint32_t fz_bad_handle(uint64_t *rng)
{
	return 0x100000u + rng_below(rng, 0x7fffffu);
}

enum result t_fuzz_uapi(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 5000u);
	uint64_t rng = seed_of(o), seed = rng;
	struct fz *z = calloc(1, sizeof(*z));
	uint64_t ops[12] = { 0 };

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	z->fd = dev_fd(d);
	SETUP(z->fd < 0 ? z->fd : 0);
	/* 1 GiB into the general heap, 2 MiB per slot */
	z->base = d->heaps[DRM_PVR_HEAP_GENERAL].base + (1ull << 30);
	for (uint32_t it = 0; it < n; it++) {
		uint32_t op = rng_below(&rng, 12);
		uint32_t h;

		ops[op]++;
		switch (op) {
		case 0:         /* VM create */
			if (z->nvm < FZ_VM && EXPECT_OK(r, vm_create(z->fd, &h)) == 0)
				z->vm[z->nvm++] = h;
			break;
		case 1:         /* VM destroy: live or bogus */
			if (z->nvm && rng_below(&rng, 4)) {
				uint32_t i = rng_below(&rng, z->nvm);

				EXPECT_OK(r, vm_destroy(z->fd, z->vm[i]));
				fz_drop_vm(z, i);
			} else {
				EXPECT_ERR(r, vm_destroy(z->fd, fz_bad_handle(&rng)), EINVAL);
			}
			break;
		case 2: {       /* BO create */
			static const uint64_t fl[] = { 0, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
						       DRM_PVR_BO_BYPASS_DEVICE_CACHE, DRM_PVR_BO_PM_FW_PROTECT };
			uint64_t size = (1 + rng_below(&rng, 64)) * 4096ull;

			if (z->nbo < FZ_BO &&
			    EXPECT_OK(r, bo_create(z->fd, size, fl[rng_below(&rng, 4)], &h)) == 0)
				z->bo[z->nbo++] = (typeof(z->bo[0])){ h, size };
			break;
		}
		case 3:         /* GEM close: live or bogus (mappings keep the object) */
			if (z->nbo && rng_below(&rng, 4)) {
				uint32_t i = rng_below(&rng, z->nbo);

				EXPECT_OK(r, gem_close(z->fd, z->bo[i].h));
				z->bo[i] = z->bo[--z->nbo];
			} else {
				EXPECT_FAIL(r, gem_close(z->fd, fz_bad_handle(&rng)));
			}
			break;
		case 4:
		case 5: {       /* VM map into a free slot */
			if (!z->nvm || !z->nbo)
				break;
			uint32_t v = rng_below(&rng, z->nvm), b = rng_below(&rng, z->nbo);
			uint32_t s = rng_below(&rng, FZ_SLOTS);
			uint64_t pages = z->bo[b].size / 4096;
			uint64_t size = (1 + rng_below(&rng, (uint32_t)pages)) * 4096ull;
			uint64_t off = rng_below(&rng, (uint32_t)(pages - size / 4096 + 1)) * 4096ull;
			uint64_t va = z->base + (uint64_t)s * (2u << 20);

			if (z->map[v][s])
				break;  /* overlapping maps: behaviour not specified */
			if (EXPECT_OK(r, vm_map(z->fd, z->vm[v], va, z->bo[b].h, off, size)) == 0)
				z->map[v][s] = size;
			break;
		}
		case 6: {       /* VM unmap: exact, wrong size, or empty slot */
			if (!z->nvm)
				break;
			uint32_t v = rng_below(&rng, z->nvm), s = rng_below(&rng, FZ_SLOTS);
			uint64_t va = z->base + (uint64_t)s * (2u << 20);

			if (z->map[v][s]) {
				if (rng_below(&rng, 4) == 0 && z->map[v][s] > 4096) {
					EXPECT_ERR(r, vm_unmap(z->fd, z->vm[v], va, z->map[v][s] - 4096), ENOENT);
				} else {
					EXPECT_OK(r, vm_unmap(z->fd, z->vm[v], va, z->map[v][s]));
					z->map[v][s] = 0;
				}
			} else {
				EXPECT_ERR(r, vm_unmap(z->fd, z->vm[v], va, 4096), ENOENT);
			}
			break;
		}
		case 7:         /* context create on a live VM */
			if (z->nvm && z->nctx < FZ_CTX &&
			    EXPECT_OK(r, ctx_create_zero(d, z->fd, rng_below(&rng, 3),
							 rng_below(&rng, 2) ? 0 : DRM_PVR_CTX_PRIORITY_LOW,
							 z->vm[rng_below(&rng, z->nvm)], &h)) == 0)
				z->ctx[z->nctx++] = h;
			break;
		case 8:         /* context destroy: live or bogus */
			if (z->nctx && rng_below(&rng, 4)) {
				uint32_t i = rng_below(&rng, z->nctx);

				EXPECT_OK(r, ctx_destroy(z->fd, z->ctx[i]));
				z->ctx[i] = z->ctx[--z->nctx];
			} else {
				EXPECT_ERR(r, ctx_destroy(z->fd, fz_bad_handle(&rng)), EINVAL);
			}
			break;
		case 9: {       /* free lists and a dataset, destroyed in a random order */
			struct rt_env e;
			struct drm_pvr_ioctl_create_hwrt_dataset_args a;

			if (EXPECT_OK(r, rt_env_init(d, z->fd, &e, 0)) == 0) {
				rt_args(&e, &a);
				bool have = EXPECT_OK(r, hwrt_create(z->fd, &a)) == 0;

				if (have && rng_below(&rng, 2)) {
					EXPECT_OK(r, hwrt_destroy(z->fd, a.handle));
					have = false;
				}
				rt_env_fini(z->fd, &e);
				if (have)
					EXPECT_OK(r, hwrt_destroy(z->fd, a.handle));
			} else {
				rt_env_fini(z->fd, &e);
			}
			break;
		}
		case 10:        /* operations on objects of another fd: refused */
			if (z->nvm) {
				uint32_t vm;

				EXPECT_FAIL(r, vm_map(d->fd, z->vm[0] + 0x10000, z->base, BAD, 0, 4096));
				if (vm_create(d->fd, &vm) == 0)
					vm_destroy(d->fd, vm);
			}
			break;
		case 11:        /* close everything at once, now and then */
			if (rng_below(&rng, 50) == 0) {
				close(z->fd);
				int fd = dev_fd(d);

				memset(z, 0, sizeof(*z));
				z->fd = fd;
				z->base = d->heaps[DRM_PVR_HEAP_GENERAL].base + (1ull << 30);
				SETUP(fd < 0 ? fd : 0);
			}
			break;
		}
		if (r->failures && !o->keep_going) {
			fprintf(stderr, "  first failure at operation %u (seed 0x%llx)\n", it,
				(unsigned long long)seed);
			break;
		}
	}
	close(z->fd);
	free(z);
	snprintf(r->detail, sizeof(r->detail), "%u operations, seed 0x%llx (-S to repeat)", n,
		 (unsigned long long)seed);
	dev_sanity(d, r);
	return R_PASS;
}

/* ------------------------------------------------------------ runtime PM */
static bool can_write_power(const struct dev *d)
{
	char p[PATH_MAX];

	return dev_sysfs(d->path, "power/autosuspend_delay_ms", p, sizeof(p)) == 0 &&
	       access(p, W_OK) == 0;
}

/*
 * Which object keeps the GPU from runtime-suspending after it is cleaned up.
 * For each stage, a new fd gets the objects of populate() up to that stage and
 * is closed: the cleanup wakes the GPU (CLEANUP commands, MMU flushes), and the
 * GPU must then reach "suspended" again. Returns the first stage after which it
 * does not, or nullptr. The kernel suspends only when the firmware reports its
 * power state idle and the KCCB is empty, so a stage named here points at the
 * firmware (or at a command the kernel left pending).
 */
static const char *pm_blocker(struct dev *d, uint32_t delay, struct report *r)
{
	static const char *const what[] = {
		"an empty fd", "a VM", "BOs mapped in the VM", "free lists", "an HWRT dataset",
		"a render context", "a compute context", "a transfer context",
		"a BO mapped and written by the CPU", "a syncobj",
	};
	constexpr uint32_t N = sizeof(what) / sizeof(what[0]);

	if (wait_runtime_status(d->path, "suspended", delay + 2000))
		return "earlier work (awake before the first stage)";
	for (uint32_t s = 0; s < N; s++) {
		struct rt_env e = { 0 };
		struct drm_pvr_ioctl_create_hwrt_dataset_args a;
		struct bo b;
		uint32_t h, so;
		int fd = dev_fd(d), e2 = fd < 0 ? fd : 0;

		for (uint32_t k = 1; k <= s && !e2; k++) {
			switch (k) {
			case 1: e2 = vm_create(fd, &e.vm); break;
			case 2:
				e2 = bo_new(d, fd, e.vm, DRM_PVR_HEAP_GENERAL, 1 << 20, 0, &e.mem);
				break;
			case 3:
				/* rt_env_init() makes its own VM; use it from here on */
				vm_destroy(fd, e.vm);
				e2 = rt_env_init(d, fd, &e, 0);
				break;
			case 4: rt_args(&e, &a); e2 = hwrt_create(fd, &a); break;
			case 5: case 6: case 7:
				e2 = ctx_create_zero(d, fd, k == 5 ? DRM_PVR_CTX_TYPE_RENDER :
							    k == 6 ? DRM_PVR_CTX_TYPE_COMPUTE :
								     DRM_PVR_CTX_TYPE_TRANSFER_FRAG,
						     0, e.vm, &h);
				break;
			case 8:
				e2 = bo_new(d, fd, e.vm, DRM_PVR_HEAP_GENERAL, 1 << 20,
					    DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &b);
				if (!e2) {
					memset(b.map, 0x5a, 1 << 20);
					munmap(b.map, 1 << 20);
				}
				break;
			case 9: e2 = syncobj_create(fd, true, &so); break;
			}
		}
		if (fd >= 0)
			close(fd);
		if (!EXPECT(r, e2 == 0, "pm stage '%s': %s", what[s], errname(e2)))
			return nullptr;
		if (wait_runtime_status(d->path, "suspended", delay + 2000))
			return what[s];
	}
	return nullptr;
}

/* Objects alive across runtime suspend and resume. */
enum result t_pm_idle(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 5u);
	char st[32];

	if (dev_power_read(d->path, "runtime_status", st, sizeof(st)) ||
	    dev_power_read(d->path, "control", st, sizeof(st)) || strcmp(st, "auto") != 0)
		return R_SKIP;	/* no runtime PM, or kept on by power/control */
	uint32_t delay = autosuspend_delay_ms(d->path), suspended = 0;
	/* before the context probe, which destroys contexts: CLEANUP commands */
	const char *blocker = pm_blocker(d, delay, r);

	/*
	 * The GPU must suspend once an fd is closed and the cleanup is done.
	 * Kernels without patch/linux/0003 leave it on after a cleanup
	 * command sent on its own (CLEANUP, MMUCACHE), until a later PM put.
	 */
	EXPECT(r, !blocker, "the GPU stayed on after closing an fd with %s "
	       "(cleanup commands; see patch/linux/0003)", blocker ? blocker : "");
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));

	for (uint32_t i = 0; i < n; i++) {
		int fd = dev_fd(d);

		SETUP(fd < 0 ? fd : 0);
		EXPECT_OK(r, populate(d, fd));
		int e = wait_runtime_status(d->path, "suspended", delay + 3000);

		if (e == 0)
			suspended++;
		/* resume by using the live objects, then destroy them on resume */
		uint32_t vm, h;

		if (EXPECT_OK(r, vm_create(fd, &vm)) == 0) {
			if (EXPECT_OK(r, ctx_create_zero(d, fd, i % 3, 0, vm, &h)) == 0)
				EXPECT_OK(r, ctx_destroy(fd, h));
			EXPECT_OK(r, vm_destroy(fd, vm));
		}
		close(fd);
		/* fd closed while suspended: the cleanup must resume the GPU */
		wait_runtime_status(d->path, "suspended", delay + 3000);
	}
	snprintf(r->detail, sizeof(r->detail), "%u of %u rounds suspended with live objects%s%s",
		 suspended, n, blocker ? "; left on after closing an fd with " : "",
		 blocker ? blocker : "");
	EXPECT(r, suspended > 0 || blocker, "the GPU never suspended with live objects");
	dev_health(d, o, r, "runtime suspend with live objects");
	return R_PASS;
}

/* GPU kept awake and idle: the kernel watchdog sends HEALTH_CHECK commands. */
enum result t_pm_awake(struct dev *d, const struct opts *o, struct report *r)
{
	char ctl[16];

	if (dev_power_read(d->path, "control", ctl, sizeof(ctl)) || !can_write_power(d))
		return R_SKIP;
	SETUP(dev_power_write(d->path, "control", "on"));
	/* the watchdog runs every 500 ms; give it several periods with nothing to do */
	usleep(OPT(o->iters, 3000u) * 1000u);
	dev_sanity(d, r);
	usleep(1500 * 1000);
	dev_power_write(d->path, "control", ctl);
	snprintf(r->detail, sizeof(r->detail), "awake and idle for %u ms", OPT(o->iters, 3000u));
	dev_health(d, o, r, "an idle awake period");
	return R_PASS;
}

/* Work under several autosuspend delays: 0 suspends between every job. */
enum result t_pm_delay(struct dev *d, const struct opts *o, struct report *r)
{
	char orig[32];
	static const char *const delays[] = { "0", "1", "10", "200" };

	if (dev_power_read(d->path, "autosuspend_delay_ms", orig, sizeof(orig)) || !can_write_power(d))
		return R_SKIP;
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	for (size_t i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
		EXPECT_OK(r, dev_power_write(d->path, "autosuspend_delay_ms", delays[i]));
		if (o->rec) {
			dev_health(d, o, r, delays[i]);
		} else {
			uint32_t vm, h;

			if (EXPECT_OK(r, vm_create(d->fd, &vm)) == 0) {
				for (uint32_t k = 0; k < 60; k++) {
					if (EXPECT_OK(r, ctx_create_zero(d, d->fd, k % 3, 0, vm, &h)) == 0)
						EXPECT_OK(r, ctx_destroy(d->fd, h));
					if (k % 10 == 0)
						usleep(20 * 1000);
				}
				EXPECT_OK(r, vm_destroy(d->fd, vm));
			}
		}
	}
	dev_power_write(d->path, "autosuspend_delay_ms", orig);
	snprintf(r->detail, sizeof(r->detail), "autosuspend delays 0, 1, 10, 200 ms%s",
		 o->rec ? " with replays" : "");
	return R_PASS;
}

/* ------------------------------------------------------------ device lifetime */
/* Unbind the driver with live objects (and a replay running), then bind it again. */
enum result t_dev_unbind(struct dev *d, const struct opts *o, struct report *r)
{
	char name[128], drv[PATH_MAX];
	pid_t child = -1;

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	EXPECT_OK(r, populate(d, d->fd));
	if (o->rec) {
		fflush(nullptr);
		child = fork();
		if (child == 0) {
			struct replay_opts ro = { .timeout_s = 10, .verbose = -1, .prio_override = INT32_MIN,
						  .no_compare = true };
			struct replay_stats st = { 0 };

			_exit((int)replay_file(d->path, o->rec, &ro, &st));
		}
		usleep(300 * 1000);
	}
	int e = driver_unbind(d->path, name, sizeof(name), drv, sizeof(drv));

	if (e) {
		fprintf(stderr, "  unbind: %s\n", errname(e));
		if (child > 0)
			waitpid(child, nullptr, 0);
		return e == -EACCES || e == -EPERM ? R_SKIP : R_SETUP;
	}
	/* every ioctl on the old fd now fails, nothing crashes */
	uint32_t h;

	EXPECT_FAIL(r, vm_create(d->fd, &h));
	EXPECT_FAIL(r, bo_create(d->fd, 4096, 0, &h));
	if (child > 0) {
		int s = 0;
		uint64_t end = now_ns() + 30ull * 1000000000ull;

		while (waitpid(child, &s, WNOHANG) == 0 && now_ns() < end)
			usleep(50 * 1000);
		if (waitpid(child, &s, WNOHANG) == 0) {
			check_fail(r, __FILE__, __LINE__, "the replay did not end 30 s after unbind");
			kill(child, SIGKILL);
			waitpid(child, &s, 0);
		}
	}
	dev_close(d);
	EXPECT_OK(r, driver_bind(drv, name));
	if (wait_device(d, 15000) != R_PASS) {
		check_fail(r, __FILE__, __LINE__, "no powervr node 15 s after bind");
		return R_PASS;
	}
	snprintf(r->detail, sizeof(r->detail), "%s unbound%s and bound again", name,
		 child > 0 ? " during a replay" : "");
	dev_health(d, o, r, "unbind and bind");
	return R_PASS;
}

/* Reload the module: refused while an fd is open, then several clean reloads. */
enum result t_dev_reload(struct dev *d, const struct opts *o, struct report *r)
{
	char hw[8] = "N";
	const uint32_t n = OPT(o->iters, 3u);

	sysfs_read("/sys/module/powervr/parameters/exp_hw_support", hw, sizeof(hw));
	const char *param = hw[0] == 'Y' ? "exp_hw_support=1" : nullptr;
	const char *rm[] = { "modprobe", "-r", "powervr", nullptr };
	const char *add[] = { "modprobe", "powervr", param, nullptr };

	r->checks++;
	if (run_cmd(rm) == 0) {
		check_fail(r, __FILE__, __LINE__, "the module unloaded with an fd open");
		run_cmd(add);
		return R_PASS;
	}
	dev_close(d);
	for (uint32_t i = 0; i < n; i++) {
		int e = run_cmd(rm);

		if (e) {
			check_fail(r, __FILE__, __LINE__, "modprobe -r powervr: exit %d", e);
			break;
		}
		if ((e = run_cmd(add))) {
			check_fail(r, __FILE__, __LINE__, "modprobe powervr: exit %d", e);
			break;
		}
		if (wait_device(d, 15000) != R_PASS) {
			check_fail(r, __FILE__, __LINE__, "no powervr node after reload %u", i + 1);
			break;
		}
		dev_health(d, o, r, "a module reload");
		dev_close(d);
	}
	if (wait_device(d, 15000) != R_PASS)
		return R_SETUP;
	snprintf(r->detail, sizeof(r->detail), "%u reloads", n);
	return R_PASS;
}

/* ------------------------------------------------------------ soak */
enum result t_soak(struct dev *d, const struct opts *o, struct report *r)
{
	const uint64_t secs = OPT(o->iters, 600u);
	const uint64_t end = now_ns() + secs * 1000000000ull;
	uint64_t rng = seed_of(o), seed = rng, rounds = 0;

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	/* leak accounting (7.4): a baseline now, the same after the soak */
	struct leak_snap before, after;
	char det[160];

	{
		int fd = dev_fd(d);

		if (fd >= 0) {          /* warm-up: what stays cached after the first use */
			populate(d, fd);
			close(fd);
		}
	}
	leak_settle(d);
	leak_snapshot(&before);
	while (now_ns() < end && (!r->failures || o->keep_going)) {
		uint32_t what = rng_below(&rng, o->rec ? 6 : 4);

		rounds++;
		switch (what) {
		case 0: {               /* contexts */
			uint32_t vm, h;

			if (EXPECT_OK(r, vm_create(d->fd, &vm)) == 0) {
				for (int i = 0; i < 30; i++)
					if (EXPECT_OK(r, ctx_create_zero(d, d->fd, i % 3, 0, vm, &h)) == 0)
						EXPECT_OK(r, ctx_destroy(d->fd, h));
				EXPECT_OK(r, vm_destroy(d->fd, vm));
			}
			break;
		}
		case 1: {               /* render target objects */
			struct rt_env e;
			struct drm_pvr_ioctl_create_hwrt_dataset_args a;

			if (EXPECT_OK(r, rt_env_init(d, d->fd, &e, 0)) == 0) {
				rt_args(&e, &a);
				if (EXPECT_OK(r, hwrt_create(d->fd, &a)) == 0)
					EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
			}
			rt_env_fini(d->fd, &e);
			break;
		}
		case 2: {               /* an fd closed with everything alive */
			int fd = dev_fd(d);

			if (EXPECT(r, fd >= 0, "open: %s", errname(fd))) {
				EXPECT_OK(r, populate(d, fd));
				close(fd);
			}
			break;
		}
		case 3:                 /* idle long enough to suspend */
			wait_runtime_status(d->path, "suspended", autosuspend_delay_ms(d->path) + 500);
			break;
		default: {              /* a replay, plain or recombined */
			struct replay_opts ro = { .timeout_s = o->timeout_s, .verbose = -1,
						  .prio_override = INT32_MIN,
						  .mask = replay_default_mask(o->rec) };
			struct replay_stats st = { 0 };

			ro.split = rng_below(&rng, 4) == 0;
			ro.merge = !ro.split && rng_below(&rng, 4) == 0;
			ro.vm_churn = rng_below(&rng, 4) == 0;
			ro.shrink_freelists = rng_below(&rng, 4) == 0;
			enum result res = replay_file(d->path, o->rec, &ro, &st);

			r->checks++;
			if (res == R_FAIL || res == R_SETUP)
				check_fail(r, __FILE__, __LINE__, "replay (split %d merge %d churn %d shrink %d): %s",
					   ro.split, ro.merge, ro.vm_churn, ro.shrink_freelists,
					   result_name(res));
			else if (res != R_PASS)
				r->worst = result_worse(r->worst, res);
			break;
		}
		}
	}
	leak_settle(d);
	leak_snapshot(&after);
	leak_compare(r, "after the soak", &before, &after, 32 * 1024, det, sizeof(det));
	snprintf(r->detail, sizeof(r->detail), "%llu rounds in %llu s, seed 0x%llx; leaks: %.150s",
		 (unsigned long long)rounds, (unsigned long long)secs, (unsigned long long)seed,
		 det[0] ? det : "none measurable");
	dev_sanity(d, r);
	return R_PASS;
}
