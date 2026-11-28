// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/* Thin wrappers over the powervr DRM UAPI, the device query and the kernel log. */
#include "lfwt.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/sync_file.h>

int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r == -1 ? -errno : 0;
}

uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

const char *errname(int err)
{
	static thread_local char buf[32];

	if (err >= 0) {
		snprintf(buf, sizeof(buf), "%d (success)", err);
		return buf;
	}
	switch (-err) {
	case EINVAL: return "EINVAL";
	case ENOENT: return "ENOENT";
	case EFAULT: return "EFAULT";
	case ENOMEM: return "ENOMEM";
	case EACCES: return "EACCES";
	case EPERM: return "EPERM";
	case EBUSY: return "EBUSY";
	case E2BIG: return "E2BIG";
	case ETIME: return "ETIME";
	case ETIMEDOUT: return "ETIMEDOUT";
	case EIO: return "EIO";
	case ENODEV: return "ENODEV";
	case ENOSPC: return "ENOSPC";
	case ENOTTY: return "ENOTTY";
	case EOPNOTSUPP: return "EOPNOTSUPP";
	case ECANCELED: return "ECANCELED";
	case EBADF: return "EBADF";
	default:
		snprintf(buf, sizeof(buf), "errno %d", -err);
		return buf;
	}
}

/* ------------------------------------------------------------ device */
static bool is_powervr(int fd)
{
	char name[32] = { 0 };
	struct drm_version v = { .name = name, .name_len = sizeof(name) - 1 };

	return xioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && strcmp(name, "powervr") == 0;
}

int pvr_query(int fd, uint32_t type, void *ptr, uint32_t *size)
{
	struct drm_pvr_ioctl_dev_query_args a = {
		.type = type, .size = *size, .pointer = (uint64_t)(uintptr_t)ptr,
	};
	int e = xioctl(fd, DRM_IOCTL_PVR_DEV_QUERY, &a);

	*size = a.size;
	return e;
}

static int query_all(struct dev *d)
{
	struct drm_pvr_dev_query_gpu_info gi = { 0 };
	uint32_t sz = sizeof(gi);
	int e;

	if ((e = pvr_query(d->fd, DRM_PVR_DEV_QUERY_GPU_INFO_GET, &gi, &sz)))
		return e;
	d->gpu_id = gi.gpu_id;
	d->phantoms = gi.num_phantoms;

	sz = sizeof(d->rt);
	if ((e = pvr_query(d->fd, DRM_PVR_DEV_QUERY_RUNTIME_INFO_GET, &d->rt, &sz)))
		return e;

	struct drm_pvr_dev_query_heap_info hi = {
		.heaps = DRM_PVR_OBJ_ARRAY(MAX_HEAPS, d->heaps),
	};
	sz = sizeof(hi);
	if ((e = pvr_query(d->fd, DRM_PVR_DEV_QUERY_HEAP_INFO_GET, &hi, &sz)))
		return e;
	d->nheaps = hi.heaps.count < MAX_HEAPS ? hi.heaps.count : MAX_HEAPS;

	struct drm_pvr_dev_query_static_data_areas sa = {
		.static_data_areas = DRM_PVR_OBJ_ARRAY(MAX_SDA, d->sda),
	};
	sz = sizeof(sa);
	if ((e = pvr_query(d->fd, DRM_PVR_DEV_QUERY_STATIC_DATA_AREAS_GET, &sa, &sz)))
		return e;
	d->nsda = sa.static_data_areas.count < MAX_SDA ? sa.static_data_areas.count : MAX_SDA;

	struct drm_pvr_dev_query_quirks q = {
		.quirks = (uint64_t)(uintptr_t)d->quirks, .count = MAX_QUIRKS,
	};
	sz = sizeof(q);
	if ((e = pvr_query(d->fd, DRM_PVR_DEV_QUERY_QUIRKS_GET, &q, &sz)))
		return e;
	d->nquirks = q.count < MAX_QUIRKS ? q.count : MAX_QUIRKS;
	d->musthave = q.musthave_count;

	struct drm_pvr_dev_query_enhancements en = {
		.enhancements = (uint64_t)(uintptr_t)d->enh, .count = MAX_QUIRKS,
	};
	sz = sizeof(en);
	if ((e = pvr_query(d->fd, DRM_PVR_DEV_QUERY_ENHANCEMENTS_GET, &en, &sz)))
		return e;
	d->nenh = en.count < MAX_QUIRKS ? en.count : MAX_QUIRKS;

	struct drm_pvr_dev_query_fw_info fi = { 0 };
	sz = sizeof(fi);
	if (pvr_query(d->fd, DRM_PVR_DEV_QUERY_FW_INFO_GET, &fi, &sz) == 0) {
		d->has_fw_info = true;
		d->fw_major = fi.major_version;
		d->fw_minor = fi.minor_version;
	}

	/* VA allocation starts above every static data area of the heap. */
	for (uint32_t h = 0; h < d->nheaps; h++) {
		uint64_t start = d->heaps[h].base;
		uint64_t pg = dev_page_size(d, h);

		for (uint32_t i = 0; i < d->nsda; i++) {
			const struct drm_pvr_static_data_area *s = &d->sda[i];

			if (s->size && s->location_heap_id == h) {
				uint64_t end = d->heaps[h].base + s->offset + s->size;

				if (end > start)
					start = end;
			}
		}
		d->va_next[h] = (start + pg - 1) & ~(pg - 1);
	}
	return 0;
}

