// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Replay a recording made by liblfwt-rec.so: the same objects at the same
 * GPU addresses, the same uploads and the same submissions. Every handle is
 * translated to the one this run got. Each job also signals a private
 * syncobj, so before comparing the pages the recording saw after a wait,
 * every job submitted so far is waited for; a job that ends with a fence
 * error is counted.
 *
 * On top of the plain replay:
 * - recombination (split, merge, small free lists, VM churn, trace mask
 *   changes, runtime-suspend pauses) drives other kernel and firmware paths
 *   with the same stream contents, so the output must still match;
 * - mutation (register bits, job flags, static context state) drives the
 *   firmware with inputs no driver would send; the output no longer matches,
 *   what counts is that every job ends and the GPU still works;
 * - a mask of volatile pages, learnt from several runs, and a per-page hash
 *   file to compare two runs (two firmwares).
 */
#include "lfwt.h"
#include "rec.h"
#include "uapi_vk1.4.h"
#include "cache.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* ------------------------------------------------------------ u32 -> u64 map */
struct hm {
	uint32_t *k;
	uint64_t *v;
	uint32_t cap, n;
};

static void hm_put(struct hm *m, uint32_t k, uint64_t v);

static uint32_t hm_slot(const struct hm *m, uint32_t k)
{
	uint32_t i = (k * 2654435761u) & (m->cap - 1);

	while (m->k[i] && m->k[i] != k)
		i = (i + 1) & (m->cap - 1);
	return i;
}

static void hm_grow(struct hm *m)
{
	struct hm o = *m;

	m->cap = o.cap ? o.cap * 2 : 64;
	m->k = calloc(m->cap, sizeof(*m->k));
	m->v = calloc(m->cap, sizeof(*m->v));
	m->n = 0;
	for (uint32_t i = 0; i < o.cap; i++)
		if (o.k[i])
			hm_put(m, o.k[i], o.v[i]);
	free(o.k);
	free(o.v);
}

static void hm_put(struct hm *m, uint32_t k, uint64_t v)
{
	if (!k)
		return;
	if ((m->n + 1) * 2 > m->cap)
		hm_grow(m);
	uint32_t i = hm_slot(m, k);

	if (!m->k[i]) {
		m->k[i] = k;
		m->n++;
	}
	m->v[i] = v;
}

static bool hm_get(const struct hm *m, uint32_t k, uint64_t *v)
{
	if (!m->cap || !k)
		return false;
	uint32_t i = hm_slot(m, k);

	if (!m->k[i] || !m->v[i])
		return false;
	*v = m->v[i];
	return true;
}

static void hm_free(struct hm *m)
{
	free(m->k);
	free(m->v);
	memset(m, 0, sizeof(*m));
}

/* ------------------------------------------------------------ u64 -> u64 map (page keys) */
struct pageset {
	uint64_t *k, *v;        /* key + 1 (0: empty) */
	uint8_t *flag;          /* learn: 1 = volatile */
	size_t cap, n;
};

static void ps_put(struct pageset *s, uint64_t key, uint64_t v, uint8_t flag);

static size_t ps_slot(const struct pageset *s, uint64_t key)
{
	size_t i = (size_t)((key + 1) * 0x9e3779b97f4a7c15ull) & (s->cap - 1);

	while (s->k[i] && s->k[i] != key + 1)
		i = (i + 1) & (s->cap - 1);
	return i;
}

static void ps_grow(struct pageset *s)
{
	struct pageset o = *s;

	s->cap = o.cap ? o.cap * 2 : 1024;
	s->k = calloc(s->cap, sizeof(*s->k));
	s->v = calloc(s->cap, sizeof(*s->v));
	s->flag = calloc(s->cap, 1);
	s->n = 0;
	for (size_t i = 0; i < o.cap; i++)
		if (o.k[i])
			ps_put(s, o.k[i] - 1, o.v[i], o.flag[i]);
	free(o.k);
	free(o.v);
	free(o.flag);
}

static void ps_put(struct pageset *s, uint64_t key, uint64_t v, uint8_t flag)
{
	if ((s->n + 1) * 2 > s->cap)
		ps_grow(s);
	size_t i = ps_slot(s, key);

	if (!s->k[i]) {
		s->k[i] = key + 1;
		s->n++;
	}
	s->v[i] = v;
	s->flag[i] |= flag;
}

static bool ps_get(const struct pageset *s, uint64_t key, uint64_t *v, uint8_t *flag)
{
	if (!s || !s->cap)
		return false;
	size_t i = ps_slot(s, key);

	if (!s->k[i])
		return false;
	if (v)
		*v = s->v[i];
	if (flag)
		*flag = s->flag[i];
	return true;
}

static void ps_free(struct pageset *s)
{
	free(s->k);
	free(s->v);
	free(s->flag);
	memset(s, 0, sizeof(*s));
}

/* A page of an EXPECT record: record number and page index within it. */
static uint64_t page_key(uint64_t recno, uint64_t page)
{
	return (recno << 24) | (page & 0xffffff);
}

/* Lines "<recno> <page>" (mask) or "<recno> <page> <hash>" (save). */
static int ps_load(const char *path, struct pageset *s, bool with_hash)
{
	FILE *f = fopen(path, "re");
	char line[128];

	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f)) {
		unsigned long long rec, pg, h = 0;
		int n = sscanf(line, "%llu %llu %llx", &rec, &pg, &h);

		if (n >= 2 && (!with_hash || n == 3))
			ps_put(s, page_key(rec, pg), h, 1);
	}
	fclose(f);
	return 0;
}

/* ------------------------------------------------------------ state */
struct rbo {
	uint32_t h;
	uint64_t size, flags;
	uint64_t va;            /* first GPU mapping in the recording */
	void *map;
	uint64_t *ts;           /* offsets of the job timestamps written here */
	uint32_t nts;
};

static void rbo_free(struct rbo *b)
{
	free(b->ts);
	free(b);
}

#define MAX_RFD 1024

struct rfd {
	int fd;
	struct hm bo, vm, ctx, fl, hwrt, so;
	uint32_t scratch;       /* vm_churn: a BO to map and unmap */
	bool has_ts;            /* the driver and the firmware write job timestamps */
};

struct pending {
	int fd;
	uint32_t so;
};

/* Jobs translated and ready to submit (one recorded submission, or several merged). */
struct batch {
	struct rfd *f;
	uint32_t n, cap;
	struct drm_pvr_job *jobs;
	struct drm_pvr_sync_op **ops;   /* each with room for 2 extra ops */
	uint32_t *nops;
	uint32_t *priv;
	void **owned;                   /* mutated stream copies */
	uint64_t *ts;                   /* timestamp addresses, or 0 */
	uint32_t records;               /* recorded submissions in the batch */
};

struct rp {
	const struct replay_opts *ro;
	struct replay_stats *st;
	struct dev *d;
	const char *devpath;
	struct rfd *f[MAX_RFD];
	struct pending *pend;
	size_t npend, cappend;
	bool need_drain;
	uint64_t recno;
	unsigned printed;
	enum result res;
	struct batch b;
	uint64_t rng;
	uint32_t submit_no;             /* recorded submissions seen (1-based after increment) */
	struct pageset mask;
	FILE *save;
	FILE *timing;
	uint64_t last_submit_ns;
	char trace_path[PATH_MAX];
	char trace_orig[32];
	uint32_t trace_flip;
	uint32_t churn_slot;
	bool stop;
	bool refused;           /* a lost context refused a submission: its fences never come */
};

static constexpr uint32_t MISSING = 0xdead0000u;

static uint32_t tr(const struct hm *m, uint32_t h)
{
	uint64_t v;

	if (!h)
		return 0;
	return hm_get(m, h, &v) ? (uint32_t)v : MISSING | (h & 0xffff);
}

static bool say(struct rp *p)
{
	return p->ro->verbose >= 0 && (p->ro->verbose > 0 || p->printed++ < 20);
}

/* Recorded result vs replayed result: only success vs failure is compared. */
static void cmp_ret(struct rp *p, int32_t rec, int got, const char *what)
{
	if ((rec == 0) == (got == 0))
		return;
	if (rec == 0 && got == -EIO && strcmp(what, "SUBMIT_JOBS") == 0)
		p->refused = true;
	if (p->refused) {
		/* what a lost context leaves behind is a job error, not a wrong ioctl */
		p->res = result_worse(p->res, R_JOBERR);
		if (say(p))
			fprintf(stderr, "  record %llu: %s after a lost context: %s\n",
				(unsigned long long)p->recno, what, errname(got));
		return;
	}
	p->st->ioctl_mismatch++;
	p->res = result_worse(p->res, R_FAIL);
	if (say(p))
		fprintf(stderr, "  record %llu: %s: recorded %s, replay %s\n",
			(unsigned long long)p->recno, what, errname(rec), errname(got));
}

