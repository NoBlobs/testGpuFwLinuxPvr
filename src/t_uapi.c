// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * UAPI tests: every ioctl with valid and invalid arguments. None of them runs
 * work on the GPU, but contexts, free lists and HWRT datasets create firmware
 * objects, and destroying them sends cleanup commands to the firmware.
 */
#include "lfwt.h"
#include "stream.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static constexpr uint32_t BAD = 0xdead;

/* ------------------------------------------------------------ query */
enum result t_query(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	static const struct { uint32_t type; uint32_t size; const char *name; } q[] = {
		{ DRM_PVR_DEV_QUERY_GPU_INFO_GET, sizeof(struct drm_pvr_dev_query_gpu_info), "gpu_info" },
		{ DRM_PVR_DEV_QUERY_RUNTIME_INFO_GET, sizeof(struct drm_pvr_dev_query_runtime_info), "runtime_info" },
		{ DRM_PVR_DEV_QUERY_QUIRKS_GET, sizeof(struct drm_pvr_dev_query_quirks), "quirks" },
		{ DRM_PVR_DEV_QUERY_ENHANCEMENTS_GET, sizeof(struct drm_pvr_dev_query_enhancements), "enhancements" },
		{ DRM_PVR_DEV_QUERY_HEAP_INFO_GET, sizeof(struct drm_pvr_dev_query_heap_info), "heap_info" },
		{ DRM_PVR_DEV_QUERY_STATIC_DATA_AREAS_GET, sizeof(struct drm_pvr_dev_query_static_data_areas), "static_data_areas" },
		{ DRM_PVR_DEV_QUERY_FW_INFO_GET, sizeof(struct drm_pvr_dev_query_fw_info), "fw_info" },
	};

	/* a null pointer returns the size of the struct */
	for (size_t i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
		uint32_t sz = 0;
		int e = pvr_query(d->fd, q[i].type, nullptr, &sz);

		if (q[i].type == DRM_PVR_DEV_QUERY_FW_INFO_GET && !d->has_fw_info)
			continue;
		EXPECT(r, e == 0 && sz == q[i].size, "%s with a null pointer: %s, size %u, expected %u",
		       q[i].name, errname(e), sz, q[i].size);
	}
	uint32_t sz = 16;
	uint8_t junk[16];

	EXPECT_ERR(r, pvr_query(d->fd, 100, junk, &sz), EINVAL);

	/* heap info: a null array returns the count and stride */
	struct drm_pvr_dev_query_heap_info hi = { 0 };

	sz = sizeof(hi);
	EXPECT_OK(r, pvr_query(d->fd, DRM_PVR_DEV_QUERY_HEAP_INFO_GET, &hi, &sz));
	EXPECT(r, hi.heaps.count >= DRM_PVR_HEAP_COUNT && hi.heaps.stride == sizeof(struct drm_pvr_heap),
	       "heap info: count %u stride %u, expected >= %u and %zu", hi.heaps.count,
	       hi.heaps.stride, DRM_PVR_HEAP_COUNT, sizeof(struct drm_pvr_heap));
	/* a stride below the first version of the struct is refused */
	struct drm_pvr_heap heaps[MAX_HEAPS];

	hi.heaps = (struct drm_pvr_obj_array){ .stride = 8, .count = MAX_HEAPS,
					       .array = (uint64_t)(uintptr_t)heaps };
	sz = sizeof(hi);
	EXPECT_ERR(r, pvr_query(d->fd, DRM_PVR_DEV_QUERY_HEAP_INFO_GET, &hi, &sz), EINVAL);

	/* heap layout */
	EXPECT(r, d->nheaps > DRM_PVR_HEAP_GENERAL && d->heaps[DRM_PVR_HEAP_GENERAL].size,
	       "no general heap");
	for (uint32_t h = 0; h < d->nheaps; h++) {
		const struct drm_pvr_heap *a = &d->heaps[h];

		if (!a->size)
			continue;
		uint64_t pg = 1ull << a->page_size_log2;

		EXPECT(r, a->page_size_log2 >= 12 && !(a->base & (pg - 1)) && !(a->size & (pg - 1)),
		       "heap %u: base 0x%llx size 0x%llx not aligned to its page 2^%u", h,
		       (unsigned long long)a->base, (unsigned long long)a->size, a->page_size_log2);
		EXPECT(r, a->flags == 0, "heap %u: flags 0x%x, expected 0", h, a->flags);
		for (uint32_t g = h + 1; g < d->nheaps; g++) {
			const struct drm_pvr_heap *b = &d->heaps[g];

			if (b->size)
				EXPECT(r, a->base + a->size <= b->base || b->base + b->size <= a->base,
				       "heaps %u and %u overlap", h, g);
		}
	}
	for (uint32_t i = 0; i < d->nsda; i++) {
		const struct drm_pvr_static_data_area *s = &d->sda[i];

		if (!s->size)
			continue;
		uint32_t h = s->location_heap_id;

		EXPECT(r, h < d->nheaps && d->heaps[h].size && s->offset + s->size <= d->heaps[h].size,
		       "static data area %u (usage %u) outside heap %u", i, s->area_usage, h);
	}
	EXPECT(r, d->rt.free_list_min_pages && d->rt.free_list_min_pages <= d->rt.free_list_max_pages,
	       "free list pages: min %llu max %llu", (unsigned long long)d->rt.free_list_min_pages,
	       (unsigned long long)d->rt.free_list_max_pages);
	EXPECT(r, d->musthave <= d->nquirks, "quirks: %u must-have of %u", d->musthave, d->nquirks);

	/* padding passed in must be zero */
	uint32_t qbuf[MAX_QUIRKS];
	struct drm_pvr_dev_query_quirks qq = {
		.quirks = (uint64_t)(uintptr_t)qbuf, .count = MAX_QUIRKS, ._padding_c = 1,
	};

	sz = sizeof(qq);
	EXPECT_ERR(r, pvr_query(d->fd, DRM_PVR_DEV_QUERY_QUIRKS_GET, &qq, &sz), EINVAL);
	struct drm_pvr_dev_query_enhancements qe = {
		.enhancements = (uint64_t)(uintptr_t)qbuf, .count = MAX_QUIRKS, ._padding_a = 1,
	};

	sz = sizeof(qe);
	EXPECT_ERR(r, pvr_query(d->fd, DRM_PVR_DEV_QUERY_ENHANCEMENTS_GET, &qe, &sz), EINVAL);

	snprintf(r->detail, sizeof(r->detail), "%u heaps, %u quirks (%u must-have)%s",
		 d->nheaps, d->nquirks, d->musthave, d->has_fw_info ? "" : ", no FW_INFO query");
	return R_PASS;
}

