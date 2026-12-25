/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Recording file format, shared by the recorder (liblfwt-rec.so) and the
 * replayer. A file is the 16-byte header, then records: a rec_hdr and `len`
 * payload bytes. Integers are in the host's byte order; a recording is
 * replayed on the machine (and the core) that made it.
 *
 * What is recorded:
 * - every powervr ioctl that creates, changes or destroys state, with the
 *   arguments and the result (0 or -errno);
 * - UPLOAD: the bytes the CPU wrote into a mapped buffer object, before the
 *   submission (or unmap) that follows the write. CPU writes are found by
 *   write-protecting the mappings, so bytes written by the GPU are not
 *   uploaded;
 * - EXPECT: after each successful wait, the mapped pages whose contents
 *   changed although the CPU did not write them: the GPU's output, as the
 *   recording run saw it.
 */
#pragma once

#include <stdint.h>

#include "third_party/pvr_drm.h"

#define REC_MAGIC "LFWTREC1"
/* 2: rec_job.ext_len. Version 1 has zero there, so a reader of 2 reads both. */
#define REC_VERSION 2u
#define REC_VERSION_MIN 1u

struct rec_file_hdr {
	char magic[8];
	uint32_t version;
	uint32_t page_size;
};

enum rec_type {
	REC_OPEN = 1,           /* rec_fd + path */
	REC_CLOSE,              /* rec_fd */
	REC_GPU_INFO,           /* rec_gpu_info */
	REC_BO_CREATE,          /* rec_bo_create */
	REC_GEM_CLOSE,          /* rec_handle */
	REC_VM_CREATE,          /* rec_handle */
	REC_VM_DESTROY,         /* rec_handle */
	REC_VM_MAP,             /* rec_vm_map */
	REC_VM_UNMAP,           /* rec_vm_unmap */
	REC_CTX_CREATE,         /* rec_ctx_create + static state bytes */
	REC_CTX_DESTROY,        /* rec_handle */
	REC_FL_CREATE,          /* rec_fl_create */
	REC_FL_DESTROY,         /* rec_handle */
	REC_HWRT_CREATE,        /* rec_hwrt_create */
	REC_HWRT_DESTROY,       /* rec_handle */
	REC_SUBMIT,             /* rec_submit, then per job: rec_job + stream + sync ops + timestamp address */
	REC_SYNCOBJ_CREATE,     /* rec_syncobj */
	REC_SYNCOBJ_DESTROY,    /* rec_handle */
	REC_SYNCOBJ_WAIT,       /* rec_wait + handles (+ points) */
	REC_SYNCOBJ_RESET,      /* rec_handles + handles */
	REC_SYNCOBJ_SIGNAL,     /* rec_handles + handles (+ points for timeline) */
	REC_SYNCOBJ_TRANSFER,   /* rec_transfer */
	REC_SYNCOBJ_IMPORT,     /* rec_syncobj: a handle created or replaced from an fd */
	REC_UPLOAD,             /* rec_data + bytes */
	REC_EXPECT,             /* rec_data + bytes */
	REC_OTHER_IOCTL,        /* rec_other: an ioctl the replayer does not repeat */
	REC_NOTE,               /* text: the firmware loaded while recording, and the like */
	REC_MAX
};

struct rec_hdr {
	uint32_t type;
	uint32_t len;
};

/* Every payload starts with the recording's fd id and the ioctl result. */
struct rec_common {
	uint32_t fd;
	int32_t ret;
};

struct rec_fd {
	uint32_t fd;
	uint32_t path_len;
	/* char path[path_len] */
};

struct rec_gpu_info {
	struct rec_common c;
	uint64_t gpu_id;
	uint32_t num_phantoms;
	uint32_t pad;
};

struct rec_handle {
	struct rec_common c;
	uint32_t handle;
	uint32_t pad;
};

struct rec_bo_create {
	struct rec_common c;
	uint64_t size;
	uint64_t flags;
	uint32_t handle;
	uint32_t pad;
};

struct rec_vm_map {
	struct rec_common c;
	uint32_t vm;
	uint32_t flags;
	uint64_t va;
	uint32_t bo;
	uint32_t pad;
	uint64_t offset;
	uint64_t size;
};

struct rec_vm_unmap {
	struct rec_common c;
	uint32_t vm;
	uint32_t pad;
	uint64_t va;
	uint64_t size;
};

struct rec_ctx_create {
	struct rec_common c;
	uint32_t type;
	uint32_t flags;
	int32_t priority;
	uint32_t handle;
	uint32_t vm;
	uint32_t state_len;
	uint64_t callstack_addr;
	/* uint8_t state[state_len] */
};

struct rec_fl_create {
	struct rec_common c;
	uint64_t va;
	uint32_t initial, max, grow, threshold;
	uint32_t vm;
	uint32_t handle;
};

struct rec_hwrt_create {
	struct rec_common c;
	struct drm_pvr_ioctl_create_hwrt_dataset_args args;
};

struct rec_submit {
	struct rec_common c;
	uint32_t njobs;
	uint32_t pad;
};

struct rec_job {
	uint32_t type;
	uint32_t context;
	uint32_t flags;
	uint32_t stream_len;
	uint32_t nsync;
	uint32_t hwrt_set;
	uint32_t hwrt_index;
	uint32_t ext_len;       /* what the job has beyond struct drm_pvr_job: 0, or 8 */
	/*
	 * uint8_t stream[stream_len] (padded to 8), struct drm_pvr_sync_op ops[nsync],
	 * uint64_t timestamp_addr (driver 1.2; only when not zero)
	 */
};

struct rec_syncobj {
	struct rec_common c;
	uint32_t handle;
	uint32_t flags;
};

struct rec_wait {
	struct rec_common c;
	uint32_t count;
	uint32_t flags;
	uint32_t first_signaled;
	uint32_t timeline;      /* 1: points follow the handles */
	/* uint32_t handles[count] (padded to 8), uint64_t points[count] */
};

struct rec_handles {
	struct rec_common c;
	uint32_t count;
	uint32_t timeline;
	/* uint32_t handles[count] (padded to 8), uint64_t points[count] */
};

struct rec_transfer {
	struct rec_common c;
	uint32_t src, dst;
	uint64_t src_point, dst_point;
	uint32_t flags;
	uint32_t pad;
};

struct rec_data {
	uint32_t fd;
	uint32_t handle;
	uint64_t offset;
	uint64_t len;
	/* uint8_t data[len] */
};

struct rec_other {
	struct rec_common c;
	uint32_t request;
	uint32_t pad;
};

static inline uint32_t rec_pad8(uint32_t n)
{
	return (n + 7u) & ~7u;
}
