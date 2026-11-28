// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Free list and HWRT dataset limits (plan step 2.5): the extreme values of
 * every CREATE_FREE_LIST and CREATE_HWRT_DATASET field. Objects are only
 * created and destroyed: nothing runs on the GPU.
 */
#include "lfwt.h"
#include "stream.h"

#include <errno.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>

static uint32_t align4(uint64_t pages)
{
	return (uint32_t)((pages + 3) & ~3ull);
}

/* A free list BO large enough for `pages` entries, mapped in `vm`. */
static int fl_bo(struct dev *d, int fd, uint32_t vm, uint32_t pages, struct bo *b)
{
	const uint64_t bytes = ((uint64_t)pages * 4 + 4095) & ~4095ull;

	return bo_new(d, fd, vm, DRM_PVR_HEAP_GENERAL, bytes, DRM_PVR_BO_PM_FW_PROTECT, b);
}

/* ------------------------------------------------------------ free lists */
static void freelist_limits(struct dev *d, struct report *r, char *acc, size_t acclen)
{
	const uint32_t min = align4(d->rt.free_list_min_pages);
	const uint32_t max = align4(d->rt.free_list_max_pages ? d->rt.free_list_max_pages : min * 64);
	uint32_t vm, h;
	struct bo b;

	if (EXPECT_OK(r, vm_create(d->fd, &vm)))
		return;
	if (EXPECT_OK(r, fl_bo(d, d->fd, vm, max + 4, &b))) {
		vm_destroy(d->fd, vm);
		return;
	}
	/*
	 * The largest free list the core supports, starting at the minimum and
	 * allowed to grow to the maximum. Not fully backed at creation: the
	 * maximum is 2 GiB of PM pages, which the kernel would allocate at once.
	 */
	if (EXPECT_OK(r, freelist_create(d->fd, vm, b.va, min, max, 4, 50, &h)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h));
	/* grow thresholds at both ends, and just past the end */
	if (EXPECT_OK(r, freelist_create(d->fd, vm, b.va, min, max, 4, 0, &h)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h));
	if (EXPECT_OK(r, freelist_create(d->fd, vm, b.va, min, max, 4, 100, &h)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h));
	EXPECT_ERR(r, freelist_create(d->fd, vm, b.va, min, max, 4, 101, &h), EINVAL);
	/* a grow step of the whole range */
	if (EXPECT_OK(r, freelist_create(d->fd, vm, b.va, min, max, max - min, 0, &h)) == 0)
		EXPECT_OK(r, freelist_destroy(d->fd, h));
	/* a grow step larger than the maximum */
	EXPECT_ERR(r, freelist_create(d->fd, vm, b.va, min, max, max + 4, 0, &h), EINVAL);
	/* more entries than the BO holds (its size is rounded up to pages) */
	const uint32_t over = align4(b.size / 4 + 1);

	EXPECT_ERR(r, freelist_create(d->fd, vm, b.va, over, over, 0, 0, &h), EINVAL);
	/*
	 * Above the core's free_list_max_pages: the UAPI does not say whether
	 * the kernel refuses it, so only record the result.
	 */
	struct bo big;

	if (fl_bo(d, d->fd, vm, max * 2, &big) == 0) {
		int e = freelist_create(d->fd, vm, big.va, min, max * 2, 4, 0, &h);

		r->checks++;
		snprintf(acc + strlen(acc), acclen - strlen(acc), "%sfree list above max_pages %s",
			 acc[0] ? ", " : "", e ? "refused" : "accepted");
		if (!e)
			EXPECT_OK(r, freelist_destroy(d->fd, h));
		bo_free(d->fd, &big);
	}
	bo_free(d->fd, &b);
	vm_destroy(d->fd, vm);
}

/* ------------------------------------------------------------ HWRT datasets */
struct hwrt_case {
	const char *what;
	void (*set)(struct drm_pvr_ioctl_create_hwrt_dataset_args *a);
};