static struct rfd *getf(struct rp *p, uint32_t id)
{
	return id < MAX_RFD ? p->f[id] : nullptr;
}

/* Wait for every job submitted so far; count fence errors. */
static enum result drain(struct rp *p)
{
	const uint64_t to = (uint64_t)OPT(p->ro->timeout_s, 30u) * 1000000000ull;
	enum result r = R_PASS;

	for (size_t i = 0; i < p->npend; i++) {
		struct pending *q = &p->pend[i];
		int e = syncobj_wait(q->fd, q->so, to);

		if (e == -ETIME || e == -ETIMEDOUT) {
			p->st->timeouts++;
			r = R_TIMEOUT;
			if (say(p))
				fprintf(stderr, "  record %llu: a job did not finish in %u s\n",
					(unsigned long long)p->recno, OPT(p->ro->timeout_s, 30u));
			break;
		}
		int s = syncobj_status(q->fd, q->so);

		if (s < 0) {
			p->st->job_errors++;
			if (r == R_PASS)
				r = R_JOBERR;
			if (say(p))
				fprintf(stderr, "  record %llu: a job finished with %s\n",
					(unsigned long long)p->recno, errname(s));
		}
		syncobj_destroy(q->fd, q->so);
	}
	if (r != R_TIMEOUT)
		p->npend = 0;
	p->need_drain = false;
	p->res = result_worse(p->res, r);
	return r;
}

static void rfd_free(struct rfd *f, bool destroy_ctx)
{
	if (destroy_ctx)
		for (uint32_t s = 0; s < f->ctx.cap; s++)
			if (f->ctx.k[s] && f->ctx.v[s])
				ctx_destroy(f->fd, (uint32_t)f->ctx.v[s]);
	for (uint32_t s = 0; s < f->bo.cap; s++)
		if (f->bo.k[s] && f->bo.v[s]) {
			struct rbo *b = (struct rbo *)(uintptr_t)f->bo.v[s];

			if (b->map)
				munmap(b->map, b->size);
			rbo_free(b);
		}
	close(f->fd);
	hm_free(&f->bo);
	hm_free(&f->vm);
	hm_free(&f->ctx);
	hm_free(&f->fl);
	hm_free(&f->hwrt);
	hm_free(&f->so);
	free(f);
}

static void close_all(struct rp *p, bool destroy_ctx)
{
	for (int i = 0; i < MAX_RFD; i++)
		if (p->f[i]) {
			rfd_free(p->f[i], destroy_ctx);
			p->f[i] = nullptr;
		}
	p->npend = 0;
}

static void *bo_cpu(struct rp *p, struct rfd *f, uint32_t h, struct rbo **out)
{
	uint64_t v;

	*out = nullptr;
	if (!hm_get(&f->bo, h, &v))
		return nullptr;
	struct rbo *b = (struct rbo *)(uintptr_t)v;

	*out = b;
	if (!b->map) {
		int e = bo_mmap(f->fd, b->h, b->size, &b->map);

		if (e) {
			if (say(p))
				fprintf(stderr, "  record %llu: mmap of BO %u: %s\n",
					(unsigned long long)p->recno, h, errname(e));
			b->map = nullptr;
		}
	}
	return b->map;
}

/* ------------------------------------------------------------ recombination hooks */
/* Map and unmap a scratch BO in every VM of every fd: MMU cache flushes between jobs. */
static void vm_churn(struct rp *p)
{
	const struct drm_pvr_heap *g = &p->d->heaps[DRM_PVR_HEAP_GENERAL];
	const uint64_t SZ = 64 << 10;
	/* the top 16 MiB of the general heap; recordings allocate from the bottom */
	uint64_t va = g->base + g->size - (16ull << 20) + (uint64_t)(p->churn_slot++ % 256) * SZ;

	for (int i = 0; i < MAX_RFD; i++) {
		struct rfd *f = p->f[i];

		if (!f)
			continue;
		if (!f->scratch && bo_create(f->fd, SZ, 0, &f->scratch))
			continue;
		for (uint32_t s = 0; s < f->vm.cap; s++)
			if (f->vm.k[s] && f->vm.v[s]) {
				uint32_t vm = (uint32_t)f->vm.v[s];

				if (vm_map(f->fd, vm, va, f->scratch, 0, SZ) == 0)
					vm_unmap(f->fd, vm, va, SZ);
			}
	}
}

static void trace_toggle(struct rp *p)
{
	if (!p->trace_path[0])
		return;
	unsigned long orig = strtoul(p->trace_orig, nullptr, 0);
	char v[32];

	snprintf(v, sizeof(v), "0x%lx", (p->trace_flip++ & 1) ? orig : (orig ? 0ul : 0x80007ffeul));
	sysfs_write(p->trace_path, v);
}

static void pm_pause(struct rp *p)
{
	if (drain(p) == R_TIMEOUT)
		return;
	uint32_t to = autosuspend_delay_ms(p->devpath) + 3000;

	if (wait_runtime_status(p->devpath, "suspended", to) == 0)
		p->st->pm_waits++;
	else
		p->st->pm_missed++;
}

/* ------------------------------------------------------------ mutation */
/*
 * Reseed the mutation generator for one decision point (a job of a
 * submission, or a context), so that a submission gets the same mutations
 * whether the others are mutated or not: --mutate-only N then repeats exactly
 * the mutations submission N got in the full run.
 */
static void rng_at(struct rp *p, uint64_t point)
{
	uint64_t z = p->ro->mutate_seed + point * 0x9e3779b97f4a7c15ull;

	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	p->rng = (z ^ (z >> 31)) | 1;
}

static void note_mutated_submission(struct rp *p)
{
	struct replay_stats *st = p->st;

	if (st->n_mut_subs && st->mut_subs[st->n_mut_subs - 1] == p->submit_no)
		return;
	if (st->n_mut_subs < sizeof(st->mut_subs) / sizeof(st->mut_subs[0]))
		st->mut_subs[st->n_mut_subs++] = p->submit_no;
}

static bool mutate_now(struct rp *p)
{
	const struct replay_opts *ro = p->ro;

	if (!ro->mutate_seed)
		return false;
	if (ro->mutate_only && p->submit_no != ro->mutate_only)
		return false;
	return rng_below(&p->rng, 100) < OPT(ro->mutate_rate, 10u);
}

static const uint32_t job_flag_mask[4] = {
	DRM_PVR_SUBMIT_JOB_GEOM_CMD_FLAGS_MASK, DRM_PVR_SUBMIT_JOB_FRAG_CMD_FLAGS_MASK,
	DRM_PVR_SUBMIT_JOB_COMPUTE_CMD_FLAGS_MASK, DRM_PVR_SUBMIT_JOB_TRANSFER_CMD_FLAGS_MASK,
};

/* Flip one bit of one 32-bit word after the stream header. Returns the copy. */
static void *mutate_words(struct rp *p, const void *src, uint32_t len, const char *what, uint32_t job)
{
	if (len < 12)
		return nullptr;
	uint8_t *c = malloc(len);

	memcpy(c, src, len);
	uint32_t words = len / 4;
	uint32_t w = 2 + rng_below(&p->rng, words - 2);
	uint32_t bit = rng_below(&p->rng, 32);
	uint32_t old, nw;

	memcpy(&old, c + w * 4, 4);
	nw = old ^ (1u << bit);
	memcpy(c + w * 4, &nw, 4);
	p->st->mutations++;
	if (p->ro->verbose >= 0)
		fprintf(stderr, "  mutate: record %llu submission %u %s %u word %u: 0x%08x -> 0x%08x\n",
			(unsigned long long)p->recno, p->submit_no, what, job, w, old, nw);
	return c;
}

/* ------------------------------------------------------------ batches */
static void batch_reserve(struct batch *b, uint32_t n)
{
	if (b->n + n <= b->cap)
		return;
	uint32_t cap = b->cap ? b->cap : 16;

	while (cap < b->n + n)
		cap *= 2;
	b->jobs = realloc(b->jobs, cap * sizeof(*b->jobs));
	b->ops = realloc(b->ops, cap * sizeof(*b->ops));
	b->nops = realloc(b->nops, cap * sizeof(*b->nops));
	b->priv = realloc(b->priv, cap * sizeof(*b->priv));
	b->owned = realloc(b->owned, cap * sizeof(*b->owned));
	b->ts = realloc(b->ts, cap * sizeof(*b->ts));
	b->cap = cap;
}