/* ------------------------------------------------------------ bo */
enum result t_bo(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	const uint64_t CPU = DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS;
	uint32_t h, h2;

	EXPECT_ERR(r, bo_create(d->fd, 0, CPU, &h), EINVAL);
	EXPECT_ERR(r, bo_create(d->fd, 4097, CPU, &h), EINVAL);
	EXPECT_ERR(r, bo_create(d->fd, 2048, CPU, &h), EINVAL);
	EXPECT_ERR(r, bo_create(d->fd, 4096, 1ull << 3, &h), EINVAL);
	EXPECT_ERR(r, bo_create(d->fd, 4096, 1ull << 63, &h), EINVAL);
	EXPECT_ERR(r, bo_create(d->fd, 4096, DRM_PVR_BO_PM_FW_PROTECT | CPU, &h), EINVAL);
	struct drm_pvr_ioctl_create_bo_args ca = { .size = 4096, .flags = CPU, ._padding_c = 1 };

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_CREATE_BO, &ca), EINVAL);

	/* every valid flag combination */
	static const uint64_t ok_flags[] = {
		0, DRM_PVR_BO_BYPASS_DEVICE_CACHE, DRM_PVR_BO_PM_FW_PROTECT,
		DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
		DRM_PVR_BO_BYPASS_DEVICE_CACHE | DRM_PVR_BO_PM_FW_PROTECT,
		DRM_PVR_BO_BYPASS_DEVICE_CACHE | DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS,
	};
	for (size_t i = 0; i < sizeof(ok_flags) / sizeof(ok_flags[0]); i++) {
		if (EXPECT_OK(r, bo_create(d->fd, 65536, ok_flags[i], &h)) == 0) {
			void *m = nullptr;

			if (ok_flags[i] & CPU) {
				if (EXPECT_OK(r, bo_mmap(d->fd, h, 65536, &m)) == 0)
					munmap(m, 65536);
			} else {
				int e = bo_mmap(d->fd, h, 65536, &m);

				EXPECT(r, e != 0, "mmap of a BO without CPU access (flags 0x%llx) succeeded",
				       (unsigned long long)ok_flags[i]);
				if (!e)
					munmap(m, 65536);
			}
			EXPECT_OK(r, gem_close(d->fd, h));
		}
	}

	/* mmap offset: bad handle and padding */
	struct drm_pvr_ioctl_get_bo_mmap_offset_args ma = { .handle = BAD };

	EXPECT_FAIL(r, xioctl(d->fd, DRM_IOCTL_PVR_GET_BO_MMAP_OFFSET, &ma));
	SETUP(bo_create(d->fd, 1 << 20, CPU, &h));
	ma = (struct drm_pvr_ioctl_get_bo_mmap_offset_args){ .handle = h, ._padding_4 = 1 };
	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_GET_BO_MMAP_OFFSET, &ma), EINVAL);

	/* new memory is zero; two mappings see the same bytes */
	uint32_t *a = nullptr, *b = nullptr;

	SETUP(bo_mmap(d->fd, h, 1 << 20, (void **)&a));
	SETUP(bo_mmap(d->fd, h, 1 << 20, (void **)&b));
	size_t nonzero = 0, diff = 0;

	for (size_t i = 0; i < (1 << 20) / 4; i++)
		nonzero += a[i] != 0;
	EXPECT(r, nonzero == 0, "new 1 MiB BO: %zu non-zero words", nonzero);
	for (size_t i = 0; i < (1 << 20) / 4; i++)
		a[i] = (uint32_t)(i * 2654435761u);
	for (size_t i = 0; i < (1 << 20) / 4; i++)
		diff += b[i] != (uint32_t)(i * 2654435761u);
	EXPECT(r, diff == 0, "second mapping: %zu words differ", diff);
	munmap(a, 1 << 20);
	munmap(b, 1 << 20);
	/* the contents survive unmapping */
	SETUP(bo_mmap(d->fd, h, 1 << 20, (void **)&a));
	diff = 0;
	for (size_t i = 0; i < (1 << 20) / 4; i++)
		diff += a[i] != (uint32_t)(i * 2654435761u);
	EXPECT(r, diff == 0, "after remapping: %zu words differ", diff);
	munmap(a, 1 << 20);
	EXPECT_OK(r, gem_close(d->fd, h));
	EXPECT_ERR(r, gem_close(d->fd, h), EINVAL);

	/* a big one, touched page by page */
	const uint64_t big = 64ull << 20;

	if (EXPECT_OK(r, bo_create(d->fd, big, CPU, &h)) == 0) {
		uint8_t *m;

		if (EXPECT_OK(r, bo_mmap(d->fd, h, big, (void **)&m)) == 0) {
			for (uint64_t off = 0; off < big; off += 4096)
				m[off] = (uint8_t)(off >> 12);
			size_t bad = 0;

			for (uint64_t off = 0; off < big; off += 4096)
				bad += m[off] != (uint8_t)(off >> 12);
			EXPECT(r, bad == 0, "64 MiB BO: %zu pages wrong", bad);
			munmap(m, big);
		}
		EXPECT_OK(r, gem_close(d->fd, h));
	}

	/* many small ones */
	enum { N = 512 };
	uint32_t *hs = calloc(N, sizeof(*hs));
	unsigned made = 0;

	for (unsigned i = 0; i < N; i++)
		if (bo_create(d->fd, 4096, i & 1 ? CPU : 0, &hs[i]) == 0)
			made++;
	EXPECT(r, made == N, "created %u of %u small BOs", made, N);
	for (unsigned i = 0; i < N; i++)
		if (hs[i])
			EXPECT_OK(r, gem_close(d->fd, hs[i]));
	free(hs);

	/* handles are per fd */
	int fd2 = dev_fd(d);

	if (fd2 >= 0) {
		SETUP(bo_create(d->fd, 4096, CPU, &h));
		h2 = h;
		EXPECT_FAIL(r, gem_close(fd2, h2));
		EXPECT_OK(r, gem_close(d->fd, h));
		close(fd2);
	}
	return R_PASS;
}

