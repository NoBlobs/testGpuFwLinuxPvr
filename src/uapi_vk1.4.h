/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * UAPI that is not in the vendored header: the patches of Imagination_Rogue's
 * patchs/patchs-linux/patchs-vk1.4 (01-context-state, 03-job-timestamp,
 * 04-cached-memory and 05-vm-bind: driver 1.2).
 */
#pragma once

#include <stdint.h>

#include "third_party/pvr_drm.h"

struct ctx_state_args {
	__u32 handle;
	__u32 flags;
	__u64 fault_address;
};
/* drm_pvr_ioctl_create_bo_args.flags: mapped cached; userspace does the cache maintenance */
static constexpr uint64_t BO_CPU_CACHED = 1u << 3;

#define IOCTL_GET_CONTEXT_STATE DRM_IOWR(DRM_COMMAND_BASE + 0x0e, struct ctx_state_args)
static constexpr uint32_t STATE_LOST = 1;
static constexpr uint32_t STATE_GUILTY = 2;
static constexpr uint32_t STATE_PAGE_FAULT = 4;

struct job_timestamp {
	__u64 time_ns;          /* CLOCK_MONOTONIC_RAW */
	__u32 available;
	__u32 padding;
};
/* struct drm_pvr_job since driver 1.2 */
struct job_ts {
	struct drm_pvr_job job;
	__u64 timestamp_addr;
};
/* drm_pvr_dev_query_fw_info.flags, which is _padding_4 in the vendored header */
static constexpr uint32_t FW_INFO_TIMESTAMPS = 1;

/* driver 1.2, but not the first modules with that version: map and unmap operations queued behind sync objects */
struct vm_bind_op {
	__u32 type;
	__u32 flags;
	__u64 device_addr;
	__u64 size;
	__u32 handle;
	__u32 _padding_1c;
	__u64 offset;
};
struct vm_bind_args {
	__u32 vm_context_handle;
	__u32 flags;
	struct drm_pvr_obj_array ops;
	struct drm_pvr_obj_array sync_ops;
};
static constexpr uint32_t BIND_MAP = 0;
static constexpr uint32_t BIND_UNMAP = 1;

#define IOCTL_VM_BIND DRM_IOW(DRM_COMMAND_BASE + 0x0f, struct vm_bind_args)