static void batch_clear(struct batch *b)
{
	for (uint32_t i = 0; i < b->n; i++) {
		free(b->ops[i]);
		free(b->owned[i]);
	}
	b->n = 0;
	b->records = 0;
	b->f = nullptr;
}

/* Remember where a job writes its timestamp: the time there differs in every run. */
static void ts_note(struct rp *p, struct rfd *f, uint64_t addr)
{
	p->st->ts_jobs++;
	for (uint32_t s = 0; s < f->bo.cap; s++) {
		struct rbo *b = f->bo.k[s] ? (struct rbo *)(uintptr_t)f->bo.v[s] : nullptr;

		if (!b || !b->va || addr < b->va || addr - b->va + sizeof(struct job_timestamp) > b->size)
			continue;
		for (uint32_t i = 0; i < b->nts; i++)
			if (b->ts[i] == addr - b->va)
				return;
		uint64_t *t = realloc(b->ts, (b->nts + 1) * sizeof(*t));

		if (!t)
			return;
		b->ts = t;
		b->ts[b->nts++] = addr - b->va;
		return;
	}
}

/*
 * Zero the times written in [off, off + n) of a BO, in copies of both sides of the
 * comparison. That a timestamp was written is still compared, unless this device has none.
 */
static bool ts_hide(const struct rfd *f, const struct rbo *b, uint64_t off, uint64_t n,
		    const uint8_t **got, const uint8_t **want)
{
	static uint8_t g[4096], w[4096];
	const size_t len = f->has_ts ? sizeof(((struct job_timestamp *)nullptr)->time_ns) :
				       sizeof(struct job_timestamp);
	bool any = false;

	for (uint32_t i = 0; i < b->nts; i++) {
		if (b->ts[i] < off || b->ts[i] + sizeof(struct job_timestamp) > off + n)
			continue;
		if (!any) {
			memcpy(g, *got, n);
			memcpy(w, *want, n);
		}
		any = true;
		memset(g + (b->ts[i] - off), 0, len);
		memset(w + (b->ts[i] - off), 0, len);
	}
	if (any) {
		*got = g;
		*want = w;
	}
	return any;
}

/* Translate one recorded submission into the batch. */
static void drop_job(struct rp *p, struct rfd *f, const struct drm_pvr_sync_op *rops, uint32_t n,
		     uint32_t idx);

static int batch_add(struct rp *p, struct rfd *f, const struct rec_submit *s, const uint8_t *end)
{
	const uint8_t *q = (const uint8_t *)(s + 1);
	struct batch *b = &p->b;

	batch_reserve(b, s->njobs);
	b->f = f;
	b->records++;
	for (uint32_t i = 0; i < s->njobs; i++) {
		const struct rec_job *rj = (const void *)q;

		if (q + sizeof(*rj) > end)
			return -EPROTO;
		q += sizeof(*rj);
		const uint8_t *stream = q;

		q += rec_pad8(rj->stream_len);
		const struct drm_pvr_sync_op *rops = (const void *)q;

		q += (size_t)rj->nsync * sizeof(*rops);
		const uint64_t *ext = (const void *)q;

		q += rec_pad8(rj->ext_len);
		if (q > end)
			return -EPROTO;
		if (rj->type == DRM_PVR_JOB_TYPE_COMPUTE || rj->type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG) {
			if (++p->st->droppable_jobs == p->ro->drop_job) {
				drop_job(p, f, rops, rj->nsync, i);
				continue;
			}
		}
		uint32_t k = b->n++;

		b->ops[k] = calloc(rj->nsync + 2, sizeof(**b->ops));
		for (uint32_t o = 0; o < rj->nsync; o++) {
			b->ops[k][o] = rops[o];
			b->ops[k][o].handle = tr(&f->so, rops[o].handle);
		}
		b->nops[k] = rj->nsync;
		b->priv[k] = 0;
		b->owned[k] = nullptr;
		b->ts[k] = rj->ext_len >= sizeof(*ext) ? *ext : 0;
		if (b->ts[k])
			ts_note(p, f, b->ts[k]);
		if (b->ts[k] && !f->has_ts) {
			b->ts[k] = 0;
			p->st->ts_dropped++;
		}
		uint32_t flags = rj->flags;

		if (p->ro->mutate_seed)
			rng_at(p, ((uint64_t)p->submit_no << 8) | i);
		if (p->ro->mutate_regs && mutate_now(p)) {
			b->owned[k] = mutate_words(p, stream, rj->stream_len, "job", i);
			note_mutated_submission(p);
		}
		if (p->ro->mutate_flags && rj->type < 4 && mutate_now(p)) {
			uint32_t m = job_flag_mask[rj->type];
			uint32_t nf = flags ^ ((uint32_t)rng_next(&p->rng) & m);

			if (p->ro->verbose >= 0)
				fprintf(stderr, "  mutate: record %llu submission %u job %u flags 0x%x -> 0x%x\n",
					(unsigned long long)p->recno, p->submit_no, i, flags, nf);
			flags = nf;
			p->st->mutations++;
			note_mutated_submission(p);
		}
		b->jobs[k] = (struct drm_pvr_job){
			.type = rj->type, .context_handle = tr(&f->ctx, rj->context), .flags = flags,
			.cmd_stream_len = rj->stream_len,
			.cmd_stream = (uint64_t)(uintptr_t)(b->owned[k] ? b->owned[k] : stream),
			.hwrt = { .set_handle = tr(&f->hwrt, rj->hwrt_set), .data_index = rj->hwrt_index },
		};
	}
	return 0;
}

/*
 * --drop-job: the job is not submitted; its signal operations are done by the
 * CPU at once, so whatever waits for it still runs, on the data the job did
 * not write. Nothing malformed reaches the GPU.
 */
static void drop_job(struct rp *p, struct rfd *f, const struct drm_pvr_sync_op *rops, uint32_t n,
		     uint32_t idx)
{
	for (uint32_t o = 0; o < n; o++) {
		if (!(rops[o].flags & DRM_PVR_SYNC_OP_FLAG_SIGNAL))
			continue;
		uint32_t h = tr(&f->so, rops[o].handle);
		uint64_t pt = rops[o].value;

		if ((rops[o].flags & DRM_PVR_SYNC_OP_FLAG_HANDLE_TYPE_MASK) ==
		    DRM_PVR_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ && pt) {
			struct drm_syncobj_timeline_array a = {
				.handles = (uint64_t)(uintptr_t)&h, .points = (uint64_t)(uintptr_t)&pt,
				.count_handles = 1,
			};
			xioctl(f->fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a);
		} else {
			struct drm_syncobj_array a = { .handles = (uint64_t)(uintptr_t)&h, .count_handles = 1 };

			xioctl(f->fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &a);
		}
	}
	p->st->dropped_jobs++;
	if (p->ro->verbose >= 0)
		fprintf(stderr, "  drop: record %llu submission %u job %u (compute/transfer job %llu)\n",
			(unsigned long long)p->recno, p->submit_no, idx,
			(unsigned long long)p->st->droppable_jobs);
}

/* submit(), with the timestamp addresses when there are any. */
static int submit_ts(int fd, const struct drm_pvr_job *jobs, const uint64_t *ts, uint32_t n)
{
	bool any = false;

	for (uint32_t i = 0; i < n; i++)
		any |= ts[i] != 0;
	if (!any)
		return submit(fd, jobs, n);
	struct job_ts *j = calloc(n, sizeof(*j));

	if (!j)
		return -ENOMEM;
	for (uint32_t i = 0; i < n; i++)
		j[i] = (struct job_ts){ .job = jobs[i], .timestamp_addr = ts[i] };
	struct drm_pvr_ioctl_submit_jobs_args a = { .jobs = DRM_PVR_OBJ_ARRAY(n, j) };
	int e = xioctl(fd, DRM_IOCTL_PVR_SUBMIT_JOBS, &a);

	free(j);
	return e;
}

