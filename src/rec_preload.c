// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * liblfwt-rec.so: LD_PRELOAD recorder. Interposes ioctl, mmap, munmap and
 * close, and writes every powervr ioctl that changes state, plus the bytes
 * the CPU writes into buffer objects and the GPU output seen after each wait,
 * to the file named by $LFWT_REC ("%p" is replaced by the pid).
 *
 * CPU writes are found by write-protecting every writable mapping of a
 * buffer object: the first write to a block faults, the handler marks the
 * block dirty and unprotects it. Before each submission the dirty blocks are
 * written as UPLOAD records and protected again. After each successful wait
 * the mapped pages that changed without being dirty (the GPU wrote them) are
 * written as EXPECT records.
 *
 * Environment:
 *   LFWT_REC=FILE        output (default linuxfwtest.lfwt)
 *   LFWT_REC_EXPECT=0    do not record EXPECT pages (faster; replay then only
 *                        checks ioctl results and fence errors)
 *   LFWT_REC_VERBOSE=1   log what is recorded on stderr
 */
#include "rec.h"
#include "uapi_vk1.4.h"
#include "cache.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_FD 4096
#define MAX_MAPS 16384
/* pages unprotected (and uploaded) together on a write fault */
#define BLOCK_PAGES 16

static int (*real_ioctl)(int, unsigned long, ...);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static void *(*real_mmap64)(void *, size_t, int, int, int, off64_t);
static int (*real_munmap)(void *, size_t);
static int (*real_close)(int);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *out;
static bool disabled, want_expect = true;
static int verbose;
static size_t pg;
static uint64_t zero_hash;

struct tbo {
	uint32_t handle;
	uint64_t size, flags, mmap_off;
	uint32_t npages;
	uint64_t *known;                /* page hashes as last uploaded or observed */
	_Atomic uint8_t *dirty;         /* written by the CPU since the last upload */
};

struct tfd {
	uint32_t id;
	struct tbo **bo;                /* by GEM handle */
	uint32_t cap;
};

struct tmap {
	_Atomic int active;
	uintptr_t start, end;
	int prot;
	struct tbo *bo;
	struct tfd *f;
	uint32_t first;                 /* BO page of `start` */
};

static uint8_t fdkind[MAX_FD];          /* 0 unknown, 1 powervr, 2 other */
static struct tfd *fds[MAX_FD];
static uint32_t next_fd_id = 1;
static struct tmap maps[MAX_MAPS];
static struct sigaction old_segv;
static bool segv_installed;

