/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * linuxfwtest: exercises the mainline powervr kernel driver and the GPU
 * firmware through the DRM UAPI directly, without Mesa. Written from the
 * public UAPI header (third_party/pvr_drm.h) only.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

#include "third_party/pvr_drm.h"

/* ------------------------------------------------------------ results */
enum result {
	R_PASS = 0,
	R_FAIL = 1,             /* an ioctl result or a value differs from the expected one */
	R_TIMEOUT = 2,          /* a syncobj did not signal in time */
	R_JOBERR = 3,           /* a job finished with an error (fence error) */
	R_SETUP = 4,            /* setup error or bad option */
	R_KERNEL = 5,           /* the kernel log shows a WARNING, BUG or Oops */
	R_SKIP = 77,            /* not supported here */
};

const char *result_name(enum result r);
/* The worse of two results (a failure beats a skip beats a pass). */
enum result result_worse(enum result a, enum result b);

/* ------------------------------------------------------------ options */
struct opts {
	const char *dev;        /* render node, or null: first powervr node */
	const char *rec;        /* recording for the rec-* tests */
	const char *recs;       /* directory of recordings (rec-mix) */
	uint32_t timeout_s;     /* per-wait timeout */
	uint32_t repeat;
	uint32_t iters;         /* iterations of churn / race loops (0: test default) */
	uint32_t threads;       /* threads / processes (0: test default) */
	uint32_t abort_at;      /* rec-close/kill/destroy: submit index to abort after (0: middle) */
	bool keep_going;
	bool json;
	bool no_kmsg;           /* do not scan the kernel log */
	int verbose;            /* -1 quiet, 0 normal, 1+ verbose */
	uint64_t seed;          /* fuzz / soak / mutation seed (0: time based) */
	const char *artifacts;  /* directory for the logs of failed tests */
	const char *baseline;   /* "<test> <RESULT>" lines: fail only when worse */
	unsigned fault;         /* bit 0 failslab, bit 1 fail_page_alloc */
	uint32_t fault_prob;    /* percent */
	uint32_t fault_times;   /* 0: unlimited */
	int fw;                 /* enum fw_kind of the loaded firmware */
};

#define OPT(v, def) ((v) ? (v) : (def))

/* ------------------------------------------------------------ device */
#define MAX_HEAPS 16
#define MAX_SDA 16
#define MAX_QUIRKS 64

struct dev {
	int fd;
	char path[64];
	uint64_t gpu_id;
	uint32_t phantoms;
	struct drm_pvr_dev_query_runtime_info rt;
	struct drm_pvr_heap heaps[MAX_HEAPS];
	uint32_t nheaps;
	struct drm_pvr_static_data_area sda[MAX_SDA];
	uint32_t nsda;
	uint32_t quirks[MAX_QUIRKS];
	uint32_t nquirks, musthave;
	uint32_t enh[MAX_QUIRKS];
	uint32_t nenh;
	bool has_fw_info;
	uint16_t fw_major, fw_minor;
	/* first free VA of each heap (above the static data areas), bump allocated */
	uint64_t va_next[MAX_HEAPS];
	/* exact static context state stream length per context type (0: not probed) */
	uint32_t static_len[3];
};

/* Open the render node (o->dev, or the first powervr one) and query it. */
[[nodiscard]] enum result dev_open(struct dev *d, const char *path);
void dev_close(struct dev *d);
/* Another fd on the same device. Returns the fd or -errno. */
int dev_fd(const struct dev *d);

/* Every wrapper returns 0 or -errno. */
int xioctl(int fd, unsigned long req, void *arg);
int pvr_query(int fd, uint32_t type, void *ptr, uint32_t *size);

int bo_create(int fd, uint64_t size, uint64_t flags, uint32_t *handle);
int bo_mmap(int fd, uint32_t handle, size_t size, void **map);
int gem_close(int fd, uint32_t handle);

int vm_create(int fd, uint32_t *handle);
int vm_destroy(int fd, uint32_t handle);
int vm_map(int fd, uint32_t vm, uint64_t va, uint32_t bo, uint64_t offset, uint64_t size);
int vm_unmap(int fd, uint32_t vm, uint64_t va, uint64_t size);

int ctx_create(int fd, uint32_t type, int32_t prio, uint32_t vm, const void *state,
	       uint32_t state_len, uint32_t *handle);
int ctx_destroy(int fd, uint32_t handle);
/*
 * A context with an all-zero static state of the right length (probed once
 * per type, see ctx_probe_static_len).
 */
int ctx_create_zero(struct dev *d, int fd, uint32_t type, int32_t prio, uint32_t vm,
		    uint32_t *handle);
/* Find the exact static context state length for `type` (render or compute). */
int ctx_probe_static_len(struct dev *d, uint32_t type);