/* ------------------------------------------------------------ vm */
enum result t_vm(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	const uint64_t CPU = DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS;
	const uint64_t SZ = 64 << 10;
	uint32_t vm, vm2, bo, bo2;
	const uint32_t G = DRM_PVR_HEAP_GENERAL;
	const struct drm_pvr_heap *gh = &d->heaps[G];

	EXPECT_ERR(r, vm_destroy(d->fd, BAD), EINVAL);
	struct drm_pvr_ioctl_create_vm_context_args cva = { ._padding_4 = 1 };
	int e = xioctl(d->fd, DRM_IOCTL_PVR_CREATE_VM_CONTEXT, &cva);

	EXPECT(r, e == -EINVAL, "CREATE_VM_CONTEXT with padding: %s, expected EINVAL", errname(e));
	if (!e)
		vm_destroy(d->fd, cva.handle);

	SETUP(vm_create(d->fd, &vm));
	SETUP(vm_create(d->fd, &vm2));
	struct drm_pvr_ioctl_destroy_vm_context_args dva = { .handle = vm2, ._padding_4 = 1 };

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_DESTROY_VM_CONTEXT, &dva), EINVAL);
	SETUP(bo_create(d->fd, SZ, CPU, &bo));
	SETUP(bo_create(d->fd, SZ, CPU, &bo2));
	uint64_t va = va_alloc(d, G, 16 * SZ);

	if (!va)
		return R_SETUP;

	/* the basic map and unmap */
	EXPECT_OK(r, vm_map(d->fd, vm, va, bo, 0, SZ));
	EXPECT_OK(r, vm_unmap(d->fd, vm, va, SZ));

	/* argument checks */
	EXPECT_ERR(r, vm_map(d->fd, vm, 0, bo, 0, SZ), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va + 2048, bo, 0, SZ - 4096), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va, bo, 0, 0), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va, bo, 0, 4096 + 2048), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va, bo, 2048, 4096), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va, bo, SZ, 4096), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va, bo, 4096, SZ), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va, bo, 0, 2 * SZ), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, va, bo, ~0ull - 4095, 8192), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, BAD, va, bo, 0, SZ), EINVAL);
	EXPECT_FAIL(r, vm_map(d->fd, vm, va, BAD, 0, SZ));
	struct drm_pvr_ioctl_vm_map_args mapa = {
		.vm_context_handle = vm, .flags = 1, .device_addr = va, .handle = bo, .size = SZ,
	};

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_VM_MAP, &mapa), EINVAL);
	mapa.flags = 0;
	mapa._padding_14 = 1;
	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_VM_MAP, &mapa), EINVAL);
	/* outside every heap, and across the end of the general heap */
	uint64_t below = gh->base > SZ ? gh->base - SZ : 0;

	if (below && heap_of(d, below, SZ) < 0)
		EXPECT_ERR(r, vm_map(d->fd, vm, below, bo, 0, SZ), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm, gh->base + gh->size - 4096, bo, 0, 8192), EINVAL);

	/* unmap checks */
	EXPECT_ERR(r, vm_unmap(d->fd, vm, va, SZ), ENOENT);
	EXPECT_OK(r, vm_map(d->fd, vm, va, bo, 0, SZ));
	EXPECT_ERR(r, vm_unmap(d->fd, vm, va, SZ / 2), ENOENT);
	EXPECT_ERR(r, vm_unmap(d->fd, vm, va + 4096, SZ - 4096), ENOENT);
	EXPECT_ERR(r, vm_unmap(d->fd, BAD, va, SZ), EINVAL);
	struct drm_pvr_ioctl_vm_unmap_args una = {
		.vm_context_handle = vm, ._padding_4 = 1, .device_addr = va, .size = SZ,
	};

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_VM_UNMAP, &una), EINVAL);
	EXPECT_OK(r, vm_unmap(d->fd, vm, va, SZ));
	EXPECT_ERR(r, vm_unmap(d->fd, vm, va, SZ), ENOENT);

	/* partial maps of one BO at two addresses, and the same BO in two VMs */
	EXPECT_OK(r, vm_map(d->fd, vm, va, bo, 4096, 8192));
	EXPECT_OK(r, vm_map(d->fd, vm, va + SZ, bo, 0, SZ));
	EXPECT_OK(r, vm_map(d->fd, vm2, va, bo, 0, SZ));
	EXPECT_OK(r, vm_unmap(d->fd, vm, va, 8192));
	EXPECT_OK(r, vm_unmap(d->fd, vm, va + SZ, SZ));
	EXPECT_OK(r, vm_unmap(d->fd, vm2, va, SZ));

	/* a second map over a live one: report what the driver does */
	EXPECT_OK(r, vm_map(d->fd, vm, va, bo, 0, SZ));
	e = vm_map(d->fd, vm, va, bo2, 0, SZ);
	int e2 = vm_unmap(d->fd, vm, va, SZ);
	int e3 = vm_unmap(d->fd, vm, va, SZ);

	snprintf(r->detail, sizeof(r->detail), "map over a mapping: %s, then unmap %s, %s",
		 errname(e), errname(e2), errname(e3));
	EXPECT(r, e2 == 0, "unmap after an overlapping map: %s", errname(e2));

	/* closing the handle keeps a mapped BO alive */
	EXPECT_OK(r, vm_map(d->fd, vm, va, bo2, 0, SZ));
	EXPECT_OK(r, gem_close(d->fd, bo2));
	EXPECT_OK(r, vm_unmap(d->fd, vm, va, SZ));

	/* one map in every present heap */
	for (uint32_t h = 0; h < d->nheaps; h++) {
		if (!d->heaps[h].size)
			continue;
		uint32_t pg = dev_page_size(d, h);
		uint64_t hva = va_alloc(d, h, pg);

		if (!hva || pg > SZ)
			continue;
		if (EXPECT_OK(r, vm_map(d->fd, vm, hva, bo, 0, pg)) == 0)
			EXPECT_OK(r, vm_unmap(d->fd, vm, hva, pg));
	}

	/* many mappings, then a VM destroyed with them still live */
	enum { N = 256 };
	uint64_t many = va_alloc(d, G, (uint64_t)N * 4096);
	unsigned mapped = 0;

	for (unsigned i = 0; many && i < N; i++)
		mapped += vm_map(d->fd, vm2, many + (uint64_t)i * 4096, bo, (i % 16) * 4096ull, 4096) == 0;
	EXPECT(r, mapped == N, "%u of %u page mappings", mapped, N);
	for (unsigned i = 0; many && i < N / 2; i++)
		EXPECT_OK(r, vm_unmap(d->fd, vm2, many + (uint64_t)i * 4096, 4096));
	EXPECT_OK(r, vm_destroy(d->fd, vm2));
	EXPECT_ERR(r, vm_destroy(d->fd, vm2), EINVAL);
	EXPECT_ERR(r, vm_map(d->fd, vm2, va, bo, 0, SZ), EINVAL);

	EXPECT_OK(r, vm_map(d->fd, vm, va, bo, 0, SZ));
	EXPECT_OK(r, gem_close(d->fd, bo));
	EXPECT_OK(r, vm_destroy(d->fd, vm));
	return R_PASS;
}