static void logf_(const char *fmt, ...)
{
	if (!verbose)
		return;
	va_list ap;

	va_start(ap, fmt);
	fputs("lfwt-rec: ", stderr);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

static uint64_t hash_page(const void *p)
{
	const uint64_t *w = p;
	uint64_t h = 0x243f6a8885a308d3ull;

	for (size_t i = 0; i < pg / 8; i++) {
		h ^= w[i];
		h *= 0x9e3779b97f4a7c15ull;
		h ^= h >> 29;
	}
	return h;
}

[[gnu::constructor]] static void rec_init(void)
{
	real_ioctl = dlsym(RTLD_NEXT, "ioctl");
	real_mmap = dlsym(RTLD_NEXT, "mmap");
	real_mmap64 = dlsym(RTLD_NEXT, "mmap64");
	real_munmap = dlsym(RTLD_NEXT, "munmap");
	real_close = dlsym(RTLD_NEXT, "close");
	pg = (size_t)sysconf(_SC_PAGESIZE);
	void *z = calloc(1, pg);

	zero_hash = hash_page(z);
	free(z);
	const char *e = getenv("LFWT_REC_EXPECT");

	want_expect = !(e && e[0] == '0');
	e = getenv("LFWT_REC_VERBOSE");
	verbose = e && e[0] && e[0] != '0';
}

static void child_after_fork(void)
{
	/* a child would write into the parent's file: stop recording */
	disabled = true;
	out = nullptr;
}

/* ------------------------------------------------------------ output */
static void note_firmware(void);

static bool open_out(void)
{
	if (out)
		return true;
	if (disabled)
		return false;
	const char *p = getenv("LFWT_REC");
	char path[4096];

	if (!p || !*p)
		p = "linuxfwtest.lfwt";
	const char *pc = strstr(p, "%p");

	if (pc)
		snprintf(path, sizeof(path), "%.*s%d%s", (int)(pc - p), p, (int)getpid(), pc + 2);
	else
		snprintf(path, sizeof(path), "%s", p);
	out = fopen(path, "we");
	if (!out) {
		fprintf(stderr, "lfwt-rec: %s: %s; not recording\n", path, strerror(errno));
		disabled = true;
		return false;
	}
	setvbuf(out, nullptr, _IOFBF, 1 << 20);
	struct rec_file_hdr h = { .version = REC_VERSION, .page_size = (uint32_t)pg };

	memcpy(h.magic, REC_MAGIC, 8);
	fwrite(&h, sizeof(h), 1, out);
	pthread_atfork(nullptr, nullptr, child_after_fork);
	fprintf(stderr, "lfwt-rec: recording to %s\n", path);
	note_firmware();
	return true;
}

static void put(const void *p, size_t n);
static void put_pad(size_t n);
static void rec_begin(uint32_t type, size_t len);

/*
 * A note with the firmware the driver loaded: recordings made on the
 * proprietary firmware hold its GPU output and must not reach the clean room.
 */
static void note_firmware(void)
{
	const char *clean = getenv("LFWT_CLEAN_FW");
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	char buf[2048], last[1024] = "", note[1200];

	if (!clean || !*clean)
		clean = "(build 1 OS)";
	for (ssize_t n; fd >= 0 && ((n = read(fd, buf, sizeof(buf) - 1)) > 0 || (n < 0 && errno == EPIPE));) {
		if (n <= 0)
			continue;
		buf[n] = 0;
		char *msg = strchr(buf, ';');

		msg = msg ? msg + 1 : buf;
		char *nl = strchr(msg, '\n');

		if (nl)
			*nl = 0;
		if (strstr(msg, "powervr") && strstr(msg, "FW version"))
			snprintf(last, sizeof(last), "%.1000s", msg);
	}
	if (fd >= 0)
		close(fd);
	bool is_clean = last[0] && strstr(last, clean);

	snprintf(note, sizeof(note), "firmware: %s; %s",
		 is_clean ? "clean-room" : last[0] ? "PROPRIETARY" : "unknown (treated as proprietary)",
		 last[0] ? last : "no FW version line readable in /dev/kmsg");
	size_t len = strlen(note) + 1;

	rec_begin(REC_NOTE, rec_pad8((uint32_t)len));
	put(note, len);
	put_pad(len);
	if (!is_clean)
		fprintf(stderr, "lfwt-rec: PROPRIETARY firmware: this recording is test-tooling data only; "
			"never commit it or pass it to the clean-room team\n");
}

static void put(const void *p, size_t n)
{
	if (out && n)
		fwrite(p, 1, n, out);
}

static void put_pad(size_t n)
{
	static const uint8_t z[8];

	put(z, (8 - (n & 7)) & 7);
}

static void rec_begin(uint32_t type, size_t len)
{
	struct rec_hdr h = { .type = type, .len = (uint32_t)len };

	put(&h, sizeof(h));
}

static void rec_simple(uint32_t type, const void *p, size_t n)
{
	rec_begin(type, n);
	put(p, n);
}

[[gnu::destructor]] static void rec_fini(void)
{
	pthread_mutex_lock(&lock);
	if (out)
		fflush(out);
	pthread_mutex_unlock(&lock);
}

/* ------------------------------------------------------------ fds and BOs */
static struct tfd *get_fd(int fd)
{
	return fd >= 0 && fd < MAX_FD ? fds[fd] : nullptr;
}

static bool is_powervr(int fd)
{
	char name[32] = { 0 };
	struct drm_version v = { .name = name, .name_len = sizeof(name) - 1 };

	return real_ioctl(fd, DRM_IOCTL_VERSION, &v) == 0 && strcmp(name, "powervr") == 0;
}

/* The tracked fd, detecting a new powervr fd. Called with the lock held. */
static struct tfd *track_fd(int fd)
{
	if (fd < 0 || fd >= MAX_FD || disabled)
		return nullptr;
	if (fdkind[fd] == 0)
		fdkind[fd] = is_powervr(fd) ? 1 : 2;
	if (fdkind[fd] != 1)
		return nullptr;
	if (fds[fd])
		return fds[fd];
	if (!open_out())
		return nullptr;
	struct tfd *f = calloc(1, sizeof(*f));

	f->id = next_fd_id++;
	fds[fd] = f;
	char link[64], path[512];

	snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
	ssize_t n = readlink(link, path, sizeof(path) - 1);

	if (n < 0)
		n = 0;
	path[n] = 0;
	struct rec_fd r = { .fd = f->id, .path_len = (uint32_t)n };

	rec_begin(REC_OPEN, sizeof(r) + rec_pad8((uint32_t)n));
	put(&r, sizeof(r));
	put(path, (size_t)n);
	put_pad((size_t)n);
	logf_("fd %d is powervr, id %u (%s)\n", fd, f->id, path);
	return f;
}

static struct tbo *bo_get(struct tfd *f, uint32_t h)
{
	return f && h < f->cap ? f->bo[h] : nullptr;
}

static void bo_add(struct tfd *f, uint32_t h, uint64_t size, uint64_t flags)
{
	if (h >= f->cap) {
		uint32_t cap = f->cap ? f->cap : 256;

		while (cap <= h)
			cap *= 2;
		f->bo = realloc(f->bo, cap * sizeof(*f->bo));
		memset(f->bo + f->cap, 0, (cap - f->cap) * sizeof(*f->bo));
		f->cap = cap;
	}
	struct tbo *b = calloc(1, sizeof(*b));

	b->handle = h;
	b->size = size;
	b->flags = flags;
	b->npages = (uint32_t)((size + pg - 1) / pg);
	b->known = malloc(b->npages * sizeof(*b->known));
	b->dirty = calloc(b->npages, 1);
	for (uint32_t i = 0; i < b->npages; i++)
		b->known[i] = zero_hash;   /* new BOs are zero-filled */
	f->bo[h] = b;
}

/* ------------------------------------------------------------ write tracking */
static void segv_handler(int sig, siginfo_t *si, void *uc)
{
	uintptr_t a = (uintptr_t)si->si_addr;

	for (int i = 0; i < MAX_MAPS; i++) {
		struct tmap *m = &maps[i];

		if (!atomic_load_explicit(&m->active, memory_order_acquire) || !(m->prot & PROT_WRITE) ||
		    a < m->start || a >= m->end)
			continue;
		uintptr_t blk = (size_t)BLOCK_PAGES * pg;
		uintptr_t bs = m->start + ((a - m->start) / blk) * blk;
		uintptr_t be = bs + blk < m->end ? bs + blk : m->end;

		for (uintptr_t p = bs; p < be; p += pg)
			atomic_store_explicit(&m->bo->dirty[m->first + (p - m->start) / pg], 1,
					      memory_order_release);
		if (mprotect((void *)bs, be - bs, m->prot) == 0)
			return;
		break;
	}
	/* not ours: hand it to the previous handler, or crash as usual */
	if (old_segv.sa_flags & SA_SIGINFO) {
		if (old_segv.sa_sigaction) {
			old_segv.sa_sigaction(sig, si, uc);
			return;
		}
	} else if (old_segv.sa_handler != SIG_DFL && old_segv.sa_handler != SIG_IGN) {
		old_segv.sa_handler(sig);
		return;
	}
	signal(SIGSEGV, SIG_DFL);
}

static void install_segv(void)
{
	if (segv_installed)
		return;
	struct sigaction sa = { 0 };

	sa.sa_sigaction = segv_handler;
	sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, &old_segv);
	segv_installed = true;
}