/* Submit jobs [from, from + n) of the batch as one ioctl. `chain`: wait for this syncobj first. */
static int batch_issue(struct rp *p, uint32_t from, uint32_t n, uint32_t chain)
{
	struct batch *b = &p->b;
	struct rfd *f = b->f;

	if (p->ro->vm_churn)
		vm_churn(p);
	if (p->ro->trace_toggle)
		trace_toggle(p);
	if (p->ro->pm_pause && (p->st->submits % p->ro->pm_pause) == 0)
		pm_pause(p);
	/* a drain (serialize, pm pause) already waited for and destroyed the chain syncobj */
	if (chain) {
		bool live = false;

		for (size_t k = 0; k < p->npend && !live; k++)
			live = p->pend[k].so == chain && p->pend[k].fd == f->fd;
		if (!live)
			chain = 0;
	}
	for (uint32_t i = from; i < from + n; i++) {
		uint32_t no = b->nops[i];

		if (chain && i == from)
			b->ops[i][no++] = (struct drm_pvr_sync_op){ .handle = chain,
								    .flags = DRM_PVR_SYNC_OP_FLAG_WAIT };
		if (syncobj_create(f->fd, false, &b->priv[i]) == 0)
			b->ops[i][no++] = (struct drm_pvr_sync_op){ .handle = b->priv[i],
								    .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };
		b->jobs[i].sync_ops = (struct drm_pvr_obj_array)DRM_PVR_OBJ_ARRAY(no, b->ops[i]);
	}
	int e = submit_ts(f->fd, b->jobs + from, b->ts + from, n);

	cmp_ret(p, 0, e, "SUBMIT_JOBS");
	for (uint32_t i = from; i < from + n; i++) {
		if (!b->priv[i])
			continue;
		if (e == 0) {
			if (p->npend == p->cappend) {
				p->cappend = p->cappend ? p->cappend * 2 : 256;
				p->pend = realloc(p->pend, p->cappend * sizeof(*p->pend));
			}
			p->pend[p->npend++] = (struct pending){ f->fd, b->priv[i] };
		} else {
			syncobj_destroy(f->fd, b->priv[i]);
			b->priv[i] = 0;
		}
	}
	if (e == 0) {
		p->last_submit_ns = now_ns();
		p->st->submits++;
		p->st->jobs += n;
		p->need_drain = true;
		if (p->ro->serialize && drain(p) == R_TIMEOUT)
			p->stop = true;
	}
	return e;
}

/*
 * Between a geometry job and its fragment job: let the geometry end, and leave the
 * GPU with nothing to do for gap_ms, long enough for the kernel to power it off.
 */
static void geometry_gap(struct rp *p)
{
	char st[32];

	if (p->ro->gap_max && p->st->gaps >= p->ro->gap_max)
		return;
	if (drain(p) == R_TIMEOUT) {
		p->stop = true;
		return;
	}
	usleep(p->ro->gap_ms * 1000);
	p->st->gaps++;
	if (!dev_power_read(p->devpath, "runtime_status", st, sizeof(st)) && !strcmp(st, "suspended"))
		p->st->gaps_off++;
}

/* Submit the batch: whole, or job by job (split). Then the abort point. */
static void batch_flush(struct rp *p)
{
	struct batch *b = &p->b;

	if (!b->n) {
		batch_clear(b);
		return;
	}
	if (p->ro->split || p->ro->gap_ms) {
		uint32_t prev = 0;

		for (uint32_t i = 0; i < b->n && !p->stop; i++) {
			if (batch_issue(p, i, 1, prev))
				continue;
			prev = b->priv[i];
			if (p->ro->gap_ms && b->jobs[i].type == DRM_PVR_JOB_TYPE_GEOMETRY)
				geometry_gap(p);
		}
	} else {
		batch_issue(p, 0, b->n, 0);
	}
	batch_clear(b);
	if (!p->stop && p->ro->abort_at && p->ro->abort_mode != ABORT_NONE &&
	    p->st->submits >= p->ro->abort_at) {
		switch (p->ro->abort_mode) {
		case ABORT_KILL:
			fflush(nullptr);
			raise(SIGKILL);
			break;
		case ABORT_DESTROY:
			close_all(p, true);
			break;
		default:
			close_all(p, false);
			break;
		}
		p->stop = true;
	}
}

/* ------------------------------------------------------------ waits and pages */
static void do_wait(struct rp *p, struct rfd *f, const struct rec_wait *w)
{
	if (w->c.ret != 0)
		return;         /* a poll that timed out in the recording */
	if (p->ro->no_wait) {
		p->st->skipped_waits++;
		return;
	}
	if (p->refused) {
		/* some of the fences never come. Every job that was accepted must end */
		if (drain(p) == R_TIMEOUT) {
			p->stop = true;
			if (say(p))
				fprintf(stderr, "  record %llu: an accepted job did not end in %u s\n",
					(unsigned long long)p->recno, OPT(p->ro->timeout_s, 30u));
		}
		return;
	}
	const uint32_t *hs = (const void *)(w + 1);
	const uint64_t *pts = w->timeline ? (const void *)((const uint8_t *)hs + rec_pad8(w->count * 4))
					  : nullptr;
	uint32_t n = w->count, first = 0;
	const uint64_t to = now_ns() + (uint64_t)OPT(p->ro->timeout_s, 30u) * 1000000000ull;

	if (!(w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) && n > 1 && w->first_signaled < n) {
		first = w->first_signaled;
		n = 1;
	}
	uint32_t *th = calloc(n ? n : 1, sizeof(*th));

	for (uint32_t i = 0; i < n; i++)
		th[i] = tr(&f->so, hs[first + i]);
	int e;

	if (pts) {
		struct drm_syncobj_timeline_wait a = {
			.handles = (uint64_t)(uintptr_t)th, .points = (uint64_t)(uintptr_t)(pts + first),
			.timeout_nsec = (int64_t)to, .count_handles = n,
			.flags = w->flags | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
		};
		e = xioctl(f->fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &a);
	} else {
		struct drm_syncobj_wait a = {
			.handles = (uint64_t)(uintptr_t)th, .timeout_nsec = (int64_t)to, .count_handles = n,
			.flags = w->flags | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
		};
		e = xioctl(f->fd, DRM_IOCTL_SYNCOBJ_WAIT, &a);
	}
	free(th);
	p->st->waits++;
	if (e == -ETIME || e == -ETIMEDOUT) {
		p->st->timeouts++;
		p->res = result_worse(p->res, R_TIMEOUT);
		p->stop = true;
		if (say(p))
			fprintf(stderr, "  record %llu: wait did not finish in %u s\n",
				(unsigned long long)p->recno, OPT(p->ro->timeout_s, 30u));
		return;
	}
	cmp_ret(p, 0, e, "SYNCOBJ_WAIT");
	if (e == 0 && p->last_submit_ns) {
		const uint64_t lat = now_ns() - p->last_submit_ns;

		p->st->lat_ns += lat;
		p->st->lat_waits++;
		if (p->timing)
			fprintf(p->timing, "%llu %llu\n", (unsigned long long)p->recno, (unsigned long long)lat);
	}
}

static bool memchr_nonzero(const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (b[i])
			return true;
	return false;
}

static void do_expect(struct rp *p, struct rfd *f, const struct rec_data *d)
{
	const bool learning = p->ro->learn != nullptr;

	if (p->ro->no_compare && !learning && !p->save)
		return;
	if (p->need_drain && drain(p) == R_TIMEOUT) {
		p->stop = true;
		return;
	}
	struct rbo *b;
	const uint8_t *cpu = bo_cpu(p, f, d->handle, &b);
	const uint8_t *exp = (const uint8_t *)(d + 1);
	const size_t pg = 4096;

	if (!cpu || d->offset + d->len > b->size) {
		p->st->bad_pages += d->len / pg;
		p->res = result_worse(p->res, R_FAIL);
		return;
	}
	if (b->flags & BO_CPU_CACHED)
		cache_sync(cpu + d->offset, d->len);
	for (uint64_t off = 0, idx = 0; off < d->len; off += pg, idx++) {
		uint64_t n = d->len - off < pg ? d->len - off : pg;
		uint64_t key = page_key(p->recno, idx);
		const uint8_t *got = cpu + d->offset + off;

		if (ps_get(&p->mask, key, nullptr, nullptr)) {
			p->st->masked_pages++;
			continue;
		}
		p->st->compared_pages++;
		const uint8_t *want = exp + off;

		if (b->nts)
			ts_hide(f, b, d->offset + off, n, &got, &want);
		static uint8_t flipped[4096];

		if (!memchr_nonzero(want, n))
			p->st->zero_pages++;
		if (p->ro->corrupt_expect && p->st->compared_pages % p->ro->corrupt_expect == 0) {
			memcpy(flipped, want, n);
			flipped[(p->st->compared_pages * 61) % n] ^= 0x01;
			want = flipped;
			p->st->corrupted_pages++;
		}
		uint64_t h = page_hash(got, n);
		bool bad = memcmp(got, want, n) != 0;

		if (p->save)
			fprintf(p->save, "%llu %llu %llx\n", (unsigned long long)p->recno,
				(unsigned long long)idx, (unsigned long long)h);
		if (learning) {
			uint64_t prev;
			bool vol = bad || (ps_get(p->ro->learn, key, &prev, nullptr) && prev != h);

			ps_put(p->ro->learn, key, h, vol ? 1 : 0);
			continue;
		}
		if (p->ro->no_compare || !bad)
			continue;
		p->st->bad_pages++;
		p->res = result_worse(p->res, R_FAIL);
		if (!say(p))
			continue;
		uint64_t diff = 0, firstb = n;

		for (uint64_t i = 0; i < n; i++)
			if (got[i] != want[i]) {
				diff++;
				if (firstb == n)
					firstb = i;
			}
		uint32_t gw = 0, ww = 0;
		uint64_t w = firstb & ~3ull;

		if (w + 4 <= n) {
			memcpy(&gw, got + w, 4);
			memcpy(&ww, want + w, 4);
		}
		fprintf(stderr, "  record %llu page %llu: BO %u (%llu bytes, GPU VA 0x%llx) offset 0x%llx: "
			"%llu bytes differ, first at +0x%llx: got 0x%08x expected 0x%08x\n",
			(unsigned long long)p->recno, (unsigned long long)idx, d->handle,
			(unsigned long long)b->size,
			(unsigned long long)(b->va ? b->va + d->offset + off : 0),
			(unsigned long long)(d->offset + off), (unsigned long long)diff,
			(unsigned long long)firstb, gw, ww);
	}
}

