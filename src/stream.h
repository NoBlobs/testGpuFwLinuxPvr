/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/* Helpers shared by the tests: command stream framing and render target setup. */
#pragma once

#include "lfwt.h"

/*
 * A job's command stream is: u32 length of the main stream, u32 zero, the
 * register fields of this core, then optional extension headers. The main
 * length depends on the core's features, so it is measured (streams_probe).
 */
struct streams {
	uint32_t len[4];        /* main stream length per DRM_PVR_JOB_TYPE_*, 0: unknown */
};

/*
 * Measure the main stream length of every job type without running a job:
 * each probe submits [job under test, job with a faulting stream pointer].
 * EFAULT means the first job was accepted. `rc`/`rt` may be 0 to skip the
 * geometry and fragment types.
 */
int streams_probe(struct dev *d, int fd, uint32_t cc, uint32_t tc, uint32_t rc,
		  struct drm_pvr_hwrt_data_ref rt, struct streams *s);
/* Bytes in a stream of main length `len` (plus the extension the core requires). */
uint32_t stream_size(const struct dev *d, uint32_t type, uint32_t len);
/* Write an all-zero stream of main length `len` into buf. */
void stream_fill_zero(const struct dev *d, uint32_t type, uint32_t len, void *buf, size_t cap);

/* A VM, two free lists (local, global) and memory for HWRT datasets. */
struct rt_env {
	uint32_t vm;
	struct bo fl_bo, mem;
	uint32_t fl[2];
};

int rt_env_init(struct dev *d, int fd, struct rt_env *e, uint32_t local_pages);
void rt_env_fini(int fd, struct rt_env *e);
void rt_args(const struct rt_env *e, struct drm_pvr_ioctl_create_hwrt_dataset_args *a);

/*
 * All-zero jobs: the GPU runs registers that are all zero, which faults or
 * locks up the data master; the firmware must recover. Used by the hwr group.
 * With `render`, a VM with free lists, an HWRT dataset and a render context
 * too, so geometry and fragment jobs can be the guilty ones.
 */
struct null_env {
	uint32_t vm, cc, tc, rc, hwrt;
	bool render;
	struct rt_env rt;
	struct streams s;
	uint8_t buf[8192];
	uint32_t *old, n_old;   /* replaced contexts, destroyed by null_fini */
};

int null_init(struct dev *d, int fd, struct null_env *n, bool render);
void null_fini(int fd, struct null_env *n);
/* One all-zero job of `type` with these sync ops (geometry and fragment: render only). */
int null_submit_ops(struct dev *d, int fd, struct null_env *n, uint32_t type,
		    const struct drm_pvr_sync_op *ops, uint32_t nops);
/* The same, signalling binary syncobj `so` (0: no sync op). */
int null_submit(struct dev *d, int fd, struct null_env *n, uint32_t type, uint32_t so);
/*
 * Since driver 1.2 a context that lost a job refuses the next ones with EIO.
 * Before, it took them, and there is no way to ask: always false.
 */
bool ctx_is_lost(int fd, uint32_t ctx);
/* The context of n that takes jobs of `type`. */
uint32_t *null_ctx(struct null_env *n, uint32_t type);
/*
 * If the context for `type` is lost, put a new one in its place; 0 also when there
 * was nothing to do. The old one may still have jobs queued: null_fini destroys it.
 */
int null_renew(struct dev *d, int fd, struct null_env *n, uint32_t type);
/* null_submit_ops; refused because the context is lost: once more, on a new context. */
int null_submit_renew(struct dev *d, int fd, struct null_env *n, uint32_t type,
		      const struct drm_pvr_sync_op *ops, uint32_t nops);
/* Name of a job type: "geometry", "fragment", "compute", "transfer". */
const char *job_type_name(uint32_t type);