/* Emit page runs [p0, p1) of map m as `type` records and record their hashes. */
static void emit_run(uint32_t type, struct tmap *m, uint32_t p0, uint32_t p1)
{
	if (p0 >= p1)
		return;
	struct rec_data d = {
		.fd = m->f->id, .handle = m->bo->handle,
		.offset = (uint64_t)(m->first + p0) * pg, .len = (uint64_t)(p1 - p0) * pg,
	};
	const uint8_t *src = (const uint8_t *)m->start + (size_t)p0 * pg;

	rec_begin(type, sizeof(d) + d.len);
	put(&d, sizeof(d));
	put(src, d.len);
	for (uint32_t p = p0; p < p1; p++)
		m->bo->known[m->first + p] = hash_page(src + (size_t)(p - p0) * pg);
}

/* Pages [p0, p1) of a cached map: read them from the memory, where the GPU writes. */
static void map_sync(const struct tmap *m, uint32_t p0, uint32_t p1)
{
	if (m->bo->flags & BO_CPU_CACHED)
		cache_sync((const uint8_t *)m->start + (size_t)p0 * pg, (size_t)(p1 - p0) * pg);
}

/*
 * Upload every block the CPU wrote, and write-protect the mappings again.
 * The dirty bits are cleared and the mappings protected before the pages
 * are read, so a write that races with this is either read here or faults
 * and is uploaded next time.
 */
