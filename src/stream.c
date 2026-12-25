// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/* Command stream framing: length probe and all-zero streams. */
#include "stream.h"
#include "uapi_vk1.4.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* Extension header: type in bits 31..29, continuation bit 28, data below. */
static constexpr uint32_t EXT_PAD = 64;  /* zero bytes after the header for its fields */

/*
 * Must-have quirks that need an extension header bit on this core. Only
 * BRN49927 has a bit userspace may set (geometry and compute bit 0,
 * fragment bit 1).
 */
static uint32_t musthave_bits(const struct dev *d, uint32_t type)
{
	uint32_t bits = 0;

	for (uint32_t i = 0; i < d->musthave && i < d->nquirks; i++) {
		if (d->quirks[i] == 49927) {
			if (type == DRM_PVR_JOB_TYPE_GEOMETRY || type == DRM_PVR_JOB_TYPE_COMPUTE)
				bits |= 1u << 0;
			else if (type == DRM_PVR_JOB_TYPE_FRAGMENT)
				bits |= 1u << 1;
		}
		if (d->quirks[i] == 47217 && type == DRM_PVR_JOB_TYPE_FRAGMENT)
			bits |= 1u << 0;
	}
	return bits;
}

uint32_t stream_size(const struct dev *d, uint32_t type, uint32_t len)
{
	return len + (musthave_bits(d, type) ? 4 + EXT_PAD : 0);
}

void stream_fill_zero(const struct dev *d, uint32_t type, uint32_t len, void *buf, size_t cap)
{
	uint32_t *w = buf;
	uint32_t bits = musthave_bits(d, type);

	memset(buf, 0, cap);
	w[0] = len;
	if (bits)
		w[len / 4] = bits;
}

int streams_probe(struct dev *d, int fd, uint32_t cc, uint32_t tc, uint32_t rc,
		  struct drm_pvr_hwrt_data_ref rt, struct streams *s)
{
	static uint8_t buf[8192];
	const struct drm_pvr_job guard = {
		.type = DRM_PVR_JOB_TYPE_COMPUTE, .context_handle = cc,
		.cmd_stream = 16, .cmd_stream_len = 64, .sync_ops = NO_SYNC_OPS,
	};
	int err = 0;

	memset(s, 0, sizeof(*s));
	for (uint32_t type = 0; type < 4; type++) {
		uint32_t ctx = type == DRM_PVR_JOB_TYPE_COMPUTE ? cc :
			       type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG ? tc : rc;
		bool rt_job = type == DRM_PVR_JOB_TYPE_GEOMETRY || type == DRM_PVR_JOB_TYPE_FRAGMENT;

		if (!ctx || (rt_job && !rt.set_handle))
			continue;	/* not asked for: not measured */
		for (uint32_t len = 8; len + 4 + EXT_PAD <= sizeof(buf); len += 4) {
			stream_fill_zero(d, type, len, buf, sizeof(buf));
			struct drm_pvr_job j[2] = {
				{ .type = type, .context_handle = ctx,
				  .cmd_stream = (uint64_t)(uintptr_t)buf,
				  .cmd_stream_len = stream_size(d, type, len),
				  .hwrt = rt_job ? rt : (struct drm_pvr_hwrt_data_ref){ 0 },
				  .sync_ops = NO_SYNC_OPS },
				guard,
			};
			if (lfwt_trace > 1 || (lfwt_trace && len == 8))
				fprintf(stderr, "  > probe type %u len %u\n", type, len);
			int e = submit(fd, j, 2);

			if (lfwt_trace > 1)
				fprintf(stderr, "  < %s\n", errname(e));

			if (e == -EFAULT) {
				s->len[type] = len;
				break;
			}
			if (e == 0) {
				/* cannot happen: the guard always faults */
				return -EPROTO;
			}
			if (e != -EINVAL) {
				err = e;
				break;
			}
		}
		if (!s->len[type] && !err)
			err = -ENOENT;	/* every length refused */
	}
	return err;
}

/* ------------------------------------------------------------ all-zero jobs */
int null_init(struct dev *d, int fd, struct null_env *n, bool render)
{
	struct drm_pvr_hwrt_data_ref rt = { 0 };
	int e;

	memset(n, 0, sizeof(*n));
	n->render = render;
	if (render) {
		struct drm_pvr_ioctl_create_hwrt_dataset_args a;

		if ((e = rt_env_init(d, fd, &n->rt, 0)))
			return e;
		n->vm = n->rt.vm;
		rt_args(&n->rt, &a);
		if ((e = hwrt_create(fd, &a)))
			return e;
		n->hwrt = a.handle;
		rt.set_handle = a.handle;
		if ((e = ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_RENDER, 0, n->vm, &n->rc)))
			return e;
	} else if ((e = vm_create(fd, &n->vm))) {
		return e;
	}
	if ((e = ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_COMPUTE, 0, n->vm, &n->cc)) ||
	    (e = ctx_create_zero(d, fd, DRM_PVR_CTX_TYPE_TRANSFER_FRAG, 0, n->vm, &n->tc)))
		return e;
	return streams_probe(d, fd, n->cc, n->tc, n->rc, rt, &n->s);
}