enum result dev_open(struct dev *d, const char *path)
{
	memset(d, 0, sizeof(*d));
	d->fd = -1;
	if (path) {
		d->fd = open(path, O_RDWR | O_CLOEXEC);
		if (d->fd < 0) {
			fprintf(stderr, "linuxfwtest: %s: %s\n", path, strerror(errno));
			return R_SETUP;
		}
		if (!is_powervr(d->fd)) {
			fprintf(stderr, "linuxfwtest: %s is not a powervr device\n", path);
			close(d->fd);
			return R_SETUP;
		}
		snprintf(d->path, sizeof(d->path), "%s", path);
	} else {
		for (int i = 128; i < 192 && d->fd < 0; i++) {
			char p[64];
			int fd;

			snprintf(p, sizeof(p), "/dev/dri/renderD%d", i);
			fd = open(p, O_RDWR | O_CLOEXEC);
			if (fd < 0)
				continue;
			if (is_powervr(fd)) {
				d->fd = fd;
				snprintf(d->path, sizeof(d->path), "%s", p);
			} else {
				close(fd);
			}
		}
		if (d->fd < 0) {
			fprintf(stderr, "linuxfwtest: no powervr render node in /dev/dri\n");
			return R_SKIP;
		}
	}
	int e = query_all(d);

	if (e) {
		fprintf(stderr, "linuxfwtest: device query failed: %s\n", errname(e));
		close(d->fd);
		d->fd = -1;
		return R_SETUP;
	}
	return R_PASS;
}

void dev_close(struct dev *d)
{
	if (d->fd >= 0)
		close(d->fd);
	d->fd = -1;
}

int dev_fd(const struct dev *d)
{
	int fd = open(d->path, O_RDWR | O_CLOEXEC);

	return fd < 0 ? -errno : fd;
}

uint32_t dev_page_size(const struct dev *d, uint32_t heap)
{
	uint32_t pg = heap < d->nheaps ? 1u << d->heaps[heap].page_size_log2 : 4096;
	uint32_t host = (uint32_t)sysconf(_SC_PAGESIZE);

	return pg > host ? pg : host;
}

bool dev_has_quirk(const struct dev *d, uint32_t q)
{
	for (uint32_t i = 0; i < d->nquirks; i++)
		if (d->quirks[i] == q)
			return true;
	return false;
}

uint64_t va_alloc(struct dev *d, uint32_t heap, uint64_t size)
{
	if (heap >= d->nheaps || !d->heaps[heap].size)
		return 0;
	uint64_t pg = dev_page_size(d, heap);
	uint64_t va = d->va_next[heap];
	uint64_t end = d->heaps[heap].base + d->heaps[heap].size;

	size = (size + pg - 1) & ~(pg - 1);
	if (va + size > end)
		return 0;
	d->va_next[heap] = va + size;
	return va;
}

int heap_of(const struct dev *d, uint64_t va, uint64_t size)
{
	for (uint32_t h = 0; h < d->nheaps; h++) {
		const struct drm_pvr_heap *hp = &d->heaps[h];

		if (hp->size && va >= hp->base && va + size <= hp->base + hp->size)
			return (int)h;
	}
	return -1;
}