/* ------------------------------------------------------------ records */
static void step(struct rp *p, uint32_t type, const uint8_t *pl, uint32_t len)
{
	const uint8_t *end = pl + len;
	const struct rec_common *c = (const void *)pl;
	struct rfd *f = nullptr;
	uint64_t v;
	int e;

	/* a pending merged batch goes out before anything that is not another submission */
	if (p->b.n && (type != REC_SUBMIT || getf(p, c->fd) != p->b.f))
		batch_flush(p);
	if (p->stop)
		return;
	if (type != REC_OPEN && type != REC_NOTE && len >= sizeof(*c)) {	/* a note is text, no fd */
		f = getf(p, c->fd);
		if (!f && type != REC_CLOSE) {
			if (say(p))
				fprintf(stderr, "  record %llu: unknown fd id %u\n",
					(unsigned long long)p->recno, c->fd);
			return;
		}
	}
	switch (type) {
	case REC_OPEN: {
		const struct rec_fd *r = (const void *)pl;

		if (r->fd >= MAX_RFD) {
			p->stop = true;
			return;
		}
		if (p->f[r->fd]) {
			rfd_free(p->f[r->fd], false);
			p->f[r->fd] = nullptr;
		}
		int fd = open(p->devpath, O_RDWR | O_CLOEXEC);

		if (fd < 0) {
			fprintf(stderr, "  %s: %s\n", p->devpath, strerror(errno));
			p->res = R_SETUP;
			p->stop = true;
			return;
		}
		p->f[r->fd] = calloc(1, sizeof(struct rfd));
		p->f[r->fd]->fd = fd;
		struct drm_pvr_dev_query_fw_info fi = { 0 };
		uint32_t sz = sizeof(fi);

		p->f[r->fd]->has_ts = pvr_query(fd, DRM_PVR_DEV_QUERY_FW_INFO_GET, &fi, &sz) == 0 &&
				      (fi._padding_4 & FW_INFO_TIMESTAMPS);
		break;
	}
	case REC_CLOSE: {
		const struct rec_fd *r = (const void *)pl;

		if (r->fd < MAX_RFD && p->f[r->fd]) {
			if (p->need_drain)
				drain(p);
			rfd_free(p->f[r->fd], false);
			p->f[r->fd] = nullptr;
		}
		break;
	}
	case REC_GPU_INFO: {
		const struct rec_gpu_info *r = (const void *)pl;

		if (r->gpu_id != p->d->gpu_id) {
			fprintf(stderr, "  recorded on GPU 0x%016llx, this is 0x%016llx\n",
				(unsigned long long)r->gpu_id, (unsigned long long)p->d->gpu_id);
			p->res = R_SETUP;
			p->stop = true;
		}
		break;
	}
	case REC_BO_CREATE: {
		const struct rec_bo_create *r = (const void *)pl;
		uint64_t flags = r->flags;
		uint32_t h = 0;

		e = bo_create(f->fd, r->size, flags, &h);
		if (e == -EINVAL && r->c.ret == 0 && (flags & BO_CPU_CACHED)) {
			/* a driver without cached memory: the GPU sees no difference */
			flags &= ~BO_CPU_CACHED;
			e = bo_create(f->fd, r->size, flags, &h);
		}
		cmp_ret(p, r->c.ret, e, "CREATE_BO");
		if (e == 0 && r->c.ret == 0) {
			struct rbo *b = calloc(1, sizeof(*b));

			*b = (struct rbo){ .h = h, .size = r->size, .flags = flags };
			if (hm_get(&f->bo, r->handle, &v))
				rbo_free((struct rbo *)(uintptr_t)v);
			hm_put(&f->bo, r->handle, (uint64_t)(uintptr_t)b);
		} else if (e == 0) {
			gem_close(f->fd, h);
		}
		break;
	}
	case REC_GEM_CLOSE: {
		const struct rec_handle *r = (const void *)pl;

		if (hm_get(&f->bo, r->handle, &v)) {
			struct rbo *b = (struct rbo *)(uintptr_t)v;

			if (b->map)
				munmap(b->map, b->size);
			e = gem_close(f->fd, b->h);
			rbo_free(b);
			hm_put(&f->bo, r->handle, 0);
		} else {
			e = gem_close(f->fd, MISSING);
		}
		cmp_ret(p, r->c.ret, e, "GEM_CLOSE");
		break;
	}
	case REC_VM_CREATE: {
		const struct rec_handle *r = (const void *)pl;
		uint32_t h;

		e = vm_create(f->fd, &h);
		cmp_ret(p, r->c.ret, e, "CREATE_VM_CONTEXT");
		if (!e)
			hm_put(&f->vm, r->handle, h);
		break;
	}
	case REC_VM_DESTROY: {
		const struct rec_handle *r = (const void *)pl;

		e = vm_destroy(f->fd, tr(&f->vm, r->handle));
		cmp_ret(p, r->c.ret, e, "DESTROY_VM_CONTEXT");
		hm_put(&f->vm, r->handle, 0);
		break;
	}
	case REC_VM_MAP: {
		const struct rec_vm_map *r = (const void *)pl;
		uint32_t bh = MISSING;

		if (hm_get(&f->bo, r->bo, &v)) {
			struct rbo *b = (struct rbo *)(uintptr_t)v;

			bh = b->h;
			if (!b->va && r->offset == 0)
				b->va = r->va;
		}
		struct drm_pvr_ioctl_vm_map_args a = {
			.vm_context_handle = tr(&f->vm, r->vm), .flags = r->flags, .device_addr = r->va,
			.handle = bh, .offset = r->offset, .size = r->size,
		};
		e = xioctl(f->fd, DRM_IOCTL_PVR_VM_MAP, &a);
		cmp_ret(p, r->c.ret, e, "VM_MAP");
		break;
	}
	case REC_VM_UNMAP: {
		const struct rec_vm_unmap *r = (const void *)pl;

		e = vm_unmap(f->fd, tr(&f->vm, r->vm), r->va, r->size);
		cmp_ret(p, r->c.ret, e, "VM_UNMAP");
		break;
	}
	case REC_CTX_CREATE: {
		const struct rec_ctx_create *r = (const void *)pl;
		int32_t prio = p->ro->prio_override == INT32_MIN ? r->priority : p->ro->prio_override;
		void *state = nullptr;

		if (p->ro->mutate_seed)
			rng_at(p, (1ull << 62) | p->recno);
		if (p->ro->mutate_ctx && r->state_len && mutate_now(p)) {
			state = mutate_words(p, r + 1, r->state_len, "context", r->type);
			p->st->mut_ctx = true;
		}
		struct drm_pvr_ioctl_create_context_args a = {
			.type = r->type, .flags = r->flags, .priority = prio,
			.static_context_state = r->state_len
				? (uint64_t)(uintptr_t)(state ? state : (const void *)(r + 1)) : 0,
			.static_context_state_len = r->state_len,
			.vm_context_handle = tr(&f->vm, r->vm), .callstack_addr = r->callstack_addr,
		};
		e = xioctl(f->fd, DRM_IOCTL_PVR_CREATE_CONTEXT, &a);
		free(state);
		cmp_ret(p, r->c.ret, e, "CREATE_CONTEXT");
		if (!e && r->c.ret == 0)
			hm_put(&f->ctx, r->handle, a.handle);
		else if (!e)
			ctx_destroy(f->fd, a.handle);
		break;
	}
	case REC_CTX_DESTROY: {
		const struct rec_handle *r = (const void *)pl;

		e = ctx_destroy(f->fd, tr(&f->ctx, r->handle));
		cmp_ret(p, r->c.ret, e, "DESTROY_CONTEXT");
		hm_put(&f->ctx, r->handle, 0);
		break;
	}
	case REC_FL_CREATE: {
		const struct rec_fl_create *r = (const void *)pl;
		uint32_t h, initial = r->initial, grow = r->grow;

		if (p->ro->shrink_freelists) {
			uint32_t min = (uint32_t)((p->d->rt.free_list_min_pages + 3) & ~3ull);

			if (r->max > min) {
				initial = min;
				grow = r->max - min < 16 ? 4 : 16;
			}
		}
		e = freelist_create(f->fd, tr(&f->vm, r->vm), r->va, initial, r->max, grow,
				    r->threshold, &h);
		cmp_ret(p, r->c.ret, e, "CREATE_FREE_LIST");
		if (!e && r->c.ret == 0)
			hm_put(&f->fl, r->handle, h);
		else if (!e)
			freelist_destroy(f->fd, h);
		break;
	}
	case REC_FL_DESTROY: {
		const struct rec_handle *r = (const void *)pl;

		e = freelist_destroy(f->fd, tr(&f->fl, r->handle));
		cmp_ret(p, r->c.ret, e, "DESTROY_FREE_LIST");
		hm_put(&f->fl, r->handle, 0);
		break;
	}
	case REC_HWRT_CREATE: {
		const struct rec_hwrt_create *r = (const void *)pl;
		struct drm_pvr_ioctl_create_hwrt_dataset_args a = r->args;

		a.free_list_handles[0] = tr(&f->fl, a.free_list_handles[0]);
		a.free_list_handles[1] = tr(&f->fl, a.free_list_handles[1]);
		a.handle = 0;
		e = hwrt_create(f->fd, &a);
		cmp_ret(p, r->c.ret, e, "CREATE_HWRT_DATASET");
		if (!e && r->c.ret == 0)
			hm_put(&f->hwrt, r->args.handle, a.handle);
		else if (!e)
			hwrt_destroy(f->fd, a.handle);
		break;
	}
	case REC_HWRT_DESTROY: {
		const struct rec_handle *r = (const void *)pl;

		e = hwrt_destroy(f->fd, tr(&f->hwrt, r->handle));
		cmp_ret(p, r->c.ret, e, "DESTROY_HWRT_DATASET");
		hm_put(&f->hwrt, r->handle, 0);
		break;
	}
	case REC_SUBMIT: {
		const struct rec_submit *r = (const void *)pl;

		if (r->c.ret != 0)
			break;  /* refused in the recording too; nothing to repeat */
		p->submit_no++;
		if (batch_add(p, f, r, end) == -EPROTO) {
			batch_clear(&p->b);
			p->stop = true;
			break;
		}
		if (!p->ro->merge)
			batch_flush(p);
		break;
	}
	case REC_SYNCOBJ_CREATE: {
		const struct rec_syncobj *r = (const void *)pl;
		struct drm_syncobj_create a = { .flags = r->flags };

		e = xioctl(f->fd, DRM_IOCTL_SYNCOBJ_CREATE, &a);
		cmp_ret(p, r->c.ret, e, "SYNCOBJ_CREATE");
		if (!e)
			hm_put(&f->so, r->handle, a.handle);
		break;
	}
	case REC_SYNCOBJ_DESTROY: {
		const struct rec_handle *r = (const void *)pl;

		e = syncobj_destroy(f->fd, tr(&f->so, r->handle));
		cmp_ret(p, r->c.ret, e, "SYNCOBJ_DESTROY");
		hm_put(&f->so, r->handle, 0);
		break;
	}
	case REC_SYNCOBJ_IMPORT: {
		const struct rec_syncobj *r = (const void *)pl;

		if (r->c.ret != 0)
			break;
		if (r->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) {
			/* the imported fence was an earlier job: wait for all, then signal */
			if (p->need_drain && drain(p) == R_TIMEOUT) {
				p->stop = true;
				break;
			}
			uint32_t h = tr(&f->so, r->handle);
			struct drm_syncobj_array a = { .handles = (uint64_t)(uintptr_t)&h, .count_handles = 1 };

			xioctl(f->fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &a);
		} else {
			uint32_t h;

			if (syncobj_create(f->fd, true, &h) == 0)
				hm_put(&f->so, r->handle, h);
		}
		break;
	}
	case REC_SYNCOBJ_WAIT:
		do_wait(p, f, (const void *)pl);
		break;
	case REC_SYNCOBJ_RESET:
	case REC_SYNCOBJ_SIGNAL: {
		const struct rec_handles *r = (const void *)pl;
		const uint32_t *hs = (const void *)(r + 1);
		const uint64_t *pts = r->timeline ? (const void *)((const uint8_t *)hs + rec_pad8(r->count * 4))
						  : nullptr;
		uint32_t *th = calloc(r->count ? r->count : 1, sizeof(*th));

		for (uint32_t i = 0; i < r->count; i++)
			th[i] = tr(&f->so, hs[i]);
		if (pts) {
			struct drm_syncobj_timeline_array a = {
				.handles = (uint64_t)(uintptr_t)th, .points = (uint64_t)(uintptr_t)pts,
				.count_handles = r->count,
			};
			e = xioctl(f->fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &a);
		} else {
			struct drm_syncobj_array a = { .handles = (uint64_t)(uintptr_t)th,
						       .count_handles = r->count };
			e = xioctl(f->fd, type == REC_SYNCOBJ_RESET ? DRM_IOCTL_SYNCOBJ_RESET
								    : DRM_IOCTL_SYNCOBJ_SIGNAL, &a);
		}
		free(th);
		cmp_ret(p, r->c.ret, e, type == REC_SYNCOBJ_RESET ? "SYNCOBJ_RESET" : "SYNCOBJ_SIGNAL");
		break;
	}
	case REC_SYNCOBJ_TRANSFER: {
		const struct rec_transfer *r = (const void *)pl;
		struct drm_syncobj_transfer a = {
			.src_handle = tr(&f->so, r->src), .dst_handle = tr(&f->so, r->dst),
			.src_point = r->src_point, .dst_point = r->dst_point, .flags = r->flags,
		};

		e = xioctl(f->fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &a);
		cmp_ret(p, r->c.ret, e, "SYNCOBJ_TRANSFER");
		break;
	}
	case REC_UPLOAD: {
		const struct rec_data *d = (const void *)pl;
		struct rbo *b;
		uint8_t *cpu = bo_cpu(p, f, d->handle, &b);

		if (cpu && d->offset + d->len <= b->size) {
			memcpy(cpu + d->offset, d + 1, d->len);
			if (b->flags & BO_CPU_CACHED)
				cache_sync(cpu + d->offset, d->len);
			p->st->uploads++;
		} else {
			cmp_ret(p, 0, -EINVAL, "upload into a BO this run cannot map");
		}
		break;
	}
	case REC_EXPECT:
		do_expect(p, f, (const void *)pl);
		break;
	case REC_NOTE:
		if (len && strstr((const char *)pl, "PROPRIETARY") && p->ro->verbose >= 0)
			fprintf(stderr, "  this recording was made on the proprietary firmware: test-tooling "
				"data only\n");
		break;
	case REC_OTHER_IOCTL: {
		const struct rec_other *r = (const void *)pl;

		if (say(p))
			fprintf(stderr, "  record %llu: ioctl 0x%08x is not replayed\n",
				(unsigned long long)p->recno, r->request);
		break;
	}
	default:
		break;
	}
}

