// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * The rest of the UAPI plan: CPU mappings across fork() and partial munmap
 * (2.2), mappings over the static data areas and a heap mapped to its last
 * page (2.3), and the context call stack address (2.4). Nothing runs on the
 * GPU.
 */
#include "lfwt.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

/* ------------------------------------------------------------ 2.2 */
/*
 * A CPU-mapped BO across fork(): the child sees the parent's data, writes
 * into the shared mapping and exits (or is killed) with the mapping and its
 * copy of the fd alive; the parent sees the child's write, and can still
 * close the handle and unmap. Then a 4-page mapping unmapped in the middle,
 * an mremap() of the rest, and a remap of the same BO.
 */
enum result t_bo_map(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	const size_t pg = (size_t)sysconf(_SC_PAGESIZE), size = 4 * pg;
	uint32_t h;
	uint8_t *m;

	SETUP(bo_create(d->fd, size, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &h));
	SETUP(bo_mmap(d->fd, h, size, (void **)&m));
	memset(m, 0x11, size);

	for (int kill_child = 0; kill_child < 2; kill_child++) {
		fflush(nullptr);
		pid_t pid = fork();

		if (pid == 0) {
			int ok = m[0] == 0x11 && m[size - 1] == 0x11;

			m[pg] = (uint8_t)(0x22 + kill_child);
			if (kill_child)
				raise(SIGKILL);
			_exit(ok ? 0 : 1);
		}
		int s = 0;

		EXPECT(r, pid > 0 && waitpid(pid, &s, 0) == pid, "fork/wait");
		if (!kill_child)
			EXPECT(r, WIFEXITED(s) && WEXITSTATUS(s) == 0, "the child did not see the parent's data");
		EXPECT(r, m[pg] == 0x22 + kill_child, "the child's write through the shared mapping is lost: 0x%02x",
		       m[pg]);
	}
	/* the handle closed while mapped: the mapping keeps the memory */
	EXPECT_OK(r, gem_close(d->fd, h));
	EXPECT(r, m[0] == 0x11, "mapping changed after GEM_CLOSE");
	m[0] = 0x33;
	EXPECT_OK(r, munmap(m, size) ? -errno : 0);

	/* partial munmap */
	SETUP(bo_create(d->fd, size, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &h));
	SETUP(bo_mmap(d->fd, h, size, (void **)&m));
	memset(m, 0x44, size);
	EXPECT_OK(r, munmap(m + pg, pg) ? -errno : 0);
	EXPECT(r, m[0] == 0x44 && m[2 * pg] == 0x44 && m[size - 1] == 0x44,
	       "pages around a partial munmap changed");
	m[2 * pg] = 0x55;
	/* the tail moved elsewhere */
	void *tail = mremap(m + 2 * pg, 2 * pg, 2 * pg, MREMAP_MAYMOVE);

	if (EXPECT(r, tail != MAP_FAILED, "mremap of a BO mapping: %s", strerror(errno))) {
		EXPECT(r, ((uint8_t *)tail)[0] == 0x55, "mremap lost the data");
		munmap(tail, 2 * pg);
	}
	munmap(m, pg);
	/* the same BO mapped again sees every write */
	uint8_t *m2;

	if (EXPECT_OK(r, bo_mmap(d->fd, h, size, (void **)&m2)) == 0) {
		EXPECT(r, m2[0] == 0x44 && m2[2 * pg] == 0x55, "a new mapping does not see the old writes");
		munmap(m2, size);
	}
	EXPECT_OK(r, gem_close(d->fd, h));
	snprintf(r->detail, sizeof(r->detail), "fork with a live mapping (exit and SIGKILL), partial munmap, mremap");
	return R_PASS;
}

/* ------------------------------------------------------------ 2.3 */
/* Map one BO repeatedly over [start, end) of `vm`; the number of maps, or -errno. */
static int fill_range(int fd, uint32_t vm, uint32_t bo, uint64_t bo_size, uint64_t start, uint64_t end,
		      uint64_t pg)
{
	int n = 0;

	for (uint64_t va = start; va < end; n++) {
		uint64_t len = end - va < bo_size ? end - va : bo_size;

		len &= ~(pg - 1);
		if (!len)
			break;
		int e = vm_map(fd, vm, va, bo, 0, len);

		if (e)
			return e;
		va += len;
	}
	return n;
}

/*
 * A user BO mapped over each static data area (the UAPI does not say whether
 * that is allowed: the result is recorded, and an accepted map must unmap
 * cleanly). Then the smallest heap mapped from its first free page to its
 * last: the next page past the end is refused, every page table level of the
 * heap exists, and unmapping everything works.
 */