static void flush_uploads(void)
{
	static uint8_t *take;
	static size_t take_cap;
	unsigned n = 0;

	for (int i = 0; i < MAX_MAPS; i++) {
		struct tmap *m = &maps[i];

		if (!atomic_load(&m->active) || !(m->prot & PROT_WRITE) || !m->f)
			continue;
		uint32_t np = (uint32_t)((m->end - m->start) / pg);

		if (np > take_cap) {
			take = realloc(take, np);
			take_cap = np;
		}
		bool any = false;

		for (uint32_t p = 0; p < np; p++) {
			take[p] = atomic_exchange(&m->bo->dirty[m->first + p], 0);
			any |= take[p];
		}
		if (!any)
			continue;
		mprotect((void *)m->start, m->end - m->start, m->prot & ~PROT_WRITE);
		for (uint32_t p = 0; p < np;) {
			if (!take[p]) {
				p++;
				continue;
			}
			uint32_t q = p;

			while (q < np && take[q])
				q++;
			map_sync(m, p, q);
			emit_run(REC_UPLOAD, m, p, q);
			n += q - p;
			p = q;
		}
	}
	if (n)
		logf_("uploaded %u pages\n", n);
}

/* Record the pages of map m that changed without a CPU write. */
static unsigned observe_map(struct tmap *m)
{
	uint32_t np = (uint32_t)((m->end - m->start) / pg);

	map_sync(m, 0, np);
	uint32_t run = UINT32_MAX;
	unsigned n = 0;

	for (uint32_t p = 0; p <= np; p++) {
		bool changed = false;

		if (p < np && !atomic_load(&m->bo->dirty[m->first + p])) {
			const uint8_t *src = (const uint8_t *)m->start + (size_t)p * pg;

			changed = hash_page(src) != m->bo->known[m->first + p];
		}
		if (changed && run == UINT32_MAX)
			run = p;
		if (!changed && run != UINT32_MAX) {
			emit_run(REC_EXPECT, m, run, p);
			n += p - run;
			run = UINT32_MAX;
		}
	}
	return n;
}

static void observe_all(void)
{
	unsigned n = 0;

	if (!want_expect)
		return;
	for (int i = 0; i < MAX_MAPS; i++)
		if (atomic_load(&maps[i].active) && maps[i].f && (maps[i].prot & PROT_READ))
			n += observe_map(&maps[i]);
	if (n)
		logf_("observed %u changed pages\n", n);
}

static void map_remove(struct tmap *m, bool restore)
{
	if (restore)
		mprotect((void *)m->start, m->end - m->start, m->prot);
	atomic_store(&m->active, 0);
}

/* ------------------------------------------------------------ mmap hooks */
static void on_mmap(void *p, size_t len, int prot, int fd, uint64_t off)
{
	pthread_mutex_lock(&lock);
	struct tfd *f = get_fd(fd);
	struct tbo *b = nullptr;

	for (uint32_t h = 0; f && h < f->cap && !b; h++)
		if (f->bo[h] && f->bo[h]->mmap_off && off >= f->bo[h]->mmap_off &&
		    off < f->bo[h]->mmap_off + f->bo[h]->size)
			b = f->bo[h];
	if (!b) {
		pthread_mutex_unlock(&lock);
		return;
	}
	int slot = -1;

	for (int i = 0; i < MAX_MAPS && slot < 0; i++)
		if (!atomic_load(&maps[i].active))
			slot = i;
	if (slot < 0) {
		fprintf(stderr, "lfwt-rec: too many mappings; this one is not tracked\n");
		pthread_mutex_unlock(&lock);
		return;
	}
	struct tmap *m = &maps[slot];
	uint32_t first = (uint32_t)((off - b->mmap_off) / pg);
	uint64_t avail = (uint64_t)(b->npages - first) * pg;

	m->start = (uintptr_t)p;
	m->end = (uintptr_t)p + (len < avail ? len : avail);
	m->prot = prot;
	m->bo = b;
	m->f = f;
	m->first = first;
	/* pages that differ from what was last seen were written by the GPU */
	if (prot & PROT_READ)
		map_sync(m, 0, (uint32_t)((m->end - m->start) / pg));
	if (prot & PROT_READ)
		for (uint32_t i = 0; i < (m->end - m->start) / pg; i++)
			b->known[first + i] = hash_page((const uint8_t *)p + (size_t)i * pg);
	if (prot & PROT_WRITE) {
		install_segv();
		mprotect(p, m->end - m->start, prot & ~PROT_WRITE);
	}
	atomic_store_explicit(&m->active, 1, memory_order_release);
	logf_("mmap bo %u (%llu bytes) at %p prot %d\n", b->handle, (unsigned long long)b->size, p, prot);
	pthread_mutex_unlock(&lock);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	if (!real_mmap)
		rec_init();
	void *p = real_mmap(addr, len, prot, flags, fd, off);

	if (p != MAP_FAILED && fd >= 0 && fd < MAX_FD && fdkind[fd] == 1)
		on_mmap(p, len, prot, fd, (uint64_t)off);
	return p;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off64_t off)
{
	if (!real_mmap64)
		rec_init();
	void *p = real_mmap64(addr, len, prot, flags, fd, off);

	if (p != MAP_FAILED && fd >= 0 && fd < MAX_FD && fdkind[fd] == 1)
		on_mmap(p, len, prot, fd, (uint64_t)off);
	return p;
}