/* ------------------------------------------------------------ file */
struct recfile {
	uint8_t *base;
	size_t size;
};

static int rec_open(const char *path, struct recfile *rf)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat sb;

	if (fd < 0)
		return -errno;
	if (fstat(fd, &sb) < 0 || (size_t)sb.st_size < sizeof(struct rec_file_hdr)) {
		close(fd);
		return -EINVAL;
	}
	rf->size = (size_t)sb.st_size;
	rf->base = mmap(nullptr, rf->size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (rf->base == MAP_FAILED)
		return -errno;
	const struct rec_file_hdr *h = (const void *)rf->base;

	if (memcmp(h->magic, REC_MAGIC, 8) || h->version < REC_VERSION_MIN ||
	    h->version > REC_VERSION) {
		munmap(rf->base, rf->size);
		fprintf(stderr, "%s: not a linuxfwtest recording (versions %u to %u)\n", path, REC_VERSION_MIN,
			REC_VERSION);
		return -EINVAL;
	}
	if (h->page_size != 4096)
		fprintf(stderr, "%s: recorded with %u-byte pages\n", path, h->page_size);
	return 0;
}

/* Iterate records: cb returns false to stop. A truncated tail is ignored. */
static void rec_each(const struct recfile *rf, bool (*cb)(void *, uint32_t, const uint8_t *, uint32_t),
		     void *ctx)
{
	size_t off = sizeof(struct rec_file_hdr);

	while (off + sizeof(struct rec_hdr) <= rf->size) {
		const struct rec_hdr *h = (const void *)(rf->base + off);

		off += sizeof(*h);
		if (off + h->len > rf->size)
			break;
		if (!cb(ctx, h->type, rf->base + off, h->len))
			break;
		off += h->len;
	}
}