/* ------------------------------------------------------------ objects */
int bo_create(int fd, uint64_t size, uint64_t flags, uint32_t *handle)
{
	struct drm_pvr_ioctl_create_bo_args a = { .size = size, .flags = flags };
	int e = xioctl(fd, DRM_IOCTL_PVR_CREATE_BO, &a);

	if (!e)
		*handle = a.handle;
	return e;
}

int bo_mmap(int fd, uint32_t handle, size_t size, void **map)
{
	struct drm_pvr_ioctl_get_bo_mmap_offset_args a = { .handle = handle };
	int e = xioctl(fd, DRM_IOCTL_PVR_GET_BO_MMAP_OFFSET, &a);

	if (e)
		return e;
	void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)a.offset);

	if (p == MAP_FAILED)
		return -errno;
	*map = p;
	return 0;
}

int gem_close(int fd, uint32_t handle)
{
	struct drm_gem_close a = { .handle = handle };

	return xioctl(fd, DRM_IOCTL_GEM_CLOSE, &a);
}

int vm_create(int fd, uint32_t *handle)
{
	struct drm_pvr_ioctl_create_vm_context_args a = { 0 };
	int e = xioctl(fd, DRM_IOCTL_PVR_CREATE_VM_CONTEXT, &a);

	if (!e)
		*handle = a.handle;
	return e;
}

int vm_destroy(int fd, uint32_t handle)
{
	struct drm_pvr_ioctl_destroy_vm_context_args a = { .handle = handle };

	return xioctl(fd, DRM_IOCTL_PVR_DESTROY_VM_CONTEXT, &a);
}

int vm_map(int fd, uint32_t vm, uint64_t va, uint32_t bo, uint64_t offset, uint64_t size)
{
	struct drm_pvr_ioctl_vm_map_args a = {
		.vm_context_handle = vm, .device_addr = va, .handle = bo,
		.offset = offset, .size = size,
	};

	return xioctl(fd, DRM_IOCTL_PVR_VM_MAP, &a);
}

int vm_unmap(int fd, uint32_t vm, uint64_t va, uint64_t size)
{
	struct drm_pvr_ioctl_vm_unmap_args a = {
		.vm_context_handle = vm, .device_addr = va, .size = size,
	};

	return xioctl(fd, DRM_IOCTL_PVR_VM_UNMAP, &a);
}

int ctx_create(int fd, uint32_t type, int32_t prio, uint32_t vm, const void *state,
	       uint32_t state_len, uint32_t *handle)
{
	struct drm_pvr_ioctl_create_context_args a = {
		.type = type, .priority = prio,
		.static_context_state = (uint64_t)(uintptr_t)state,
		.static_context_state_len = state_len, .vm_context_handle = vm,
	};
	int e = xioctl(fd, DRM_IOCTL_PVR_CREATE_CONTEXT, &a);

	if (!e)
		*handle = a.handle;
	return e;
}

int ctx_destroy(int fd, uint32_t handle)
{
	struct drm_pvr_ioctl_destroy_context_args a = { .handle = handle };

	return xioctl(fd, DRM_IOCTL_PVR_DESTROY_CONTEXT, &a);
}

constexpr uint32_t MAX_STATIC_LEN = 4096;

/*
 * The static context state is a stream: u32 length of the main stream, u32
 * zero, then the register fields the kernel expects for this core. The kernel
 * rejects a stream that is shorter, or longer (the rest would be read as an
 * extension header, and these streams have none), so exactly one length works.
 */
int ctx_probe_static_len(struct dev *d, uint32_t type)
{
	if (type == DRM_PVR_CTX_TYPE_TRANSFER_FRAG)
		return 0;
	if (type > DRM_PVR_CTX_TYPE_TRANSFER_FRAG)
		return -EINVAL;
	if (d->static_len[type])
		return 0;

	uint32_t vm, h;
	int e = vm_create(d->fd, &vm);

	if (e)
		return e;
	static uint32_t buf[MAX_STATIC_LEN / 4];

	e = -ENOENT;
	for (uint32_t len = 8; len <= MAX_STATIC_LEN; len += 4) {
		memset(buf, 0, len);
		buf[0] = len;
		int r = ctx_create(d->fd, type, DRM_PVR_CTX_PRIORITY_NORMAL, vm, buf, len, &h);

		if (r == 0) {
			ctx_destroy(d->fd, h);
			d->static_len[type] = len;
			e = 0;
			break;
		}
		if (r != -EINVAL) {
			e = r;
			break;
		}
	}
	vm_destroy(d->fd, vm);
	return e;
}