int munmap(void *addr, size_t len)
{
	if (!real_munmap)
		rec_init();
	uintptr_t a = (uintptr_t)addr, e = a + len;
	bool locked = false;

	for (int i = 0; i < MAX_MAPS; i++) {
		struct tmap *m = &maps[i];

		if (!atomic_load(&m->active) || m->end <= a || m->start >= e)
			continue;
		if (!locked) {
			pthread_mutex_lock(&lock);
			locked = true;
			flush_uploads();
		}
		if (atomic_load(&m->active)) {
			if (want_expect && (m->prot & PROT_READ))
				observe_map(m);
			map_remove(m, false);
		}
	}
	if (locked)
		pthread_mutex_unlock(&lock);
	return real_munmap(addr, len);
}

int close(int fd)
{
	if (!real_close)
		rec_init();
	if (fd >= 0 && fd < MAX_FD && fdkind[fd]) {
		pthread_mutex_lock(&lock);
		struct tfd *f = fds[fd];

		if (f) {
			flush_uploads();
			for (int i = 0; i < MAX_MAPS; i++) {
				struct tmap *m = &maps[i];

				if (atomic_load(&m->active) && m->f == f) {
					if (want_expect && (m->prot & PROT_READ))
						observe_map(m);
					map_remove(m, true);
				}
			}
			struct rec_fd r = { .fd = f->id };

			rec_simple(REC_CLOSE, &r, sizeof(r));
			fflush(out);
			for (uint32_t h = 0; h < f->cap; h++)
				if (f->bo[h]) {
					free(f->bo[h]->known);
					free((void *)f->bo[h]->dirty);
					free(f->bo[h]);
				}
			free(f->bo);
			free(f);
			fds[fd] = nullptr;
		}
		fdkind[fd] = 0;
		pthread_mutex_unlock(&lock);
	}
	return real_close(fd);
}

/* ------------------------------------------------------------ ioctls */
#define NR(req) _IOC_NR(req)

static void rec_handles(uint32_t type, struct tfd *f, int ret, uint32_t count,
			const uint32_t *handles, const uint64_t *points)
{
	struct rec_handles h = { .c = { f->id, ret }, .count = count, .timeline = points != nullptr };
	size_t hl = rec_pad8(count * 4), pl = points ? (size_t)count * 8 : 0;

	rec_begin(type, sizeof(h) + hl + pl);
	put(&h, sizeof(h));
	put(handles, count * 4);
	put_pad(count * 4);
	put(points, pl);
}

/* Job `i` of the caller's array, whatever version of struct drm_pvr_job it uses. */
static struct job_ts read_job(const uint8_t *jobs, uint32_t stride, uint32_t i)
{
	struct job_ts t = { 0 };

	memcpy(&t, jobs + (size_t)i * stride, stride < sizeof(t) ? stride : sizeof(t));
	return t;
}