static bool replay_cb(void *ctx, uint32_t type, const uint8_t *pl, uint32_t len)
{
	struct rp *p = ctx;

	p->recno++;
	p->st->records++;
	step(p, type, pl, len);
	return !p->stop;
}

static void count_reset(double ms, const char *msg, void *arg)
{
	(void)ms;
	if (strstr(msg, "context reset notification"))
		((struct replay_stats *)arg)->resets++;
}

static enum result replay_core(const char *devpath, const char *path, const struct replay_opts *ro,
			       struct replay_stats *st)
{
	struct recfile rf;
	struct dev d;
	enum result r = dev_open(&d, devpath);

	if (r != R_PASS)
		return r;
	struct rp *p = calloc(1, sizeof(*p));

	p->ro = ro;
	p->st = st;
	p->d = &d;
	p->devpath = d.path;
	p->rng = ro->mutate_seed;
	if (rec_open(path, &rf) != 0) {
		fprintf(stderr, "linuxfwtest: cannot read %s\n", path);
		dev_close(&d);
		free(p);
		return R_SETUP;
	}
	if (ro->mask && ps_load(ro->mask, &p->mask, false) != 0)
		fprintf(stderr, "linuxfwtest: cannot read mask %s\n", ro->mask);
	if (ro->save && !(p->save = fopen(ro->save, "we")))
		fprintf(stderr, "linuxfwtest: cannot write %s\n", ro->save);
	if (p->save)
		fw_result_header(p->save);
	if (ro->timing && !(p->timing = fopen(ro->timing, "we")))
		fprintf(stderr, "linuxfwtest: cannot write %s\n", ro->timing);
	if (p->timing) {
		fw_result_header(p->timing);
		fprintf(p->timing, "# latency of each recorded wait: <record> <ns since the last submission>\n");
	}
	struct kfollow kf;
	const bool follow = ro->timing && kmsg_follow_open(&kf) == 0;
	const uint64_t t_start = now_ns();

	if (ro->trace_toggle) {
		char dir[PATH_MAX - 32];

		if (fw_debugfs_dir(dir, sizeof(dir)) == 0) {
			snprintf(p->trace_path, sizeof(p->trace_path), "%s/trace_mask", dir);
			if (sysfs_read(p->trace_path, p->trace_orig, sizeof(p->trace_orig)))
				p->trace_path[0] = 0;
		}
		if (!p->trace_path[0])
			fprintf(stderr, "linuxfwtest: no firmware trace_mask in debugfs; not toggling\n");
	}
	rec_each(&rf, replay_cb, p);
	if (p->b.n && !p->stop)
		batch_flush(p);
	batch_clear(&p->b);
	if (p->need_drain)
		drain(p);
	st->total_ns = now_ns() - t_start;
	if (follow) {
		kmsg_follow_read(&kf, count_reset, st);
		kmsg_follow_close(&kf);
	}
	if (p->timing) {
		fprintf(p->timing, "# total_ns %llu\n# resets %llu\n", (unsigned long long)st->total_ns,
			(unsigned long long)st->resets);
		fclose(p->timing);
	}
	for (int i = 0; i < MAX_RFD; i++)
		if (p->f[i] && p->f[i]->scratch)
			gem_close(p->f[i]->fd, p->f[i]->scratch);
	close_all(p, false);
	if (p->trace_path[0])
		sysfs_write(p->trace_path, p->trace_orig);
	if (p->save)
		fclose(p->save);
	r = p->res;
	ps_free(&p->mask);
	free(p->b.jobs);
	free(p->b.ops);
	free(p->b.nops);
	free(p->b.priv);
	free(p->b.owned);
	free(p->b.ts);
	free(p->pend);
	free(p);
	munmap(rf.base, rf.size);
	dev_close(&d);
	return r;
}

enum result replay_file(const char *devpath, const char *path, const struct replay_opts *ro,
			struct replay_stats *st)
{
	if (ro->abort_mode != ABORT_KILL)
		return replay_core(devpath, path, ro, st);
	/* the child replays and kills itself after submission abort_at */
	fflush(nullptr);
	pid_t pid = fork();

	if (pid < 0)
		return R_SETUP;
	if (pid == 0)
		_exit((int)replay_core(devpath, path, ro, st));
	int s = 0;

	if (waitpid(pid, &s, 0) != pid)
		return R_SETUP;
	if (WIFSIGNALED(s) && WTERMSIG(s) == SIGKILL)
		return R_PASS;
	if (WIFEXITED(s)) {
		fprintf(stderr, "  replay ended before submission %u (exit %d)\n", ro->abort_at,
			WEXITSTATUS(s));
		return WEXITSTATUS(s) == 0 ? R_SKIP : (enum result)WEXITSTATUS(s);
	}
	return R_FAIL;
}

/* ------------------------------------------------------------ learn / diff */
enum result replay_learn(const char *devpath, const char *path, uint32_t n,
			 const struct replay_opts *ro, const char *mask_out)
{
	struct pageset set = { 0 };
	struct replay_opts lo = *ro;
	enum result worst = R_PASS;

	lo.learn = &set;
	lo.mask = nullptr;
	lo.save = nullptr;
	for (uint32_t i = 0; i < n; i++) {
		struct replay_stats st = { 0 };
		enum result r = replay_core(devpath, path, &lo, &st);

		if (r != R_PASS && r != R_FAIL)
			worst = result_worse(worst, r);
		if (ro->verbose >= 0)
			fprintf(stderr, "  learn run %u of %u: %s, %llu pages\n", i + 1, n, result_name(r),
				(unsigned long long)st.compared_pages);
	}
	FILE *f = fopen(mask_out, "we");
	size_t vol = 0;

	if (!f) {
		ps_free(&set);
		return R_SETUP;
	}
	fw_result_header(f);
	fprintf(f, "# volatile pages of %s: <record> <page>\n", path);
	for (size_t i = 0; i < set.cap; i++)
		if (set.k[i] && set.flag[i]) {
			uint64_t key = set.k[i] - 1;

			fprintf(f, "%llu %llu\n", (unsigned long long)(key >> 24),
				(unsigned long long)(key & 0xffffff));
			vol++;
		}
	fclose(f);
	printf("%s: %zu volatile pages of %zu\n", mask_out, vol, set.n);
	ps_free(&set);
	return worst;
}

enum result replay_diff(const char *a, const char *b, int verbose)
{
	struct pageset sa = { 0 }, sb = { 0 };

	if (ps_load(a, &sa, true) || ps_load(b, &sb, true)) {
		fprintf(stderr, "linuxfwtest: cannot read %s or %s\n", a, b);
		return R_SETUP;
	}
	size_t differ = 0, only_a = 0, only_b = 0, shown = 0;

	printf("note: hash files from a proprietary-firmware run are test-tooling data only\n");

	for (size_t i = 0; i < sa.cap; i++) {
		if (!sa.k[i])
			continue;
		uint64_t key = sa.k[i] - 1, hb;

		if (!ps_get(&sb, key, &hb, nullptr)) {
			only_a++;
			continue;
		}
		if (hb != sa.v[i]) {
			differ++;
			if (verbose > 0 || shown++ < 20)
				printf("  record %llu page %llu differs\n", (unsigned long long)(key >> 24),
				       (unsigned long long)(key & 0xffffff));
		}
	}
	for (size_t i = 0; i < sb.cap; i++)
		if (sb.k[i] && !ps_get(&sa, sb.k[i] - 1, nullptr, nullptr))
			only_b++;
	printf("%s  %zu pages compared, %zu differ, %zu only in %s, %zu only in %s\n",
	       differ || only_a || only_b ? "DIFF" : "SAME", sa.n - only_a, differ, only_a, a, only_b, b);
	ps_free(&sa);
	ps_free(&sb);
	return differ || only_a || only_b ? R_FAIL : R_PASS;
}