int ctx_create_zero(struct dev *d, int fd, uint32_t type, int32_t prio, uint32_t vm,
		    uint32_t *handle)
{
	static thread_local uint32_t buf[MAX_STATIC_LEN / 4];
	int e = ctx_probe_static_len(d, type);

	if (e)
		return e;
	uint32_t len = type < 3 ? d->static_len[type] : 0;

	if (len) {
		memset(buf, 0, len);
		buf[0] = len;
	}
	return ctx_create(fd, type, prio, vm, len ? buf : nullptr, len, handle);
}

int freelist_create(int fd, uint32_t vm, uint64_t va, uint32_t initial, uint32_t max,
		    uint32_t grow, uint32_t threshold, uint32_t *handle)
{
	struct drm_pvr_ioctl_create_free_list_args a = {
		.free_list_gpu_addr = va, .initial_num_pages = initial, .max_num_pages = max,
		.grow_num_pages = grow, .grow_threshold = threshold, .vm_context_handle = vm,
	};
	int e = xioctl(fd, DRM_IOCTL_PVR_CREATE_FREE_LIST, &a);

	if (!e)
		*handle = a.handle;
	return e;
}

int freelist_destroy(int fd, uint32_t handle)
{
	struct drm_pvr_ioctl_destroy_free_list_args a = { .handle = handle };

	return xioctl(fd, DRM_IOCTL_PVR_DESTROY_FREE_LIST, &a);
}

int hwrt_create(int fd, struct drm_pvr_ioctl_create_hwrt_dataset_args *a)
{
	return xioctl(fd, DRM_IOCTL_PVR_CREATE_HWRT_DATASET, a);
}

int hwrt_destroy(int fd, uint32_t handle)
{
	struct drm_pvr_ioctl_destroy_hwrt_dataset_args a = { .handle = handle };

	return xioctl(fd, DRM_IOCTL_PVR_DESTROY_HWRT_DATASET, &a);
}

int syncobj_create(int fd, bool signaled, uint32_t *handle)
{
	struct drm_syncobj_create a = { .flags = signaled ? DRM_SYNCOBJ_CREATE_SIGNALED : 0 };
	int e = xioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &a);

	if (!e)
		*handle = a.handle;
	return e;
}

int syncobj_destroy(int fd, uint32_t handle)
{
	struct drm_syncobj_destroy a = { .handle = handle };

	return xioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &a);
}

int syncobj_wait(int fd, uint32_t handle, uint64_t timeout_ns)
{
	struct drm_syncobj_wait a = {
		.handles = (uint64_t)(uintptr_t)&handle, .count_handles = 1,
		.timeout_nsec = (int64_t)(now_ns() + timeout_ns),
		.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
	};

	return xioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &a);
}

int syncobj_status(int fd, uint32_t handle)
{
	struct drm_syncobj_handle h = {
		.handle = handle, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1,
	};
	int e = xioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h);

	if (e)
		return e;
	struct sync_file_info info = { 0 };

	e = xioctl(h.fd, SYNC_IOC_FILE_INFO, &info);
	close(h.fd);
	if (e)
		return e;
	return info.status;
}

int submit(int fd, const struct drm_pvr_job *jobs, uint32_t count)
{
	struct drm_pvr_ioctl_submit_jobs_args a = {
		.jobs = { .stride = sizeof(jobs[0]), .count = count,
			  .array = (uint64_t)(uintptr_t)jobs },
	};

	return xioctl(fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &a);
}

int bo_new(struct dev *d, int fd, uint32_t vm, uint32_t heap, uint64_t size, uint64_t flags,
	   struct bo *b)
{
	int e;

	memset(b, 0, sizeof(*b));
	b->size = size;
	b->vm = vm;
	if ((e = bo_create(fd, size, flags, &b->handle)))
		return e;
	b->va = va_alloc(d, heap, size);
	if (!b->va) {
		gem_close(fd, b->handle);
		return -ENOSPC;
	}
	if ((e = vm_map(fd, vm, b->va, b->handle, 0, size))) {
		gem_close(fd, b->handle);
		return e;
	}
	if (flags & DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS) {
		if ((e = bo_mmap(fd, b->handle, size, &b->map))) {
			vm_unmap(fd, vm, b->va, size);
			gem_close(fd, b->handle);
			return e;
		}
	}
	return 0;
}