int freelist_create(int fd, uint32_t vm, uint64_t va, uint32_t initial, uint32_t max,
		    uint32_t grow, uint32_t threshold, uint32_t *handle);
int freelist_destroy(int fd, uint32_t handle);
int hwrt_create(int fd, struct drm_pvr_ioctl_create_hwrt_dataset_args *a);
int hwrt_destroy(int fd, uint32_t handle);

int syncobj_create(int fd, bool signaled, uint32_t *handle);
int syncobj_destroy(int fd, uint32_t handle);
/*
 * Wait for a binary syncobj (waiting for its fence to be submitted first).
 * Returns 0 when signalled, -ETIME on timeout.
 */
int syncobj_wait(int fd, uint32_t handle, uint64_t timeout_ns);
/* 1 signalled without error, 0 pending, -errno the fence error or a failure. */
int syncobj_status(int fd, uint32_t handle);

int submit(int fd, const struct drm_pvr_job *jobs, uint32_t count);
/*
 * An empty sync op array. The kernel checks the stride before the count, so a
 * job without sync ops still needs the stride of one op (stride 0: EINVAL).
 */
#define NO_SYNC_OPS ((struct drm_pvr_obj_array){ .stride = sizeof(struct drm_pvr_sync_op) })

/* A device VA range of `size` bytes in heap `heap`, bump allocated; 0 if full. */
uint64_t va_alloc(struct dev *d, uint32_t heap, uint64_t size);
/* The heap containing [va, va + size), or -1. */
int heap_of(const struct dev *d, uint64_t va, uint64_t size);
uint32_t dev_page_size(const struct dev *d, uint32_t heap);
bool dev_has_quirk(const struct dev *d, uint32_t q);

/* A buffer object created, GPU-mapped into `vm` and (if CPU-accessible) CPU-mapped. */
struct bo {
	uint32_t handle;
	uint64_t size;
	uint64_t va;
	uint32_t vm;
	void *map;
};

int bo_new(struct dev *d, int fd, uint32_t vm, uint32_t heap, uint64_t size, uint64_t flags,
	   struct bo *b);
void bo_free(int fd, struct bo *b);

uint64_t now_ns(void);

/* ------------------------------------------------------------ kernel log */
/* Remember the end of /dev/kmsg; false if it cannot be read. */
bool kmsg_mark(void);
/*
 * Read the lines logged since kmsg_mark(). Returns R_KERNEL if one is a
 * WARNING, BUG, Oops or similar, else R_PASS. Prints them when verbose, or
 * always when bad.
 */
enum result kmsg_scan(int verbose, char *summary, size_t len);

/* ------------------------------------------------------------ tests */
struct report {
	uint64_t checks;        /* expectations evaluated */
	uint64_t failures;      /* expectations that did not hold */
	enum result worst;      /* worst non-FAIL outcome seen (TIMEOUT, JOBERR, ...) */
	char detail[256];
};

/* Printed under the test as "  file:line: ..." */
void check_fail(struct report *r, const char *file, int line, const char *fmt, ...)
	[[gnu::format(printf, 4, 5)]];

const char *errname(int err);

/* -vv: print every checked call before running it (to find where a hang starts). */
extern int lfwt_trace;
#define TRACE(what)                                                             \
	do {                                                                    \
		if (lfwt_trace)                                                 \
			fprintf(stderr, "  > %s:%d %s\n", __FILE__, __LINE__, what); \
	} while (0)