/* ------------------------------------------------------------ ctx */
enum result t_ctx(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	uint32_t vm, vm2, h;
	static uint32_t st[1024];

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	SETUP(vm_create(d->fd, &vm));

	for (uint32_t t = 0; t < 3; t++) {
		if (EXPECT_OK(r, ctx_create_zero(d, d->fd, t, DRM_PVR_CTX_PRIORITY_NORMAL, vm, &h)) == 0)
			EXPECT_OK(r, ctx_destroy(d->fd, h));
		if (EXPECT_OK(r, ctx_create_zero(d, d->fd, t, DRM_PVR_CTX_PRIORITY_LOW, vm, &h)) == 0)
			EXPECT_OK(r, ctx_destroy(d->fd, h));
		int e = ctx_create_zero(d, d->fd, t, DRM_PVR_CTX_PRIORITY_HIGH, vm, &h);

		if (geteuid() == 0)
			EXPECT(r, e == 0, "HIGH priority as root, type %u: %s", t, errname(e));
		else
			EXPECT(r, e == 0 || e == -EACCES, "HIGH priority, type %u: %s", t, errname(e));
		if (e == 0)
			EXPECT_OK(r, ctx_destroy(d->fd, h));
		EXPECT_ERR(r, ctx_create_zero(d, d->fd, t, 1, vm, &h), EINVAL);
		EXPECT_ERR(r, ctx_create_zero(d, d->fd, t, 513, vm, &h), EINVAL);
		EXPECT_ERR(r, ctx_create_zero(d, d->fd, t, DRM_PVR_CTX_PRIORITY_NORMAL, BAD, &h), EINVAL);
	}
	EXPECT_ERR(r, ctx_create(d->fd, 3, 0, vm, nullptr, 0, &h), EINVAL);
	EXPECT_ERR(r, ctx_create(d->fd, ~0u, 0, vm, nullptr, 0, &h), EINVAL);
	struct drm_pvr_ioctl_create_context_args ca = {
		.type = DRM_PVR_CTX_TYPE_TRANSFER_FRAG, .flags = 1, .vm_context_handle = vm,
	};

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_CREATE_CONTEXT, &ca), EINVAL);

	/* static state streams */
	for (uint32_t t = 0; t < 2; t++) {
		uint32_t len = d->static_len[t];

		memset(st, 0, sizeof(st));
		st[0] = len;
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, nullptr, 0, &h), EINVAL);
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, st, 0, &h), EINVAL);
		st[0] = len - 4;
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, st, len - 4, &h), EINVAL);
		st[0] = len + 4;
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, st, len + 4, &h), EINVAL);
		st[0] = len + 4;        /* main stream longer than the buffer */
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, st, len, &h), EINVAL);
		st[0] = 4;              /* main stream shorter than its own header */
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, st, len, &h), EINVAL);
		st[0] = len;
		st[1] = 1;              /* the padding word */
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, st, len, &h), EINVAL);
		st[1] = 0;
		EXPECT_ERR(r, ctx_create(d->fd, t, 0, vm, (void *)16, len, &h), EFAULT);
		/* register values are not validated: all-ones must be accepted */
		memset(st, 0xff, len);
		st[0] = len;
		st[1] = 0;
		if (EXPECT_OK(r, ctx_create(d->fd, t, 0, vm, st, len, &h)) == 0)
			EXPECT_OK(r, ctx_destroy(d->fd, h));
	}
	st[0] = 8;
	st[1] = 0;
	EXPECT_ERR(r, ctx_create(d->fd, DRM_PVR_CTX_TYPE_TRANSFER_FRAG, 0, vm, st, 8, &h), EINVAL);

	/* destroy */
	EXPECT_ERR(r, ctx_destroy(d->fd, BAD), EINVAL);
	SETUP(ctx_create_zero(d, d->fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, vm, &h));
	struct drm_pvr_ioctl_destroy_context_args da = { .handle = h, ._padding_4 = 1 };

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_DESTROY_CONTEXT, &da), EINVAL);
	EXPECT_OK(r, ctx_destroy(d->fd, h));
	EXPECT_ERR(r, ctx_destroy(d->fd, h), EINVAL);

	/* a context outlives its VM handle */
	SETUP(vm_create(d->fd, &vm2));
	uint32_t hs[3];

	for (uint32_t t = 0; t < 3; t++)
		SETUP(ctx_create_zero(d, d->fd, t, 0, vm2, &hs[t]));
	EXPECT_OK(r, vm_destroy(d->fd, vm2));
	for (uint32_t t = 0; t < 3; t++)
		EXPECT_OK(r, ctx_destroy(d->fd, hs[t]));

	/* many live at once */
	enum { N = 96 };
	uint32_t many[N];
	unsigned made = 0;

	for (unsigned i = 0; i < N; i++) {
		many[i] = 0;
		made += ctx_create_zero(d, d->fd, i % 3, 0, vm, &many[i]) == 0;
	}
	EXPECT(r, made == N, "%u of %u contexts live at once", made, N);
	for (unsigned i = 0; i < N; i++)
		if (many[i])
			EXPECT_OK(r, ctx_destroy(d->fd, many[i]));
	EXPECT_OK(r, vm_destroy(d->fd, vm));
	snprintf(r->detail, sizeof(r->detail), "static state: render %u, compute %u bytes",
		 d->static_len[0], d->static_len[1]);
	return R_PASS;
}