void null_fini(int fd, struct null_env *n)
{
	uint32_t *ctx[] = { &n->cc, &n->tc, &n->rc };

	for (size_t i = 0; i < sizeof(ctx) / sizeof(ctx[0]); i++)
		if (*ctx[i]) {
			ctx_destroy(fd, *ctx[i]);
			*ctx[i] = 0;
		}
	for (uint32_t i = 0; i < n->n_old; i++)
		ctx_destroy(fd, n->old[i]);
	free(n->old);
	n->old = nullptr;
	n->n_old = 0;
	if (n->hwrt) {
		hwrt_destroy(fd, n->hwrt);
		n->hwrt = 0;
	}
	if (n->render) {
		rt_env_fini(fd, &n->rt);
	} else if (n->vm) {
		vm_destroy(fd, n->vm);
	}
	n->vm = 0;
}

uint32_t *null_ctx(struct null_env *n, uint32_t type)
{
	return type == DRM_PVR_JOB_TYPE_COMPUTE ? &n->cc :
	       type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG ? &n->tc : &n->rc;
}

bool ctx_is_lost(int fd, uint32_t ctx)
{
	struct ctx_state_args s = { .handle = ctx };

	return xioctl(fd, IOCTL_GET_CONTEXT_STATE, &s) == 0 && (s.flags & STATE_LOST);
}

int null_renew(struct dev *d, int fd, struct null_env *n, uint32_t type)
{
	uint32_t *ctx = null_ctx(n, type), new;

	if (!ctx_is_lost(fd, *ctx))
		return 0;
	uint32_t *old = realloc(n->old, (n->n_old + 1) * sizeof(*old));

	if (!old)
		return -ENOMEM;
	n->old = old;
	int e = ctx_create_zero(d, fd, type == DRM_PVR_JOB_TYPE_COMPUTE ? DRM_PVR_CTX_TYPE_COMPUTE :
				       type == DRM_PVR_JOB_TYPE_TRANSFER_FRAG ? DRM_PVR_CTX_TYPE_TRANSFER_FRAG :
										DRM_PVR_CTX_TYPE_RENDER,
				0, n->vm, &new);

	if (e)
		return e;
	n->old[n->n_old++] = *ctx;
	*ctx = new;
	return 0;
}

int null_submit_ops(struct dev *d, int fd, struct null_env *n, uint32_t type,
		    const struct drm_pvr_sync_op *ops, uint32_t nops)
{
	const bool rt_job = type == DRM_PVR_JOB_TYPE_GEOMETRY || type == DRM_PVR_JOB_TYPE_FRAGMENT;
	uint32_t len = type < 4 ? n->s.len[type] : 0;

	if (!len || (rt_job && !n->hwrt))
		return -ENOENT;
	stream_fill_zero(d, type, len, n->buf, sizeof(n->buf));
	struct drm_pvr_job j = {
		.type = type,
		.context_handle = *null_ctx(n, type),
		.cmd_stream = (uint64_t)(uintptr_t)n->buf,
		.cmd_stream_len = stream_size(d, type, len),
		.sync_ops = nops ? (struct drm_pvr_obj_array)DRM_PVR_OBJ_ARRAY(nops, ops) : NO_SYNC_OPS,
		.hwrt = rt_job ? (struct drm_pvr_hwrt_data_ref){ .set_handle = n->hwrt } :
				 (struct drm_pvr_hwrt_data_ref){ 0 },
	};

	return submit(fd, &j, 1);
}

int null_submit_renew(struct dev *d, int fd, struct null_env *n, uint32_t type,
		      const struct drm_pvr_sync_op *ops, uint32_t nops)
{
	int e = null_submit_ops(d, fd, n, type, ops, nops);

	if (e != -EIO || !ctx_is_lost(fd, *null_ctx(n, type)))
		return e;
	if ((e = null_renew(d, fd, n, type)))
		return e;
	return null_submit_ops(d, fd, n, type, ops, nops);
}

int null_submit(struct dev *d, int fd, struct null_env *n, uint32_t type, uint32_t so)
{
	struct drm_pvr_sync_op op = { .handle = so, .flags = DRM_PVR_SYNC_OP_FLAG_SIGNAL };

	return null_submit_ops(d, fd, n, type, &op, so ? 1 : 0);
}

const char *job_type_name(uint32_t type)
{
	static const char *const names[] = { "geometry", "fragment", "compute", "transfer" };

	return type < 4 ? names[type] : "?";
}