static void record_submit(struct tfd *f, int ret, const struct drm_pvr_ioctl_submit_jobs_args *a)
{
	const uint8_t *jb = (const uint8_t *)(uintptr_t)a->jobs.array;
	size_t len = sizeof(struct rec_submit);

	for (uint32_t i = 0; i < a->jobs.count; i++) {
		const struct job_ts t = read_job(jb, a->jobs.stride, i);

		len += sizeof(struct rec_job) + rec_pad8(t.job.cmd_stream_len) +
		       (size_t)t.job.sync_ops.count * sizeof(struct drm_pvr_sync_op) +
		       (t.timestamp_addr ? sizeof(t.timestamp_addr) : 0);
	}
	struct rec_submit s = { .c = { f->id, ret }, .njobs = a->jobs.count };

	rec_begin(REC_SUBMIT, len);
	put(&s, sizeof(s));
	for (uint32_t i = 0; i < a->jobs.count; i++) {
		const struct job_ts t = read_job(jb, a->jobs.stride, i);
		const struct drm_pvr_job j = t.job;
		struct rec_job rj = {
			.type = j.type, .context = j.context_handle, .flags = j.flags,
			.stream_len = j.cmd_stream_len, .nsync = j.sync_ops.count,
			.hwrt_set = j.hwrt.set_handle, .hwrt_index = j.hwrt.data_index,
			.ext_len = t.timestamp_addr ? sizeof(t.timestamp_addr) : 0,
		};

		put(&rj, sizeof(rj));
		put((const void *)(uintptr_t)j.cmd_stream, j.cmd_stream_len);
		put_pad(j.cmd_stream_len);
		const uint8_t *ops = (const uint8_t *)(uintptr_t)j.sync_ops.array;

		for (uint32_t k = 0; k < j.sync_ops.count; k++) {
			struct drm_pvr_sync_op op = { 0 };

			memcpy(&op, ops + (size_t)k * j.sync_ops.stride,
			       j.sync_ops.stride < sizeof(op) ? j.sync_ops.stride : sizeof(op));
			put(&op, sizeof(op));
		}
		put(&t.timestamp_addr, rj.ext_len);
	}
}

static void record_wait(struct tfd *f, int ret, uint32_t count, uint32_t flags, uint32_t first,
			const uint32_t *handles, const uint64_t *points)
{
	struct rec_wait w = { .c = { f->id, ret }, .count = count, .flags = flags,
			      .first_signaled = first, .timeline = points != nullptr };
	size_t hl = rec_pad8(count * 4), pl = points ? (size_t)count * 8 : 0;

	rec_begin(REC_SYNCOBJ_WAIT, sizeof(w) + hl + pl);
	put(&w, sizeof(w));
	put(handles, count * 4);
	put_pad(count * 4);
	put(points, pl);
}