/* ------------------------------------------------------------ free list */
/* Free list page counts must be multiples of 4 (16-byte aligned entries). */
static uint32_t fl_align(uint64_t pages)
{
	return (uint32_t)((pages + 3) & ~3ull);
}

enum result t_freelist(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	const uint32_t min = fl_align(d->rt.free_list_min_pages);
	const uint32_t max = min * 4;
	const uint64_t bytes = ((uint64_t)max * 4 + 4095) & ~4095ull;
	uint32_t vm, h;
	struct bo fl, cpu, plain, small;

	SETUP(vm_create(d->fd, &vm));
	SETUP(bo_new(d, d->fd, vm, DRM_PVR_HEAP_GENERAL, bytes, DRM_PVR_BO_PM_FW_PROTECT, &fl));
	SETUP(bo_new(d, d->fd, vm, DRM_PVR_HEAP_GENERAL, bytes, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &cpu));
	SETUP(bo_new(d, d->fd, vm, DRM_PVR_HEAP_GENERAL, bytes, 0, &plain));
	SETUP(bo_new(d, d->fd, vm, DRM_PVR_HEAP_GENERAL, 4096, DRM_PVR_BO_PM_FW_PROTECT, &small));

	/* valid: growable, and fixed */
	if (EXPECT_OK(r, freelist_create(d->fd, vm, fl.va, min, max, min, 50, &h)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h));
	if (EXPECT_OK(r, freelist_create(d->fd, vm, fl.va, max, max, 0, 0, &h)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h));
	if (EXPECT_OK(r, freelist_create(d->fd, vm, fl.va, 4, max, 4, 100, &h)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h));

	/* the parameter rules */
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, min, max, min, 101, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, max + 4, max, 4, 50, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, min, max, max + 4, 50, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, 0, 0, 0, 0, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, min, max, 0, 50, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, max, max, 4, 50, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, min + 1, max, 4, 50, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, min, max + 2, 4, 50, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va, min, max, 6, 50, &h), EINVAL);
	/* the backing object */
	EXPECT_ERR(r, freelist_create(d->fd, BAD, fl.va, max, max, 0, 0, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, fl.va + bytes * 64, max, max, 0, 0, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, cpu.va, max, max, 0, 0, &h), EINVAL);
	EXPECT_ERR(r, freelist_create(d->fd, vm, plain.va, max, max, 0, 0, &h), EINVAL);
	/* a 4 KiB object holds 1024 entries: ask for 2048 */
	EXPECT_ERR(r, freelist_create(d->fd, vm, small.va, 2048, 2048, 0, 0, &h), EINVAL);

	/* destroy */
	EXPECT_ERR(r, freelist_destroy(d->fd, BAD), EINVAL);
	SETUP(freelist_create(d->fd, vm, fl.va, max, max, 0, 0, &h));
	struct drm_pvr_ioctl_destroy_free_list_args da = { .handle = h, ._padding_4 = 1 };

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_DESTROY_FREE_LIST, &da), EINVAL);
	EXPECT_OK(r, freelist_destroy(d->fd, h));
	EXPECT_ERR(r, freelist_destroy(d->fd, h), EINVAL);

	/* two free lists on one object; one outliving the VM and the BO handle */
	uint32_t h2;

	SETUP(freelist_create(d->fd, vm, fl.va, max, max, 0, 0, &h));
	if (EXPECT_OK(r, freelist_create(d->fd, vm, fl.va, max, max, 0, 0, &h2)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h2));
	bo_free(d->fd, &cpu);
	bo_free(d->fd, &plain);
	bo_free(d->fd, &small);
	EXPECT_OK(r, gem_close(d->fd, fl.handle));
	EXPECT_OK(r, vm_destroy(d->fd, vm));
	EXPECT_OK(r, freelist_destroy(d->fd, h));
	snprintf(r->detail, sizeof(r->detail), "%u..%u pages", min, max);
	return R_PASS;
}

/* ------------------------------------------------------------ hwrt */
/* A VM, two free lists (local, global) and memory for the HWRT structures. */
int rt_env_init(struct dev *d, int fd, struct rt_env *e, uint32_t local_pages)
{
	const uint32_t min = fl_align(d->rt.free_list_min_pages);
	const uint32_t max = min * 2;
	const uint64_t bytes = ((uint64_t)max * 4 + 4095) & ~4095ull;
	int err;

	memset(e, 0, sizeof(*e));
	if ((err = vm_create(fd, &e->vm)))
		return err;
	if ((err = bo_new(d, fd, e->vm, DRM_PVR_HEAP_GENERAL, bytes, DRM_PVR_BO_PM_FW_PROTECT, &e->fl_bo)))
		return err;
	if ((err = bo_new(d, fd, e->vm, DRM_PVR_HEAP_GENERAL, 1 << 20, 0, &e->mem)))
		return err;
	uint32_t lp = local_pages ? local_pages : max;

	if ((err = freelist_create(fd, e->vm, e->fl_bo.va, lp, max, lp < max ? 4 : 0, 0, &e->fl[0])))
		return err;
	return freelist_create(fd, e->vm, e->fl_bo.va, max, max, 0, 0, &e->fl[1]);
}