/* `call` must return 0. */
#define EXPECT_OK(r, call)                                                      \
	({                                                                      \
		TRACE(#call);                                                   \
		int e_ = (call);                                                \
		(r)->checks++;                                                  \
		if (e_ != 0)                                                    \
			check_fail((r), __FILE__, __LINE__, "%s: got %s, expected success", \
				   #call, errname(e_));                        \
		e_;                                                             \
	})
/* `call` must fail with -err. */
#define EXPECT_ERR(r, call, err)                                                \
	({                                                                      \
		TRACE(#call);                                                   \
		int e_ = (call);                                                \
		(r)->checks++;                                                  \
		if (e_ != -(err))                                               \
			check_fail((r), __FILE__, __LINE__, "%s: got %s, expected %s", \
				   #call, errname(e_), errname(-(err)));       \
		e_;                                                             \
	})
/* `call` must fail, with any error. */
#define EXPECT_FAIL(r, call)                                                    \
	({                                                                      \
		TRACE(#call);                                                   \
		int e_ = (call);                                                \
		(r)->checks++;                                                  \
		if (e_ >= 0)                                                    \
			check_fail((r), __FILE__, __LINE__, "%s: succeeded, expected an error", \
				   #call);                                      \
		e_;                                                             \
	})
#define EXPECT(r, cond, ...)                                                    \
	({                                                                      \
		bool c_ = (cond);                                               \
		(r)->checks++;                                                  \
		if (!c_)                                                        \
			check_fail((r), __FILE__, __LINE__, __VA_ARGS__);       \
		c_;                                                             \
	})
/* Setup steps: a failure aborts the test with R_SETUP. */
#define SETUP(call)                                                             \
	do {                                                                    \
		TRACE(#call);                                                   \
		int e_ = (call);                                                \
		if (e_ != 0) {                                                  \
			fprintf(stderr, "  %s:%d: setup: %s: %s\n", __FILE__, __LINE__, \
				#call, errname(e_));                            \
			return R_SETUP;                                         \
		}                                                               \
	} while (0)

typedef enum result (*test_fn)(struct dev *d, const struct opts *o, struct report *r);

enum test_flags {
	T_DEFAULT = 0,
	T_NOT_ALL = 1 << 0,     /* only run when named (may hang or reset the GPU) */
	T_NEEDS_REC = 1 << 1,   /* needs --rec FILE */
};

struct test {
	const char *name;
	const char *group;
	test_fn fn;
	unsigned flags;
	const char *what;
};

extern const struct test tests[];
extern const size_t ntests;

/* Sanity after a disruptive test: contexts of every type can be created. */
enum result dev_sanity(struct dev *d, struct report *r);
/* Sanity, then a clean replay of o->rec when given. */
void dev_health(struct dev *d, const struct opts *o, struct report *r, const char *after);
/* One of every object type on fd, left alive. */
int populate(struct dev *d, int fd);

struct pageset;

/* ------------------------------------------------------------ replay */
struct replay_opts {
	uint32_t timeout_s;
	int verbose;
	bool serialize;         /* wait for every submission before the next record */
	int32_t prio_override;  /* INT32_MIN: keep the recorded priorities */
	/* abort after `abort_at` submissions (0: never) */
	uint32_t abort_at;
	enum { ABORT_NONE, ABORT_CLOSE, ABORT_KILL, ABORT_DESTROY } abort_mode;
	bool no_compare;        /* do not compare the observed BO contents */

	/* recombination (the stream contents stay the same) */
	bool split;             /* submit every job of an array alone, chained by syncobjs */
	uint32_t gap_ms;        /* split, and after every geometry job: wait for it, then sleep */
	uint32_t gap_max;       /* at most this many of those pauses (0: no limit) */
	bool merge;             /* submit consecutive submissions as one array */
	bool shrink_freelists;  /* free lists start at the minimum and grow in small steps */
	bool vm_churn;          /* map and unmap a scratch BO in every VM before each submission */
	bool trace_toggle;      /* change the firmware trace mask before each submission */
	uint32_t pm_pause;      /* before every Nth submission: drain and wait for runtime suspend */
	bool no_wait;           /* skip the recorded waits: submissions pile up (full CCCBs); use with no_compare */

	/* mutation (the outputs no longer match: use with no_compare) */
	uint64_t mutate_seed;   /* 0: off */
	uint32_t mutate_rate;   /* percent of jobs (or contexts) mutated; default 10 */
	uint32_t mutate_only;   /* only submission N (1-based), 0: every one */
	bool mutate_regs;       /* flip a bit of one register word of the stream */
	bool mutate_flags;      /* toggle valid job flags */
	bool mutate_ctx;        /* flip a bit of the static context state */

	/* negative controls: the replay must report the difference these make */
	uint32_t corrupt_expect; /* compare every Nth page against a copy with one byte flipped */
	uint32_t drop_job;      /* leave out the Nth compute or transfer job (1-based) */

	const char *mask;       /* pages to ignore (from --learn) */
	const char *save;       /* write a hash per compared page (for `diff`) */
	const char *timing;     /* write the latency of every recorded wait (for `timediff`) */
	struct pageset *learn;  /* internal: collect volatile pages */
};

struct replay_stats {
	uint64_t records, submits, jobs, waits, compared_pages, bad_pages, uploads;
	uint64_t ioctl_mismatch;        /* recorded result differs from the replayed one */
	uint64_t job_errors;
	uint64_t timeouts;
	uint32_t submit_count;          /* total submissions in the file */
	uint64_t masked_pages;          /* skipped by the mask */
	uint64_t mutations;
	uint64_t pm_waits, pm_missed;   /* runtime suspends reached / not reached */
	uint64_t gaps, gaps_off;        /* pauses after a geometry job; the GPU was off at their end */
	uint64_t ts_jobs, ts_dropped;   /* jobs with a timestamp; submitted without it (driver < 1.2) */
	uint64_t zero_pages;            /* compared pages that are all zero in the recording */
	uint64_t corrupted_pages;       /* --corrupt-expect: pages compared against a flipped byte */
	uint64_t droppable_jobs;        /* compute and transfer jobs in the recording */
	uint64_t dropped_jobs;          /* --drop-job: jobs left out */
	uint64_t skipped_waits;         /* --no-wait: recorded waits not done */
	uint32_t mut_subs[64];          /* submissions with a register or flag mutation */
	uint32_t n_mut_subs;
	bool mut_ctx;                   /* a context state was mutated */
	uint64_t resets;                /* firmware context reset notifications in the kernel log */
	uint64_t total_ns;              /* wall time of the replay */
	uint64_t lat_ns, lat_waits;     /* sum and count of wait latencies (last submission to wait end) */
};

/*
 * Replay `path` on the device. Returns R_PASS when every compared page
 * matched and every wait completed without a fence error.
 */
enum result replay_file(const char *devpath, const char *path, const struct replay_opts *ro,
			struct replay_stats *st);
/* Count the submissions in a recording (for abort points). */
int replay_count_submits(const char *path, uint32_t *count);
/* Print a summary of a recording. */
int replay_info(const char *path);
/*
 * Replay `n` times and write the pages that differ from the recording or
 * between runs to `mask_out` (run it on the firmware that made the recording).
 */
enum result replay_learn(const char *devpath, const char *path, uint32_t n,
			 const struct replay_opts *ro, const char *mask_out);
/*
 * Compare two --timing files: waits slower in B than in A by more than `pct`
 * percent, and the reset counts. Returns R_PASS when none is.
 */
enum result replay_timediff(const char *a, const char *b, uint32_t pct, int verbose);
/* Compare two --save files. Returns R_PASS when they agree. */
enum result replay_diff(const char *a, const char *b, int verbose);
/* "<recording>.mask" when it exists, else null. */
const char *replay_default_mask(const char *rec);

/* ------------------------------------------------------------ sysfs / debugfs */
int sysfs_read(const char *path, char *buf, size_t len);
int sysfs_write(const char *path, const char *val);
int dev_sysfs(const char *devpath, const char *rel, char *out, size_t len);
int dev_power_read(const char *devpath, const char *leaf, char *buf, size_t len);
int dev_power_write(const char *devpath, const char *leaf, const char *val);
/* Poll power/runtime_status until it reads `want`; -ETIME on timeout. */
int wait_runtime_status(const char *devpath, const char *want, uint32_t timeout_ms);
uint32_t autosuspend_delay_ms(const char *devpath);
int fw_debugfs_dir(char *out, size_t len);
int fw_trace_copy(const char *dst);
int fw_trace_mask_set(unsigned long mask, char *old, size_t oldlen);
void fw_trace_mask_restore(const char *old);
int driver_unbind(const char *devpath, char *name, size_t nlen, char *drvdir, size_t dlen);
int driver_bind(const char *drvdir, const char *name);
/* fork + exec, output discarded; the exit status, or -errno. */
int run_cmd(const char *const argv[]);
/* Reopen the first powervr node, waiting up to timeout_ms for it to come back. */
enum result wait_device(struct dev *d, uint32_t timeout_ms);
int fault_setup(unsigned which, uint32_t prob, uint32_t times);
int fault_task(bool on);
void fault_teardown(void);
enum fw_kind { FW_UNKNOWN, FW_CLEAN, FW_PROPRIETARY };
/* Which firmware the driver loaded last; `line` gets its "FW version" log line. */
enum fw_kind fw_identify(char *line, size_t len);
const char *fw_kind_name(enum fw_kind k);
/* Header line for files holding results: names the firmware, warns when proprietary. */
void fw_result_header(FILE *f);

/*
 * A second, independent reader of /dev/kmsg, for tests that time kernel events
 * (firmware resets, watchdog, scheduler timeouts) against their own actions.
 * kmsg_follow_open() seeks to the end and, as root, writes a marker line; the
 * callback gets each later record with its time in ms since that marker (or
 * since the first record read, when the marker could not be written).
 */
struct kfollow {
	int fd;
	uint64_t t0_us;         /* kernel timestamp of the marker, 0 until seen */
	bool marked;
};
int kmsg_follow_open(struct kfollow *k);
void kmsg_follow_read(struct kfollow *k, void (*cb)(double ms, const char *msg, void *arg),
		      void *arg);
void kmsg_follow_close(struct kfollow *k);

/* The kernel log lines read by the last kmsg_scan(). */
const char *kmsg_text(void);

/* ------------------------------------------------------------ misc */
static inline uint64_t rng_next(uint64_t *s)
{
	uint64_t x = *s ? *s : 0x9e3779b97f4a7c15ull;

	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	*s = x;
	return x;
}

static inline uint32_t rng_below(uint64_t *s, uint32_t n)
{
	return n ? (uint32_t)(rng_next(s) % n) : 0;
}

uint64_t page_hash(const void *p, size_t n);