static void c_layers_0(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->layers = 0; }
static void c_rgn_0(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->region_header_size = 0; }
static void c_rgn_max(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->region_header_size = UINT32_MAX; }
static void c_size_1(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->width = a->height = 1; }
static void c_size_0(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->width = a->height = 0; }
static void c_size_big(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->width = a->height = 1u << 16; }
static void c_size_max(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->width = a->height = UINT32_MAX; }
static void c_isp_zero(struct drm_pvr_ioctl_create_hwrt_dataset_args *a)
{
	a->isp_merge_lower_x = a->isp_merge_lower_y = a->isp_merge_upper_x = a->isp_merge_upper_y = 0;
	a->isp_merge_scale_x = a->isp_merge_scale_y = 0;
}
static void c_isp_max(struct drm_pvr_ioctl_create_hwrt_dataset_args *a)
{
	a->isp_merge_lower_x = a->isp_merge_lower_y = UINT32_MAX;
	a->isp_merge_upper_x = a->isp_merge_upper_y = UINT32_MAX;
	a->isp_merge_scale_x = a->isp_merge_scale_y = UINT32_MAX;
}
static void c_isp_inverted(struct drm_pvr_ioctl_create_hwrt_dataset_args *a)
{
	a->isp_merge_lower_x = a->isp_merge_lower_y = 0x7fffffff;
	a->isp_merge_upper_x = a->isp_merge_upper_y = 1;
}
static void c_tpc_0(struct drm_pvr_ioctl_create_hwrt_dataset_args *a)
{
	a->geom_data_args.tpc_size = 0;
	a->geom_data_args.tpc_stride = UINT32_MAX;
}
static void c_samples_8(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->samples = 8; }
static void c_samples_3(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->samples = 3; }
static void c_samples_16(struct drm_pvr_ioctl_create_hwrt_dataset_args *a) { a->samples = 16; }

static const struct hwrt_case hwrt_cases[] = {
	{ "0 layers", c_layers_0 },
	{ "region header size 0", c_rgn_0 },
	{ "region header size UINT32_MAX", c_rgn_max },
	{ "1x1", c_size_1 },
	{ "0x0", c_size_0 },
	{ "65536x65536", c_size_big },
	{ "UINT32_MAX square", c_size_max },
	{ "ISP merge all 0", c_isp_zero },
	{ "ISP merge all UINT32_MAX", c_isp_max },
	{ "ISP merge lower above upper", c_isp_inverted },
	{ "TPC size 0, stride UINT32_MAX", c_tpc_0 },
	{ "8 samples", c_samples_8 },
	{ "3 samples", c_samples_3 },
	{ "16 samples", c_samples_16 },
};

static long mem_available_kb(void)
{
	FILE *f = fopen("/proc/meminfo", "re");
	char line[128];
	long v = -1;

	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "MemAvailable: %ld kB", &v) == 1)
			break;
	fclose(f);
	return v;
}

/*
 * The layer count is not bounded by the UAPI, and the kernel allocates two
 * firmware objects of 4 bytes per layer. UINT32_MAX layers asks for 2 x 16 GiB
 * and hangs a board with less memory, so this probes with 2^24 layers
 * (2 x 64 MiB) and measures what the kernel allocated while the dataset lives.
 * Accepting it with an allocation that size means any client can make the
 * kernel allocate memory without bound (patch/linux/0004).
 */
static void layers_probe(struct dev *d, struct report *r, struct rt_env *e, char *acc, size_t acclen)
{
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;
	const uint32_t layers = 1u << 24;
	const long before = mem_available_kb();

	rt_args(e, &a);
	a.layers = layers;
	int err = hwrt_create(d->fd, &a);
	const long during = mem_available_kb();
	const long mib = before >= 0 && during >= 0 ? (before - during) / 1024 : -1;

	if (err == 0)
		EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
	r->checks++;
	if (err == 0 && mib >= 96)
		check_fail(r, __FILE__, __LINE__, "HWRT with %u layers accepted, and the kernel allocated %ld MiB "
			   "for it: the layer count is unbounded (UINT32_MAX layers would need 32 GiB)", layers, mib);
	else if (err)
		EXPECT(r, err == -EINVAL || err == -ENOMEM || err == -E2BIG, "HWRT with %u layers: %s", layers,
		       errname(err));
	snprintf(acc + strlen(acc), acclen - strlen(acc), "%s2^24 layers %s (%ld MiB)", acc[0] ? "; " : "",
		 err ? "refused" : "accepted", mib);
}