void rt_env_fini(int fd, struct rt_env *e)
{
	for (int i = 0; i < 2; i++)
		if (e->fl[i])
			freelist_destroy(fd, e->fl[i]);
	bo_free(fd, &e->mem);
	bo_free(fd, &e->fl_bo);
	if (e->vm)
		vm_destroy(fd, e->vm);
}

void rt_args(const struct rt_env *e, struct drm_pvr_ioctl_create_hwrt_dataset_args *a)
{
	const uint64_t m = e->mem.va, K = 64 << 10;

	memset(a, 0, sizeof(*a));
	a->geom_data_args.tpc_dev_addr = m;
	a->geom_data_args.tpc_size = K;
	a->geom_data_args.tpc_stride = 0;
	a->geom_data_args.vheap_table_dev_addr = m + 1 * K;
	a->geom_data_args.rtc_dev_addr = m + 2 * K;
	for (int i = 0; i < 2; i++) {
		a->rt_data_args[i].pm_mlist_dev_addr = m + (3 + 3 * i) * K;
		a->rt_data_args[i].macrotile_array_dev_addr = m + (4 + 3 * i) * K;
		a->rt_data_args[i].region_header_dev_addr = m + (5 + 3 * i) * K;
	}
	a->free_list_handles[0] = e->fl[0];
	a->free_list_handles[1] = e->fl[1];
	a->width = 256;
	a->height = 256;
	a->samples = 1;
	a->layers = 1;
	a->region_header_size = K;
}

enum result t_hwrt(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	struct rt_env e;
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;

	SETUP(rt_env_init(d, d->fd, &e, 0));
	rt_args(&e, &a);
	if (EXPECT_OK(r, hwrt_create(d->fd, &a)) == 0)
		EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
	for (uint32_t s = 1; s <= 8; s *= 2) {
		rt_args(&e, &a);
		a.samples = s;
		a.layers = s;
		if (EXPECT_OK(r, hwrt_create(d->fd, &a)) == 0)
			EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
	}
	rt_args(&e, &a);
	a.samples = 16;
	EXPECT_ERR(r, hwrt_create(d->fd, &a), EINVAL);
	rt_args(&e, &a);
	a.free_list_handles[0] = BAD;
	EXPECT_ERR(r, hwrt_create(d->fd, &a), EINVAL);
	rt_args(&e, &a);
	a.free_list_handles[1] = BAD;
	EXPECT_ERR(r, hwrt_create(d->fd, &a), EINVAL);

	/* a local free list below the minimum size */
	const uint32_t min = fl_align(d->rt.free_list_min_pages);
	uint32_t tiny;

	if (min > 4 && freelist_create(d->fd, e.vm, e.fl_bo.va, 4, min * 2, 4, 0, &tiny) == 0) {
		rt_args(&e, &a);
		a.free_list_handles[0] = tiny;
		EXPECT_ERR(r, hwrt_create(d->fd, &a), EINVAL);
		EXPECT_OK(r, freelist_destroy(d->fd, tiny));
	}

	/* destroy */
	EXPECT_ERR(r, hwrt_destroy(d->fd, BAD), EINVAL);
	rt_args(&e, &a);
	SETUP(hwrt_create(d->fd, &a));
	struct drm_pvr_ioctl_destroy_hwrt_dataset_args da = { .handle = a.handle, ._padding_4 = 1 };

	EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_DESTROY_HWRT_DATASET, &da), EINVAL);
	EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
	EXPECT_ERR(r, hwrt_destroy(d->fd, a.handle), EINVAL);

	/* free lists destroyed before the dataset that uses them */
	rt_args(&e, &a);
	SETUP(hwrt_create(d->fd, &a));
	uint32_t h = a.handle;

	EXPECT_OK(r, freelist_destroy(d->fd, e.fl[0]));
	EXPECT_OK(r, freelist_destroy(d->fd, e.fl[1]));
	e.fl[0] = e.fl[1] = 0;
	EXPECT_OK(r, hwrt_destroy(d->fd, h));

	/* several datasets sharing the free lists, left for fd close to clean up */
	rt_env_fini(d->fd, &e);
	SETUP(rt_env_init(d, d->fd, &e, 0));
	for (int i = 0; i < 8; i++) {
		rt_args(&e, &a);
		EXPECT_OK(r, hwrt_create(d->fd, &a));
	}
	rt_env_fini(d->fd, &e);
	return R_PASS;
}

/* ------------------------------------------------------------ submit validation */
enum result t_submit_inval(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	struct rt_env e;
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;
	uint32_t ctx[3];
	struct streams s;

	SETUP(rt_env_init(d, d->fd, &e, 0));
	rt_args(&e, &a);
	SETUP(hwrt_create(d->fd, &a));
	for (uint32_t t = 0; t < 3; t++)
		SETUP(ctx_create_zero(d, d->fd, t, 0, e.vm, &ctx[t]));
	const uint32_t RC = ctx[DRM_PVR_CTX_TYPE_RENDER], CC = ctx[DRM_PVR_CTX_TYPE_COMPUTE],
		       TC = ctx[DRM_PVR_CTX_TYPE_TRANSFER_FRAG];
	struct drm_pvr_hwrt_data_ref rt = { .set_handle = a.handle, .data_index = 0 };

	/* the stream lengths, measured without running anything */
	int pe = streams_probe(d, d->fd, CC, TC, RC, rt, &s);

	EXPECT(r, pe == 0, "stream length probe: %s", errname(pe));
	snprintf(r->detail, sizeof(r->detail), "streams: geom %u, frag %u, compute %u, transfer %u bytes",
		 s.len[DRM_PVR_JOB_TYPE_GEOMETRY], s.len[DRM_PVR_JOB_TYPE_FRAGMENT],
		 s.len[DRM_PVR_JOB_TYPE_COMPUTE], s.len[DRM_PVR_JOB_TYPE_TRANSFER_FRAG]);

	/*
	 * Every case below must be refused. A job that is accepted by mistake
	 * would run all-zero registers, so each array ends with a job whose
	 * stream pointer faults: whatever happens to the earlier jobs, the
	 * whole submission fails before anything is queued.
	 */
	static uint8_t buf[8192];
	struct drm_pvr_job j[2];
	const struct drm_pvr_job guard = {
		.type = DRM_PVR_JOB_TYPE_COMPUTE, .context_handle = CC,
		.cmd_stream = 16, .cmd_stream_len = 64, .sync_ops = NO_SYNC_OPS,
	};
#define JOB(t, c, len) ((struct drm_pvr_job){ .type = (t), .context_handle = (c), \
	.cmd_stream = (uint64_t)(uintptr_t)buf, .cmd_stream_len = (len), .sync_ops = NO_SYNC_OPS })