void bo_free(int fd, struct bo *b)
{
	if (b->map)
		munmap(b->map, b->size);
	if (b->va)
		vm_unmap(fd, b->vm, b->va, b->size);
	if (b->handle)
		gem_close(fd, b->handle);
	memset(b, 0, sizeof(*b));
}

/* ------------------------------------------------------------ kernel log */
static int kmsg_fd = -1;

bool kmsg_mark(void)
{
	if (kmsg_fd < 0)
		kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (kmsg_fd < 0)
		return false;
	if (lseek(kmsg_fd, 0, SEEK_END) < 0) {
		close(kmsg_fd);
		kmsg_fd = -1;
		return false;
	}
	return true;
}

static const char *const bad_patterns[] = {
	"WARNING:", "BUG:", "Oops", "Unable to handle", "Kernel panic", "Call Trace",
	"refcount_t:", "use-after-free", "KASAN", "list_add corruption", "list_del corruption",
	"general protection", "kernel BUG", "possible circular locking", "inconsistent lock state",
	"suspicious RCU", "sleeping function called from invalid context", "UBSAN", "DEBUG_LOCKS_WARN",
	"ODEBUG", "slab corruption", "Poison overwritten", "double free", "Object already free",
	"hung_task", "blocked for more than", "soft lockup", "hard LOCKUP", "rcu_sched self-detected",
	"rcu: INFO",
};

static char *kmsg_buf;
static size_t kmsg_len, kmsg_cap;

const char *kmsg_text(void)
{
	return kmsg_buf ? kmsg_buf : "";
}

static void kmsg_append(const char *line)
{
	size_t n = strlen(line);

	if (kmsg_len + n + 2 > kmsg_cap) {
		size_t cap = kmsg_cap ? kmsg_cap * 2 : 65536;

		while (cap < kmsg_len + n + 2)
			cap *= 2;
		char *nb = realloc(kmsg_buf, cap);

		if (!nb)
			return;
		kmsg_buf = nb;
		kmsg_cap = cap;
	}
	memcpy(kmsg_buf + kmsg_len, line, n);
	kmsg_len += n;
	kmsg_buf[kmsg_len++] = '\n';
	kmsg_buf[kmsg_len] = 0;
}

enum result kmsg_scan(int verbose, char *summary, size_t len)
{
	enum result res = R_PASS;
	unsigned lines = 0, bad = 0;
	char buf[2048];

	if (summary && len)
		summary[0] = 0;
	kmsg_len = 0;
	if (kmsg_buf)
		kmsg_buf[0] = 0;
	if (kmsg_fd < 0)
		return R_PASS;
	for (;;) {
		ssize_t n = read(kmsg_fd, buf, sizeof(buf) - 1);

		if (n < 0) {
			if (errno == EPIPE)     /* overwritten records: keep reading */
				continue;
			break;
		}
		if (n == 0)
			break;
		buf[n] = 0;
		char *msg = strchr(buf, ';');

		msg = msg ? msg + 1 : buf;
		char *nl = strchr(msg, '\n');

		if (nl)
			*nl = 0;
		lines++;
		kmsg_append(msg);
		bool is_bad = false;

		for (size_t i = 0; i < sizeof(bad_patterns) / sizeof(bad_patterns[0]); i++)
			if (strstr(msg, bad_patterns[i]))
				is_bad = true;
		if (is_bad) {
			bad++;
			res = R_KERNEL;
		}
		if (is_bad || verbose > 0)
			fprintf(stderr, "  kmsg: %s\n", msg);
	}
	if (summary && len && lines)
		snprintf(summary, len, "kmsg %u lines%s", lines, bad ? ", BAD" : "");
	return res;
}

uint64_t page_hash(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint64_t h = 0x243f6a8885a308d3ull;
	size_t i = 0;

	for (; i + 8 <= n; i += 8) {
		uint64_t w;

		memcpy(&w, b + i, 8);
		h ^= w;
		h *= 0x9e3779b97f4a7c15ull;
		h ^= h >> 29;
	}
	for (; i < n; i++) {
		h ^= b[i];
		h *= 0x100000001b3ull;
	}
	return h;
}