enum result t_vm_heaps(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	char det[200] = "";
	uint32_t vm, accepted = 0, refused = 0;

	SETUP(vm_create(d->fd, &vm));
	for (uint32_t i = 0; i < d->nsda; i++) {
		const struct drm_pvr_static_data_area *a = &d->sda[i];

		if (!a->size || a->location_heap_id >= d->nheaps)
			continue;
		const uint64_t pg = dev_page_size(d, a->location_heap_id);
		const uint64_t va = (d->heaps[a->location_heap_id].base + a->offset) & ~(pg - 1);
		const uint64_t len = ((uint64_t)a->size + (a->offset & (pg - 1)) + pg - 1) & ~(pg - 1);
		uint32_t bo;

		if (EXPECT_OK(r, bo_create(d->fd, len, 0, &bo)))
			continue;
		int e = vm_map(d->fd, vm, va, bo, 0, len);

		r->checks++;
		if (e == 0) {
			accepted++;
			EXPECT_OK(r, vm_unmap(d->fd, vm, va, len));
		} else {
			refused++;
			EXPECT(r, e == -EINVAL || e == -EBUSY || e == -EEXIST,
			       "map over static area %u: %s", a->area_usage, errname(e));
		}
		if (lfwt_trace)
			fprintf(stderr, "  static area %u (heap %u +0x%llx): %s\n", a->area_usage,
				a->location_heap_id, (unsigned long long)a->offset, e ? errname(e) : "accepted");
		gem_close(d->fd, bo);
	}
	snprintf(det, sizeof(det), "maps over static areas: %u accepted, %u refused", accepted, refused);

	/* the smallest present heap, up to 256 MiB */
	int hsel = -1;

	for (uint32_t i = 0; i < d->nheaps; i++)
		if (d->heaps[i].size && d->heaps[i].size <= (256ull << 20) &&
		    (hsel < 0 || d->heaps[i].size < d->heaps[hsel].size))
			hsel = (int)i;
	if (hsel >= 0) {
		const uint64_t pg = dev_page_size(d, (uint32_t)hsel);
		const uint64_t end = d->heaps[hsel].base + d->heaps[hsel].size;
		const uint64_t start = d->va_next[hsel];
		uint64_t chunk = (end - start) / 32;
		uint32_t bo;

		chunk = chunk < pg ? pg : (chunk & ~(pg - 1));
		if (chunk > (16ull << 20))
			chunk = 16ull << 20;
		if (EXPECT_OK(r, bo_create(d->fd, chunk, 0, &bo)) == 0) {
			uint32_t vm2;

			SETUP(vm_create(d->fd, &vm2));
			int n = fill_range(d->fd, vm2, bo, chunk, start, end, pg);

			EXPECT(r, n > 0, "mapping heap %d to its end: %s", hsel, errname(n < 0 ? n : -ENOSPC));
			/* nothing fits past the end */
			EXPECT_ERR(r, vm_map(d->fd, vm2, end, bo, 0, pg), EINVAL);
			EXPECT_ERR(r, vm_map(d->fd, vm2, end - pg, bo, 0, 2 * pg), EINVAL);
			/* the whole heap unmapped mapping by mapping */
			uint32_t unmapped = 0;

			for (uint64_t va = start; n > 0 && va < end;) {
				uint64_t len = end - va < chunk ? (end - va) & ~(pg - 1) : chunk;

				if (!len)
					break;
				if (EXPECT_OK(r, vm_unmap(d->fd, vm2, va, len)))
					break;
				unmapped++;
				va += len;
			}
			EXPECT(r, n < 0 || unmapped == (uint32_t)n, "%u of %d mappings unmapped", unmapped, n);
			EXPECT_OK(r, vm_destroy(d->fd, vm2));
			gem_close(d->fd, bo);
			size_t l = strlen(det);

			snprintf(det + l, sizeof(det) - l, "; heap %d (%llu KiB) filled with %d maps", hsel,
				 (unsigned long long)((end - start) >> 10), n);
		}
	}
	EXPECT_OK(r, vm_destroy(d->fd, vm));
	snprintf(r->detail, sizeof(r->detail), "%s", det);
	return R_PASS;
}

/* ------------------------------------------------------------ 2.4 */
/*
 * The call stack address: render contexts take it (it seeds the geometry
 * call stack pointer); compute and transfer contexts must refuse a non-zero
 * one. Any address is accepted for render: the kernel does not check it.
 */
enum result t_ctx_callstack(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	uint32_t vm;
	static uint32_t state[1024];

	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_RENDER));
	SETUP(ctx_probe_static_len(d, DRM_PVR_CTX_TYPE_COMPUTE));
	SETUP(vm_create(d->fd, &vm));
	const uint64_t addrs[] = { 0x1000, d->heaps[DRM_PVR_HEAP_GENERAL].base + 0x10000, ~0ull & ~0xfffull };

	for (uint32_t type = 0; type < 3; type++) {
		const uint32_t len = type < 2 ? d->static_len[type] : 0;

		memset(state, 0, sizeof(state));
		if (len)
			state[0] = len;
		for (size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++) {
			struct drm_pvr_ioctl_create_context_args a = {
				.type = type, .priority = DRM_PVR_CTX_PRIORITY_NORMAL,
				.static_context_state = len ? (uint64_t)(uintptr_t)state : 0,
				.static_context_state_len = len, .vm_context_handle = vm,
				.callstack_addr = addrs[i],
			};
			int e = xioctl(d->fd, DRM_IOCTL_PVR_CREATE_CONTEXT, &a);

			if (type == DRM_PVR_CTX_TYPE_RENDER) {
				if (EXPECT(r, e == 0, "render context, call stack 0x%llx: %s",
					   (unsigned long long)addrs[i], errname(e)))
					EXPECT_OK(r, ctx_destroy(d->fd, a.handle));
			} else {
				EXPECT(r, e == -EINVAL, "%s context with call stack 0x%llx: %s, expected EINVAL",
				       type == DRM_PVR_CTX_TYPE_COMPUTE ? "compute" : "transfer",
				       (unsigned long long)addrs[i], errname(e));
				if (e == 0)
					ctx_destroy(d->fd, a.handle);
			}
		}
	}
	EXPECT_OK(r, vm_destroy(d->fd, vm));
	snprintf(r->detail, sizeof(r->detail), "call stack address on every context type");
	return R_PASS;
}