#define SUBMIT1(job, err)                                                       \
	do {                                                                    \
		j[0] = (job);                                                   \
		j[1] = guard;                                                   \
		EXPECT_ERR(r, submit(d->fd, j, 2), err);                        \
	} while (0)

	const uint32_t cl = s.len[DRM_PVR_JOB_TYPE_COMPUTE];

	if (cl) {
		stream_fill_zero(d, DRM_PVR_JOB_TYPE_COMPUTE, cl, buf, sizeof(buf));
		/* the reference: a correct job, then the guard (EFAULT) */
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, stream_size(d, DRM_PVR_JOB_TYPE_COMPUTE, cl)), EFAULT);
		const uint32_t csz = stream_size(d, DRM_PVR_JOB_TYPE_COMPUTE, cl);
		struct drm_pvr_job jb;

		jb = JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, csz);
		jb.cmd_stream = 0;
		SUBMIT1(jb, EINVAL);
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, 0), EINVAL);
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, BAD, csz), EINVAL);
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, RC, csz), EINVAL);
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, TC, csz), EINVAL);
		SUBMIT1(JOB(7, CC, csz), EINVAL);
		jb = JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, csz);
		jb.flags = 1u << 7;
		SUBMIT1(jb, EINVAL);
		jb = JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, csz);
		jb.hwrt = rt;
		SUBMIT1(jb, EINVAL);
		jb = JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, csz);
		jb.cmd_stream = 16;
		SUBMIT1(jb, EFAULT);
		/* no sync ops, but a stride below one op: the stride is checked first */
		jb = JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, csz);
		jb.sync_ops.stride = 0;
		SUBMIT1(jb, EINVAL);
		/* stream framing */
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, 4), EINVAL);
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, cl - 4), EINVAL);
		((uint32_t *)buf)[1] = 1;
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, csz), EINVAL);
		((uint32_t *)buf)[1] = 0;
		((uint32_t *)buf)[0] = csz + 8;
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, csz), EINVAL);
		/* an extension header of an unknown type */
		stream_fill_zero(d, DRM_PVR_JOB_TYPE_COMPUTE, cl, buf, sizeof(buf));
		((uint32_t *)buf)[cl / 4] = 7u << 29;
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, cl + 4), EINVAL);
		/* an extension header with an unknown bit */
		((uint32_t *)buf)[cl / 4] = 1u << 20;
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_COMPUTE, CC, cl + 4), EINVAL);
		stream_fill_zero(d, DRM_PVR_JOB_TYPE_COMPUTE, cl, buf, sizeof(buf));

		/* the job array itself */
		struct drm_pvr_ioctl_submit_jobs_args sa = { .jobs = { .stride = sizeof(j[0]), .count = 0,
								       .array = (uint64_t)(uintptr_t)j } };

		EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &sa), EINVAL);
		j[0] = guard;
		sa.jobs.count = 1;
		sa.jobs.stride = 8;
		EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &sa), EINVAL);
		sa.jobs.array = 16;
		sa.jobs.stride = sizeof(j[0]);
		EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &sa), EFAULT);
		/*
		 * a larger stride with a non-zero tail, far past the end of the
		 * structure: newer drivers have more fields than this header
		 */
		static uint8_t big[2][sizeof(struct drm_pvr_job) + 256];

		memset(big, 0, sizeof(big));
		memcpy(big[0], &guard, sizeof(guard));
		big[0][sizeof(big[0]) - 1] = 1;
		sa.jobs = (struct drm_pvr_obj_array){ .stride = sizeof(big[0]), .count = 1,
						      .array = (uint64_t)(uintptr_t)big };
		EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &sa), E2BIG);
		/* a larger stride with a zero tail is accepted (and the guard faults) */
		big[0][sizeof(big[0]) - 1] = 0;
		EXPECT_ERR(r, xioctl(d->fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &sa), EFAULT);
	}

	const uint32_t tl = s.len[DRM_PVR_JOB_TYPE_TRANSFER_FRAG];

	if (tl) {
		stream_fill_zero(d, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, tl, buf, sizeof(buf));
		const uint32_t tsz = stream_size(d, DRM_PVR_JOB_TYPE_TRANSFER_FRAG, tl);
		struct drm_pvr_job jb = JOB(DRM_PVR_JOB_TYPE_TRANSFER_FRAG, TC, tsz);

		SUBMIT1(jb, EFAULT);
		jb.flags = 2;
		SUBMIT1(jb, EINVAL);
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_TRANSFER_FRAG, CC, tsz), EINVAL);
		/* transfer streams have no extension */
		SUBMIT1(JOB(DRM_PVR_JOB_TYPE_TRANSFER_FRAG, TC, tsz + 4), EINVAL);
	}

	const uint32_t gl = s.len[DRM_PVR_JOB_TYPE_GEOMETRY];

	if (gl) {
		stream_fill_zero(d, DRM_PVR_JOB_TYPE_GEOMETRY, gl, buf, sizeof(buf));
		const uint32_t gsz = stream_size(d, DRM_PVR_JOB_TYPE_GEOMETRY, gl);
		struct drm_pvr_job jb = JOB(DRM_PVR_JOB_TYPE_GEOMETRY, RC, gsz);

		jb.hwrt = rt;
		SUBMIT1(jb, EFAULT);
		jb.hwrt = (struct drm_pvr_hwrt_data_ref){ 0 };
		SUBMIT1(jb, EINVAL);                                    /* no dataset */
		jb.hwrt = (struct drm_pvr_hwrt_data_ref){ .set_handle = BAD };
		SUBMIT1(jb, EINVAL);
		jb.hwrt = (struct drm_pvr_hwrt_data_ref){ .set_handle = a.handle, .data_index = 2 };
		SUBMIT1(jb, EINVAL);
		jb.hwrt = rt;
		jb.flags = 1u << 3;
		SUBMIT1(jb, EINVAL);
		jb.flags = 0;
		jb.context_handle = CC;
		SUBMIT1(jb, EINVAL);
	}

	const uint32_t fl = s.len[DRM_PVR_JOB_TYPE_FRAGMENT];

	if (fl) {
		stream_fill_zero(d, DRM_PVR_JOB_TYPE_FRAGMENT, fl, buf, sizeof(buf));
		const uint32_t fsz = stream_size(d, DRM_PVR_JOB_TYPE_FRAGMENT, fl);
		struct drm_pvr_job jb = JOB(DRM_PVR_JOB_TYPE_FRAGMENT, RC, fsz);

		jb.hwrt = rt;
		SUBMIT1(jb, EFAULT);
		jb.hwrt = (struct drm_pvr_hwrt_data_ref){ 0 };
		SUBMIT1(jb, EINVAL);
		jb.hwrt = rt;
		jb.flags = 1u << 8;
		SUBMIT1(jb, EINVAL);
		jb.flags = 0;
		jb.context_handle = TC;
		SUBMIT1(jb, EINVAL);
	}