/* ------------------------------------------------------------ timing */
struct timing {
	uint64_t *rec, *ns;
	size_t n, cap;
	uint64_t total_ns, resets;
	bool proprietary;
};

static int timing_load(const char *path, struct timing *t)
{
	FILE *f = fopen(path, "re");
	char line[256];

	if (!f)
		return -errno;
	memset(t, 0, sizeof(*t));
	while (fgets(line, sizeof(line), f)) {
		unsigned long long a, b;

		if (strstr(line, "PROPRIETARY"))
			t->proprietary = true;
		if (sscanf(line, "# total_ns %llu", &a) == 1)
			t->total_ns = a;
		else if (sscanf(line, "# resets %llu", &a) == 1)
			t->resets = a;
		else if (line[0] != '#' && sscanf(line, "%llu %llu", &a, &b) == 2) {
			if (t->n == t->cap) {
				t->cap = t->cap ? t->cap * 2 : 1024;
				t->rec = realloc(t->rec, t->cap * sizeof(*t->rec));
				t->ns = realloc(t->ns, t->cap * sizeof(*t->ns));
			}
			t->rec[t->n] = a;
			t->ns[t->n++] = b;
		}
	}
	fclose(f);
	return 0;
}

/* The latency of record `rec` in t (records are written in increasing order). */
static bool timing_find(const struct timing *t, uint64_t rec, uint64_t *ns)
{
	size_t lo = 0, hi = t->n;

	while (lo < hi) {
		size_t mid = (lo + hi) / 2;

		if (t->rec[mid] < rec)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < t->n && t->rec[lo] == rec) {
		*ns = t->ns[lo];
		return true;
	}
	return false;
}

enum result replay_timediff(const char *a, const char *b, uint32_t pct, int verbose)
{
	struct timing ta, tb;

	if (timing_load(a, &ta) || timing_load(b, &tb)) {
		fprintf(stderr, "linuxfwtest: cannot read %s or %s\n", a, b);
		return R_SETUP;
	}
	if (ta.proprietary || tb.proprietary)
		printf("note: timing files from a proprietary-firmware run are test-tooling data only\n");
	/* waits shorter than 1 ms in both runs are noise */
	const uint64_t floor_ns = 1000000;
	size_t compared = 0, slower = 0, shown = 0;

	for (size_t i = 0; i < tb.n; i++) {
		uint64_t na;

		if (!timing_find(&ta, tb.rec[i], &na))
			continue;
		compared++;
		const uint64_t nb = tb.ns[i];

		if (nb > floor_ns && nb > na + na / 100 * pct && nb - na > floor_ns) {
			slower++;
			if (verbose > 0 || shown++ < 20)
				printf("  record %llu: %.3f ms -> %.3f ms\n", (unsigned long long)tb.rec[i],
				       (double)na / 1e6, (double)nb / 1e6);
		}
	}
	const bool bad = slower || ta.resets != tb.resets;

	printf("%s  %zu waits compared, %zu slower by more than %u%%; total %.1f ms -> %.1f ms; "
	       "resets %llu -> %llu\n", bad ? "DIFF" : "SAME", compared, slower, pct,
	       (double)ta.total_ns / 1e6, (double)tb.total_ns / 1e6,
	       (unsigned long long)ta.resets, (unsigned long long)tb.resets);
	free(ta.rec);
	free(ta.ns);
	free(tb.rec);
	free(tb.ns);
	return bad ? R_FAIL : R_PASS;
}

const char *replay_default_mask(const char *rec)
{
	static thread_local char p[PATH_MAX];

	snprintf(p, sizeof(p), "%s.mask", rec);
	return access(p, R_OK) == 0 ? p : nullptr;
}

/* ------------------------------------------------------------ info */
struct info {
	uint64_t count[REC_MAX], bytes[REC_MAX];
	uint64_t jobs[4], ok_submits, stream_bytes, timestamps;
	uint32_t fds;
	char note[256];
};

static bool count_cb(void *ctx, uint32_t type, const uint8_t *pl, uint32_t len)
{
	struct info *in = ctx;

	if (type < REC_MAX) {
		in->count[type]++;
		in->bytes[type] += len;
	}
	if (type == REC_SUBMIT) {
		const struct rec_submit *s = (const void *)pl;
		const uint8_t *q = (const uint8_t *)(s + 1), *end = pl + len;

		if (s->c.ret == 0)
			in->ok_submits++;
		for (uint32_t i = 0; i < s->njobs && q + sizeof(struct rec_job) <= end; i++) {
			const struct rec_job *j = (const void *)q;

			if (j->type < 4)
				in->jobs[j->type]++;
			in->stream_bytes += j->stream_len;
			in->timestamps += j->ext_len != 0;
			q += sizeof(*j) + rec_pad8(j->stream_len) +
			     (size_t)j->nsync * sizeof(struct drm_pvr_sync_op) + rec_pad8(j->ext_len);
		}
	}
	if (type == REC_OPEN)
		in->fds++;
	if (type == REC_NOTE && len && pl[len - 1] == 0 && !in->note[0])
		snprintf(in->note, sizeof(in->note), "%s", (const char *)pl);
	else if (type == REC_NOTE && len)
		snprintf(in->note, sizeof(in->note), "%.*s", (int)strnlen((const char *)pl, len),
			 (const char *)pl);
	return true;
}

int replay_count_submits(const char *path, uint32_t *n)
{
	struct recfile rf;
	struct info in = { 0 };

	if (rec_open(path, &rf))
		return -EINVAL;
	rec_each(&rf, count_cb, &in);
	munmap(rf.base, rf.size);
	*n = (uint32_t)in.ok_submits;
	return 0;
}

int replay_info(const char *path)
{
	static const char *const names[REC_MAX] = {
		[REC_OPEN] = "open", [REC_CLOSE] = "close", [REC_GPU_INFO] = "gpu_info",
		[REC_BO_CREATE] = "bo_create", [REC_GEM_CLOSE] = "gem_close",
		[REC_VM_CREATE] = "vm_create", [REC_VM_DESTROY] = "vm_destroy",
		[REC_VM_MAP] = "vm_map", [REC_VM_UNMAP] = "vm_unmap",
		[REC_CTX_CREATE] = "ctx_create", [REC_CTX_DESTROY] = "ctx_destroy",
		[REC_FL_CREATE] = "freelist_create", [REC_FL_DESTROY] = "freelist_destroy",
		[REC_HWRT_CREATE] = "hwrt_create", [REC_HWRT_DESTROY] = "hwrt_destroy",
		[REC_SUBMIT] = "submit", [REC_SYNCOBJ_CREATE] = "syncobj_create",
		[REC_SYNCOBJ_DESTROY] = "syncobj_destroy", [REC_SYNCOBJ_WAIT] = "syncobj_wait",
		[REC_SYNCOBJ_RESET] = "syncobj_reset", [REC_SYNCOBJ_SIGNAL] = "syncobj_signal",
		[REC_SYNCOBJ_TRANSFER] = "syncobj_transfer", [REC_SYNCOBJ_IMPORT] = "syncobj_import",
		[REC_UPLOAD] = "upload", [REC_EXPECT] = "expect", [REC_OTHER_IOCTL] = "other_ioctl",
		[REC_NOTE] = "note",
	};
	struct recfile rf;
	struct info in = { 0 };

	if (rec_open(path, &rf))
		return -EINVAL;
	rec_each(&rf, count_cb, &in);
	printf("%s: %zu bytes, %u fd(s)\n", path, rf.size, in.fds);
	printf("  %s\n", in.note[0] ? in.note : "firmware: not recorded (older recorder)");
	for (int t = 1; t < REC_MAX; t++)
		if (in.count[t])
			printf("  %-18s %8llu records %12llu bytes\n", names[t] ? names[t] : "?",
			       (unsigned long long)in.count[t], (unsigned long long)in.bytes[t]);
	printf("  submissions: %llu accepted; jobs: %llu geometry, %llu fragment, %llu compute, "
	       "%llu transfer; %llu stream bytes\n", (unsigned long long)in.ok_submits,
	       (unsigned long long)in.jobs[0], (unsigned long long)in.jobs[1],
	       (unsigned long long)in.jobs[2], (unsigned long long)in.jobs[3],
	       (unsigned long long)in.stream_bytes);
	if (in.timestamps)
		printf("  %llu jobs write a timestamp\n", (unsigned long long)in.timestamps);
	munmap(rf.base, rf.size);
	return 0;
}