static void hwrt_limits(struct dev *d, struct report *r, char *acc, size_t acclen)
{
	struct rt_env e;
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;
	uint32_t accepted = 0, refused = 0;

	if (EXPECT_OK(r, rt_env_init(d, d->fd, &e, 0)))
		return;
	/* $LFWT_LIMITS_ONLY: only the HWRT cases whose name contains it (to find a hang) */
	const char *only = getenv("LFWT_LIMITS_ONLY");

	for (size_t i = 0; i < sizeof(hwrt_cases) / sizeof(hwrt_cases[0]); i++) {
		if (only && !strstr(hwrt_cases[i].what, only))
			continue;
		rt_args(&e, &a);
		hwrt_cases[i].set(&a);
		int err = hwrt_create(d->fd, &a);

		r->checks++;
		if (err == 0) {
			accepted++;
			EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
		} else {
			refused++;
			/* a refusal must be a clean argument error, nothing else */
			EXPECT(r, err == -EINVAL || err == -ENOMEM || err == -E2BIG,
			       "HWRT %s: %s", hwrt_cases[i].what, errname(err));
		}
		if (lfwt_trace)
			fprintf(stderr, "  HWRT %s: %s\n", hwrt_cases[i].what,
				err ? errname(err) : "accepted");
	}
	/* one free list pair shared by many datasets, destroyed in creation order */
	uint32_t hs[16];
	uint32_t n = 0;

	for (; n < 16; n++) {
		rt_args(&e, &a);
		if (EXPECT_OK(r, hwrt_create(d->fd, &a)))
			break;
		hs[n] = a.handle;
	}
	/* the free lists cannot go while datasets hold them; destroying them must not break those */
	EXPECT_OK(r, freelist_destroy(d->fd, e.fl[0]));
	EXPECT_OK(r, freelist_destroy(d->fd, e.fl[1]));
	e.fl[0] = e.fl[1] = 0;
	for (uint32_t i = 0; i < n; i++)
		EXPECT_OK(r, hwrt_destroy(d->fd, hs[i]));
	rt_env_fini(d->fd, &e);
	snprintf(acc + strlen(acc), acclen - strlen(acc), "%sHWRT edge cases: %u accepted, %u refused; "
		 "%u datasets on one free list pair", acc[0] ? "; " : "", accepted, refused, n);
}

/* Every free list and HWRT dataset field at its extremes (plan step 2.5). */
enum result t_rt_limits(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	char acc[240] = "";

	freelist_limits(d, r, acc, sizeof(acc));
	hwrt_limits(d, r, acc, sizeof(acc));
	snprintf(r->detail, sizeof(r->detail), "%s", acc);
	dev_sanity(d, r);
	return R_PASS;
}

/*
 * HWRT datasets with more than one layer (not in `all`). On the BXE-2-32 board
 * with the clean-room firmware, creating and destroying one with 2048 layers,
 * with no job at all, froze the whole SoC within seconds, three times (no
 * ping, silent serial console). For more than one layer the kernel creates two
 * extra firmware objects of 4 bytes per layer (SRTC, RAA). This test creates
 * and destroys datasets of -n layers (default: 2, 16, 2048 in turn, 5 s
 * apart), then measures 2^24 layers (2 x 64 MiB): the layer count is not
 * bounded by the UAPI.
 */
enum result t_hwrt_layers(struct dev *d, const struct opts *o, struct report *r)
{
	static const uint32_t def[] = { 2, 16, 2048 };
	struct rt_env e;
	struct drm_pvr_ioctl_create_hwrt_dataset_args a;
	char acc[200] = "";

	SETUP(rt_env_init(d, d->fd, &e, 0));
	for (size_t i = 0; i < (o->iters ? 1 : sizeof(def) / sizeof(def[0])); i++) {
		const uint32_t layers = o->iters ? o->iters : def[i];

		rt_args(&e, &a);
		a.layers = layers;
		if (lfwt_trace)
			fprintf(stderr, "  > HWRT with %u layers\n", layers);
		if (EXPECT_OK(r, hwrt_create(d->fd, &a)) == 0)
			EXPECT_OK(r, hwrt_destroy(d->fd, a.handle));
		sleep(5);       /* the firmware's cleanup of the dataset comes after DESTROY returns */
		snprintf(acc + strlen(acc), sizeof(acc) - strlen(acc), "%s%u", acc[0] ? ", " : "layers ", layers);
	}
	if (!o->iters)
		layers_probe(d, r, &e, acc, sizeof(acc));
	rt_env_fini(d->fd, &e);
	snprintf(r->detail, sizeof(r->detail), "%s", acc);
	dev_sanity(d, r);
	return R_PASS;
}