/* Record a pvr / syncobj ioctl after it ran. Called with the lock held. */
static void record(struct tfd *f, unsigned long req, void *arg, int ret)
{
	const unsigned nr = NR(req);

	switch (nr) {
	case NR(DRM_IOCTL_PVR_DEV_QUERY): {
		struct drm_pvr_ioctl_dev_query_args *a = arg;

		if (ret == 0 && a->type == DRM_PVR_DEV_QUERY_GPU_INFO_GET && a->pointer) {
			struct drm_pvr_dev_query_gpu_info *gi = (void *)(uintptr_t)a->pointer;
			struct rec_gpu_info r = { .c = { f->id, ret }, .gpu_id = gi->gpu_id,
						  .num_phantoms = gi->num_phantoms };

			rec_simple(REC_GPU_INFO, &r, sizeof(r));
		}
		break;
	}
	case NR(DRM_IOCTL_PVR_CREATE_BO): {
		struct drm_pvr_ioctl_create_bo_args *a = arg;
		struct rec_bo_create r = { .c = { f->id, ret }, .size = a->size, .flags = a->flags,
					   .handle = ret ? 0 : a->handle };

		if (!ret)
			bo_add(f, a->handle, a->size, a->flags);
		rec_simple(REC_BO_CREATE, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_GET_BO_MMAP_OFFSET): {
		struct drm_pvr_ioctl_get_bo_mmap_offset_args *a = arg;
		struct tbo *b = bo_get(f, a->handle);

		if (!ret && b)
			b->mmap_off = a->offset;
		break;
	}
	case NR(DRM_IOCTL_GEM_CLOSE): {
		struct drm_gem_close *a = arg;
		struct rec_handle r = { .c = { f->id, ret }, .handle = a->handle };
		struct tbo *b = bo_get(f, a->handle);

		if (!ret && b) {
			for (int i = 0; i < MAX_MAPS; i++)
				if (atomic_load(&maps[i].active) && maps[i].bo == b)
					map_remove(&maps[i], true);
			f->bo[a->handle] = nullptr;
			free(b->known);
			free((void *)b->dirty);
			free(b);
		}
		rec_simple(REC_GEM_CLOSE, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_CREATE_VM_CONTEXT): {
		struct drm_pvr_ioctl_create_vm_context_args *a = arg;
		struct rec_handle r = { .c = { f->id, ret }, .handle = ret ? 0 : a->handle };

		rec_simple(REC_VM_CREATE, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_DESTROY_VM_CONTEXT): {
		struct drm_pvr_ioctl_destroy_vm_context_args *a = arg;
		struct rec_handle r = { .c = { f->id, ret }, .handle = a->handle };

		rec_simple(REC_VM_DESTROY, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_VM_MAP): {
		struct drm_pvr_ioctl_vm_map_args *a = arg;
		struct rec_vm_map r = { .c = { f->id, ret }, .vm = a->vm_context_handle, .flags = a->flags,
					.va = a->device_addr, .bo = a->handle, .offset = a->offset,
					.size = a->size };

		rec_simple(REC_VM_MAP, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_VM_UNMAP): {
		struct drm_pvr_ioctl_vm_unmap_args *a = arg;
		struct rec_vm_unmap r = { .c = { f->id, ret }, .vm = a->vm_context_handle,
					  .va = a->device_addr, .size = a->size };

		rec_simple(REC_VM_UNMAP, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_CREATE_CONTEXT): {
		struct drm_pvr_ioctl_create_context_args *a = arg;
		struct rec_ctx_create r = {
			.c = { f->id, ret }, .type = a->type, .flags = a->flags, .priority = a->priority,
			.handle = ret ? 0 : a->handle, .vm = a->vm_context_handle,
			.state_len = a->static_context_state ? a->static_context_state_len : 0,
			.callstack_addr = a->callstack_addr,
		};

		rec_begin(REC_CTX_CREATE, sizeof(r) + rec_pad8(r.state_len));
		put(&r, sizeof(r));
		put((const void *)(uintptr_t)a->static_context_state, r.state_len);
		put_pad(r.state_len);
		break;
	}
	case NR(DRM_IOCTL_PVR_DESTROY_CONTEXT): {
		struct drm_pvr_ioctl_destroy_context_args *a = arg;
		struct rec_handle r = { .c = { f->id, ret }, .handle = a->handle };

		rec_simple(REC_CTX_DESTROY, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_CREATE_FREE_LIST): {
		struct drm_pvr_ioctl_create_free_list_args *a = arg;
		struct rec_fl_create r = {
			.c = { f->id, ret }, .va = a->free_list_gpu_addr, .initial = a->initial_num_pages,
			.max = a->max_num_pages, .grow = a->grow_num_pages, .threshold = a->grow_threshold,
			.vm = a->vm_context_handle, .handle = ret ? 0 : a->handle,
		};

		rec_simple(REC_FL_CREATE, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_DESTROY_FREE_LIST): {
		struct drm_pvr_ioctl_destroy_free_list_args *a = arg;
		struct rec_handle r = { .c = { f->id, ret }, .handle = a->handle };

		rec_simple(REC_FL_DESTROY, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_CREATE_HWRT_DATASET): {
		struct rec_hwrt_create r = { .c = { f->id, ret } };

		memcpy(&r.args, arg, sizeof(r.args));
		if (ret)
			r.args.handle = 0;
		rec_simple(REC_HWRT_CREATE, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_DESTROY_HWRT_DATASET): {
		struct drm_pvr_ioctl_destroy_hwrt_dataset_args *a = arg;
		struct rec_handle r = { .c = { f->id, ret }, .handle = a->handle };

		rec_simple(REC_HWRT_DESTROY, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PVR_SUBMIT_JOBS):
		record_submit(f, ret, arg);
		fflush(out);
		break;
	case NR(DRM_IOCTL_SYNCOBJ_CREATE): {
		struct drm_syncobj_create *a = arg;
		struct rec_syncobj r = { .c = { f->id, ret }, .handle = ret ? 0 : a->handle, .flags = a->flags };

		rec_simple(REC_SYNCOBJ_CREATE, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_DESTROY): {
		struct drm_syncobj_destroy *a = arg;
		struct rec_handle r = { .c = { f->id, ret }, .handle = a->handle };

		rec_simple(REC_SYNCOBJ_DESTROY, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE): {
		struct drm_syncobj_handle *a = arg;
		struct rec_syncobj r = { .c = { f->id, ret }, .handle = a->handle, .flags = a->flags };

		rec_simple(REC_SYNCOBJ_IMPORT, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_WAIT): {
		struct drm_syncobj_wait *a = arg;

		record_wait(f, ret, a->count_handles, a->flags, a->first_signaled,
			    (const uint32_t *)(uintptr_t)a->handles, nullptr);
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT): {
		struct drm_syncobj_timeline_wait *a = arg;

		record_wait(f, ret, a->count_handles, a->flags, a->first_signaled,
			    (const uint32_t *)(uintptr_t)a->handles,
			    (const uint64_t *)(uintptr_t)a->points);
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_RESET): {
		struct drm_syncobj_array *a = arg;

		rec_handles(REC_SYNCOBJ_RESET, f, ret, a->count_handles,
			    (const uint32_t *)(uintptr_t)a->handles, nullptr);
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_SIGNAL): {
		struct drm_syncobj_array *a = arg;

		rec_handles(REC_SYNCOBJ_SIGNAL, f, ret, a->count_handles,
			    (const uint32_t *)(uintptr_t)a->handles, nullptr);
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL): {
		struct drm_syncobj_timeline_array *a = arg;

		rec_handles(REC_SYNCOBJ_SIGNAL, f, ret, a->count_handles,
			    (const uint32_t *)(uintptr_t)a->handles,
			    (const uint64_t *)(uintptr_t)a->points);
		break;
	}
	case NR(DRM_IOCTL_SYNCOBJ_TRANSFER): {
		struct drm_syncobj_transfer *a = arg;
		struct rec_transfer r = { .c = { f->id, ret }, .src = a->src_handle, .dst = a->dst_handle,
					  .src_point = a->src_point, .dst_point = a->dst_point,
					  .flags = a->flags };

		rec_simple(REC_SYNCOBJ_TRANSFER, &r, sizeof(r));
		break;
	}
	case NR(DRM_IOCTL_PRIME_HANDLE_TO_FD):
	case NR(DRM_IOCTL_PRIME_FD_TO_HANDLE):
	case NR(DRM_IOCTL_SYNCOBJ_EVENTFD): {
		struct rec_other r = { .c = { f->id, ret }, .request = (uint32_t)req };

		rec_simple(REC_OTHER_IOCTL, &r, sizeof(r));
		break;
	}
	default:
		break;
	}
}

static bool is_wait(unsigned nr)
{
	return nr == NR(DRM_IOCTL_SYNCOBJ_WAIT) || nr == NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT);
}

int ioctl(int fd, unsigned long req, ...)
{
	va_list ap;

	va_start(ap, req);
	void *arg = va_arg(ap, void *);

	va_end(ap);
	if (!real_ioctl)
		rec_init();
	if (_IOC_TYPE(req) != DRM_IOCTL_BASE || disabled || fd < 0 || fd >= MAX_FD ||
	    fdkind[fd] == 2)
		return real_ioctl(fd, req, arg);
	const unsigned nr = NR(req);
	/* ioctls that do not change state are not recorded */
	if (nr == NR(DRM_IOCTL_VERSION) || nr == NR(DRM_IOCTL_GET_CAP) ||
	    nr == NR(DRM_IOCTL_SET_CLIENT_CAP) || nr == NR(DRM_IOCTL_SYNCOBJ_QUERY) ||
	    nr == NR(DRM_IOCTL_GET_UNIQUE) || nr == NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD))
		return real_ioctl(fd, req, arg);

	if (is_wait(nr)) {
		/* blocking: run without the lock, record and observe afterwards */
		pthread_mutex_lock(&lock);
		struct tfd *f = track_fd(fd);

		pthread_mutex_unlock(&lock);
		int r = real_ioctl(fd, req, arg);
		int ret = r == -1 ? -errno : 0;

		if (!f)
			return r;
		pthread_mutex_lock(&lock);
		if (get_fd(fd) == f) {
			flush_uploads();
			record(f, req, arg, ret);
			if (ret == 0)
				observe_all();
			fflush(out);
		}
		pthread_mutex_unlock(&lock);
		if (r == -1)
			errno = -ret;
		return r;
	}

	pthread_mutex_lock(&lock);
	struct tfd *f = track_fd(fd);

	if (f && nr == NR(DRM_IOCTL_PVR_SUBMIT_JOBS))
		flush_uploads();
	int r = real_ioctl(fd, req, arg);
	int saved = errno;

	if (f)
		record(f, req, arg, r == -1 ? -saved : 0);
	pthread_mutex_unlock(&lock);
	errno = saved;
	return r;
}