#undef SUBMIT1
#undef JOB
	for (uint32_t t = 0; t < 3; t++)
		ctx_destroy(d->fd, ctx[t]);
	hwrt_destroy(d->fd, a.handle);
	rt_env_fini(d->fd, &e);
	return R_PASS;
}

/* ------------------------------------------------------------ sync ops */
enum result t_syncobj(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	uint32_t vm, cc, tc, so, so2;
	struct streams s;
	static uint8_t buf[8192];

	SETUP(vm_create(d->fd, &vm));
	SETUP(ctx_create_zero(d, d->fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, vm, &cc));
	SETUP(ctx_create_zero(d, d->fd, DRM_PVR_CTX_TYPE_TRANSFER_FRAG, 0, vm, &tc));
	SETUP(streams_probe(d, d->fd, cc, tc, 0, (struct drm_pvr_hwrt_data_ref){ 0 }, &s));
	SETUP(syncobj_create(d->fd, false, &so));
	SETUP(syncobj_create(d->fd, true, &so2));
	const uint32_t cl = s.len[DRM_PVR_JOB_TYPE_COMPUTE];

	if (!cl)
		return R_SKIP;
	stream_fill_zero(d, DRM_PVR_JOB_TYPE_COMPUTE, cl, buf, sizeof(buf));
	const uint32_t csz = stream_size(d, DRM_PVR_JOB_TYPE_COMPUTE, cl);

	/*
	 * Sync ops are checked after every job of the array is built, so a
	 * trailing guard job cannot protect these cases: an op accepted by
	 * mistake would run an all-zero compute job. The cases are chosen so a
	 * correct driver refuses each one in pvr_check_sync_op or the syncobj
	 * lookup.
	 */
	struct case_ { struct drm_pvr_sync_op op; const char *what; } cases[] = {
		{ { .handle = so, .flags = 1u << 5 }, "unknown flag" },
		{ { .handle = so, .flags = 2 }, "unknown handle type" },
		{ { .handle = so, .flags = 0xf }, "handle type 15" },
		{ { .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL, .value = 1 }, "binary syncobj with a point" },
		{ { .handle = BAD, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL }, "signal of a missing syncobj" },
		{ { .handle = BAD, .flags = DRM_PVR_SYNC_OP_FLAG_WAIT }, "wait on a missing syncobj" },
		{ { .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_WAIT }, "wait on a syncobj without a fence" },
	};
	for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		struct drm_pvr_job j = {
			.type = DRM_PVR_JOB_TYPE_COMPUTE, .context_handle = cc,
			.cmd_stream = (uint64_t)(uintptr_t)buf, .cmd_stream_len = csz,
			.sync_ops = DRM_PVR_OBJ_ARRAY(1, &cases[i].op),
		};
		int e = submit(d->fd, &j, 1);

		r->checks++;
		if (e == 0) {
			check_fail(r, __FILE__, __LINE__, "sync op '%s' accepted: an all-zero job ran",
				   cases[i].what);
			syncobj_wait(d->fd, so2, (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull);
		}
	}
	/* a sync op array with a stride below the struct */
	struct drm_pvr_sync_op op = { .handle = so2, .flags = DRM_PVR_SYNC_OP_FLAG_WAIT };
	struct drm_pvr_job j = {
		.type = DRM_PVR_JOB_TYPE_COMPUTE, .context_handle = cc,
		.cmd_stream = (uint64_t)(uintptr_t)buf, .cmd_stream_len = csz,
		.sync_ops = { .stride = 4, .count = 1, .array = (uint64_t)(uintptr_t)&op },
	};
	struct drm_pvr_job jj[2] = { j, { .type = DRM_PVR_JOB_TYPE_COMPUTE, .context_handle = cc,
					  .cmd_stream = 16, .cmd_stream_len = 64,
					  .sync_ops = NO_SYNC_OPS } };

	EXPECT_ERR(r, submit(d->fd, jj, 2), EINVAL);
	syncobj_destroy(d->fd, so);
	syncobj_destroy(d->fd, so2);
	ctx_destroy(d->fd, cc);
	ctx_destroy(d->fd, tc);
	vm_destroy(d->fd, vm);
	return R_PASS;
}
