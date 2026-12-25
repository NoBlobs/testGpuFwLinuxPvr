// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * Firmware paths that neither the UAPI nor Vulkan reaches, through the test-only
 * kernel patches patchs/linux/0001 and 0002: rings blocked on a fence and released
 * from another ring, full rings, more contexts than a firmware may track, contexts
 * destroyed with commands queued, sync checkpoints, forced updates, cleanup of busy
 * resources, power requests and MMU cache flags.
 *
 * Almost none of it runs a GPU job: the commands written into the rings (updates of
 * a scratch page, fences, nulls) are executed by the firmware itself, so a failure
 * points at its scheduler and not at the GPU. As in t_fwcmd.c, only text lines are
 * written here; the kernel builds the commands.
 *
 * The GPU is kept powered (power/control = on) while a test runs: a blocked ring is
 * otherwise cut by runtime suspend.
 */
#include "lfwt.h"
#include "stream.h"
#include "inject.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------ helpers */
/* One client CCB, a line of pvr_test/queues. */
struct ring {
	unsigned long id;
	uint32_t type, job, fw_addr, roff, woff;
};
constexpr uint32_t MAX_RINGS = 512;

/* A context of this file and one of its rings. */
struct fctx {
	uint32_t handle;
	unsigned long id;
	uint32_t job;
};

static char hook[256];          /* kccb_inject; set by run_awake() */

static int queues_path(char *out, size_t len)
{
	char p[200];

	if (inject_path(p, sizeof(p)))
		return -ENOENT;
	*strrchr(p, '/') = 0;
	snprintf(out, len, "%.200s/queues", p);
	return access(out, R_OK) ? -errno : 0;
}

/* Every ring of the device; the count, or -errno. */
static int rings_read(struct ring *v, uint32_t max)
{
	char p[256], line[160];
	uint32_t n = 0;

	if (queues_path(p, sizeof(p)))
		return -ENOENT;
	FILE *f = fopen(p, "re");

	if (!f)
		return -errno;
	while (n < max && fgets(line, sizeof(line), f))
		if (sscanf(line, "%lu %u %u %x %u %u", &v[n].id, &v[n].type, &v[n].job, &v[n].fw_addr,
			   &v[n].roff, &v[n].woff) == 6)
			n++;
	fclose(f);
	return (int)n;
}

/* Send a formatted line. */
[[gnu::format(printf, 1, 2)]] static int say(const char *fmt, ...)
{
	char line[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	return inject(hook, line);
}

/* Word i (0 to 3) of the scratch page. */
static uint32_t word(uint32_t i)
{
	uint32_t w[4] = { 0 };

	return read_ufos(hook, w) ? ~0u : w[i & 3];
}

/* The return flags of the last KCCB command, or ~0. */
static uint32_t last_rtn(void)
{
	char name[64];
	uint32_t slot, rtn = ~0u;
	FILE *f = fopen(hook, "re");

	if (!f)
		return ~0u;
	if (fscanf(f, "%63s slot=%u rtn=%x", name, &slot, &rtn) != 3)
		rtn = ~0u;
	fclose(f);
	return rtn;
}
/* bits of the return slot, as the driver tests them */
static constexpr uint32_t RTN_EXECUTED = 1;
static constexpr uint32_t RTN_BUSY = 2;
static constexpr uint32_t RTN_POLL_FAILURE = 4;

/* The state of the fake ZS buffer, or ~0. */
static uint32_t zs_state(void)
{
	char line[256];
	uint32_t s = ~0u;
	FILE *f = fopen(hook, "re");

	if (!f)
		return ~0u;
	while (fgets(line, sizeof(line), f))
		sscanf(line, "zs %u", &s);
	fclose(f);
	return s;
}

/* A new context, and the id the kernel knows it by. `job` picks the ring to use. */
static int fctx_new(struct dev *d, int fd, uint32_t vm, uint32_t job, struct fctx *c)
{
	static struct ring before[MAX_RINGS], after[MAX_RINGS];
	const uint32_t type = job == DRM_PVR_JOB_TYPE_COMPUTE	    ? DRM_PVR_CTX_TYPE_COMPUTE :
			      job == DRM_PVR_JOB_TYPE_TRANSFER_FRAG ? DRM_PVR_CTX_TYPE_TRANSFER_FRAG :
								      DRM_PVR_CTX_TYPE_RENDER;
	const int nb = rings_read(before, MAX_RINGS);
	int e = nb < 0 ? nb : ctx_create_zero(d, fd, type, 0, vm, &c->handle);

	if (e)
		return e;
	const int na = rings_read(after, MAX_RINGS);

	for (int i = 0; i < na; i++) {
		bool old = after[i].job != job;

		for (int k = 0; k < nb && !old; k++)
			old = before[k].id == after[i].id;
		if (!old) {
			c->id = after[i].id;
			c->job = job;
			return 0;
		}
	}
	ctx_destroy(fd, c->handle);
	return -ESRCH;
}

/* Wait until the firmware consumed everything in the ring. */
static int drained(const struct fctx *c, uint32_t timeout_ms)
{
	static struct ring v[MAX_RINGS];
	const uint64_t end = now_ns() + timeout_ms * 1000000ull;

	for (;;) {
		const bool last = now_ns() > end;
		const int n = rings_read(v, MAX_RINGS);

		for (int i = 0; i < n; i++)
			if (v[i].id == c->id && v[i].job == c->job && v[i].roff == v[i].woff)
				return 0;
		if (last)
			return -ETIMEDOUT;
		usleep(2000);
	}
}

/* A client CCB command on ring c; `rest` has the other keys. */
#define CCB(c, rest, ...) \
	say("ccb ctx=%lu job=%u " rest, (c)->id, (c)->job __VA_OPT__(,) __VA_ARGS__)

/* `call` must block the ring. */
#define EXPECT_BLOCKED(r, call)                                                 \
	EXPECT(r, (call) == -ETIMEDOUT, "%s: the ring was not blocked", #call)

static const uint32_t all_jobs[4] = { DRM_PVR_JOB_TYPE_COMPUTE, DRM_PVR_JOB_TYPE_TRANSFER_FRAG,
				      DRM_PVR_JOB_TYPE_GEOMETRY, DRM_PVR_JOB_TYPE_FRAGMENT };

/* Run `body` with both patches there and the GPU kept on; then the health checks. */
static enum result run_awake(struct dev *d, const struct opts *o, struct report *r, test_fn body,
			     const char *after)
{
	char p[256], ctl[32];

	if (inject_path(hook, sizeof(hook)) || queues_path(p, sizeof(p))) {
		snprintf(r->detail, sizeof(r->detail),
			 "needs the test-only kernel patches patchs/linux/0001 and 0002, and root");
		return R_SKIP;
	}
	SETUP(dev_power_read(d->path, "control", ctl, sizeof(ctl)));
	SETUP(dev_power_write(d->path, "control", "on"));

	enum result res = inject(hook, "health") ? R_SETUP : body(d, o, r);

	if (res == R_PASS)
		EXPECT_OK(r, inject(hook, "health"));
	dev_power_write(d->path, "control", ctl);
	if (res == R_PASS)
		dev_health(d, o, r, after);
	return res;
}

#define AWAKE(name, after)                                                              \
	enum result t_##name(struct dev *d, const struct opts *o, struct report *r)     \
	{                                                                               \
		return run_awake(d, o, r, b_##name, after);                             \
	}

/* ------------------------------------------------------------ more contexts than the table */
/*
 * -n contexts (default 80) in 10 VMs, all alive, each kicked with a command that adds 1
 * to a word; twice. A context whose kick was dropped never consumes its ring. Then
 * every second context is replaced by a new one, and all are kicked again. One more
 * ring waits on a fence all the while: the firmware must not forget it to make room
 * (that takes more contexts than its table has entries, see -n).
 */
static enum result b_fwcmd_ctx_table(struct dev *d, const struct opts *o, struct report *r)
{
	constexpr uint32_t VMS = 10;
	const uint32_t n = OPT(o->iters, 80u) > 400 ? 400 : OPT(o->iters, 80u);
	struct fctx *c = calloc(n, sizeof(*c));
	uint32_t vm[VMS], made = 0, lost = 0, first = 0, kicks = 0;

	SETUP(c ? 0 : -ENOMEM);
	for (uint32_t i = 0; i < VMS; i++)
		SETUP(vm_create(d->fd, &vm[i]));
	struct fctx waiting;

	SETUP(say("poke ufo=0 value=0"));
	SETUP(say("poke ufo=1 value=0"));
	SETUP(say("poke ufo=2 value=0"));
	SETUP(fctx_new(d, d->fd, vm[0], DRM_PVR_JOB_TYPE_COMPUTE, &waiting));
	EXPECT_BLOCKED(r, CCB(&waiting, "cmd=fence ufo=1 value=1 timeout_ms=100"));
	EXPECT_OK(r, CCB(&waiting, "cmd=update ufo=2 value=1 nowait=1"));
	for (; made < n; made++)
		if (EXPECT_OK(r, fctx_new(d, d->fd, vm[made % VMS], all_jobs[made % 4], &c[made])))
			break;
	for (uint32_t round = 0; round < 3; round++) {
		if (round == 2)
			for (uint32_t i = 0; i < made; i += 2) {
				EXPECT_OK(r, ctx_destroy(d->fd, c[i].handle));
				SETUP(fctx_new(d, d->fd, vm[i % VMS], c[i].job, &c[i]));
			}
		for (uint32_t i = 0; i < made && lost < 8; i++) {
			kicks++;
			if (CCB(&c[i], "cmd=rmw_update ufo=0 value=1 timeout_ms=300")) {
				first = lost++ ? first : i + 1;
				if (lost == 1)
					check_fail(r, __FILE__, __LINE__,
						   "round %u: the kick of context %u of %u was lost", round, i + 1,
						   made);
			}
		}
	}
	const uint32_t sum = word(0);

	EXPECT(r, lost == 0, "%u kicks lost (stopped at 8), the first of context %u", lost, first);
	EXPECT(r, sum == kicks - lost, "the updates add up to %u, expected %u", sum, kicks - lost);
	EXPECT(r, word(2) == 0, "the ring that waits ran past its fence");
	EXPECT_OK(r, say("poke ufo=1 value=1"));
	EXPECT(r, drained(&waiting, 1000) == 0 && word(2) == 1, "the ring that waited was forgotten");
	EXPECT_OK(r, ctx_destroy(d->fd, waiting.handle));
	for (uint32_t i = 0; i < made; i++)
		ctx_destroy(d->fd, c[i].handle);
	for (uint32_t i = 0; i < VMS; i++)
		vm_destroy(d->fd, vm[i]);
	free(c);
	snprintf(r->detail, sizeof(r->detail), "%u live contexts, %u kicks, %u lost", made, kicks, lost);
	return R_PASS;
}
AWAKE(fwcmd_ctx_table, "many contexts")

/* ------------------------------------------------------------ ring wrap and full rings */
/*
 * Every kind of ring: three laps with large commands (the wrap leaves a padding
 * command), then a ring filled up behind a fence, with small commands, and released:
 * more commands than one scheduling pass may take. An update after every tenth
 * command, and one at the end, show that none was skipped or run twice.
 */
static enum result b_fwcmd_ccb_wrap(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t laps = OPT(o->iters, 3u);
	uint32_t vm, total = 0, queued_max = 0;

	SETUP(vm_create(d->fd, &vm));
	for (uint32_t k = 0; k < 4; k++) {
		const char *ring = job_type_name(all_jobs[k]);
		struct fctx c;
		uint32_t adds = 0;

		SETUP(fctx_new(d, d->fd, vm, all_jobs[k], &c));
		SETUP(say("poke ufo=0 value=0"));
		/* 32 KiB rings: about 114 commands of 248 + 40 bytes per lap */
		for (uint32_t i = 0; i < laps * 115; i++) {
			int e = i % 10 == 9 ? CCB(&c, "cmd=rmw_update ufo=0 value=1") :
					      CCB(&c, "cmd=null size=248");

			adds += i % 10 == 9;
			total++;
			if (!EXPECT(r, e == 0, "%s ring, command %u: %s", ring, i, errname(e)))
				break;
		}
		EXPECT(r, word(0) == adds, "%s ring: %u updates seen, expected %u", ring, word(0), adds);

		/* full, behind a fence */
		uint32_t queued = 0;
		int e = 0;

		SETUP(say("poke ufo=0 value=0"));
		SETUP(say("poke ufo=1 value=0"));
		EXPECT_BLOCKED(r, CCB(&c, "cmd=fence ufo=1 value=1 timeout_ms=100"));
		while (queued < 2000 && !(e = CCB(&c, "cmd=rmw_update ufo=0 value=1 nowait=1")))
			queued++;
		EXPECT(r, e == -ENOSPC, "%s ring: %u commands queued, then %s", ring, queued, errname(e));
		EXPECT(r, word(0) == 0, "%s ring: commands ran past an unsatisfied fence", ring);
		EXPECT_OK(r, say("poke ufo=1 value=1"));
		EXPECT(r, drained(&c, 3000) == 0, "%s ring: not drained after its fence was satisfied", ring);
		EXPECT(r, word(0) == queued, "%s ring: %u of %u queued updates ran", ring, word(0), queued);
		queued_max = queued > queued_max ? queued : queued_max;
		EXPECT_OK(r, ctx_destroy(d->fd, c.handle));
	}
	vm_destroy(d->fd, vm);
	snprintf(r->detail, sizeof(r->detail), "%u commands over %u laps of 4 rings; %u queued behind a fence",
		 total, laps, queued_max);
	return R_PASS;
}
AWAKE(fwcmd_ccb_wrap, "ring wraps")

/* ------------------------------------------------------------ fences between rings */
/*
 * Each kind of ring blocked on a word and released by the update of a ring of the next
 * kind, in another VM; the command behind the fence must not run before. Then the
 * partial-render fence (reached when the word is at or past the value, also across the
 * wrap of 32 bits), and fences and updates of 32 words.
 */
static enum result b_fwcmd_fence(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	struct fctx c[4];
	uint32_t vm[4];

	for (uint32_t k = 0; k < 4; k++) {
		SETUP(vm_create(d->fd, &vm[k]));
		SETUP(fctx_new(d, d->fd, vm[k], all_jobs[k], &c[k]));
	}
	for (uint32_t k = 0; k < 4; k++) {
		const struct fctx *a = &c[k], *b = &c[(k + 1) % 4];
		const char *ring = job_type_name(a->job);

		SETUP(say("poke ufo=0 value=0"));
		SETUP(say("poke ufo=1 value=0"));
		EXPECT_BLOCKED(r, CCB(a, "cmd=fence ufo=0 value=5 timeout_ms=200"));
		EXPECT_OK(r, CCB(a, "cmd=update ufo=1 value=77 nowait=1"));
		for (uint32_t v = 4; v <= 6; v += 2) {
			EXPECT_OK(r, CCB(b, "cmd=update ufo=0 value=%u", v));
			EXPECT(r, drained(a, 100) != 0 && word(1) == 0, "%s ring: a fence on 5 released by %u",
			       ring, v);
		}
		EXPECT_OK(r, CCB(b, "cmd=update ufo=0 value=5"));
		EXPECT(r, drained(a, 1000) == 0, "%s ring: not released by the update of a %s ring", ring,
		       job_type_name(b->job));
		EXPECT(r, word(1) == 77, "%s ring: the update behind the fence gave %u, expected 77", ring,
		       word(1));

		/* read-modify-write */
		SETUP(say("poke ufo=2 value=10"));
		EXPECT_OK(r, CCB(a, "cmd=rmw_update ufo=2 value=7"));
		EXPECT_OK(r, CCB(a, "cmd=unfenced_rmw_update ufo=2 value=0xffffffff"));
		EXPECT(r, word(2) == 16, "%s ring: 10 + 7 - 1 gave %u", ring, word(2));

		/* the partial-render fence compares, with wrap */
		SETUP(say("poke ufo=0 value=2"));
		EXPECT_OK(r, CCB(a, "cmd=fence_pr ufo=0 value=1"));
		EXPECT_OK(r, CCB(a, "cmd=fence_pr ufo=0 value=0xfffffffe"));
		EXPECT_BLOCKED(r, CCB(a, "cmd=fence_pr ufo=0 value=3 timeout_ms=200"));
		EXPECT_OK(r, CCB(b, "cmd=update ufo=0 value=4"));
		EXPECT(r, drained(a, 1000) == 0, "%s ring: fence_pr not released by a later value", ring);

		/* 32 words in one command */
		EXPECT_OK(r, CCB(b, "cmd=update ufo=0 ufos=32 value=9"));
		EXPECT(r, word(3) == 9, "an update of 32 words left word 3 at %u", word(3));
		EXPECT_OK(r, CCB(a, "cmd=fence ufo=0 ufos=32 value=9"));
		EXPECT_OK(r, say("poke ufo=31 value=8"));
		EXPECT_BLOCKED(r, CCB(a, "cmd=fence ufo=0 ufos=32 value=9 timeout_ms=200"));
		EXPECT_OK(r, say("poke ufo=31 value=9"));
		EXPECT(r, drained(a, 1000) == 0, "%s ring: a fence of 32 words not released", ring);
	}
	for (uint32_t k = 0; k < 4; k++) {
		EXPECT_OK(r, ctx_destroy(d->fd, c[k].handle));
		EXPECT_OK(r, vm_destroy(d->fd, vm[k]));
	}
	snprintf(r->detail, sizeof(r->detail),
		 "4 rings blocked and released by another one; read-modify-write; wrapping and 32-word fences");
	return R_PASS;
}
AWAKE(fwcmd_fence, "fences between rings")

/* ------------------------------------------------------------ destroyed while blocked */
/*
 * A context destroyed (then: its fd closed) while its ring waits on a fence, with an
 * update behind it. The memory of the ring is gone: when the fence's word gets its
 * value, that update must not run, and new contexts, which may get the same firmware
 * address, must work.
 */
static enum result b_fwcmd_fence_destroy(struct dev *d, const struct opts *o, struct report *r)
{
	const uint32_t n = OPT(o->iters, 5u);
	uint32_t vm, destroyed = 0;

	SETUP(vm_create(d->fd, &vm));
	for (uint32_t i = 0; i < 4 * n; i++) {
		const bool by_close = i % 2;
		const int fd = by_close ? dev_fd(d) : d->fd;
		uint32_t v = vm;
		struct fctx c, next;

		SETUP(fd < 0 ? fd : 0);
		if (by_close)
			SETUP(vm_create(fd, &v));
		SETUP(say("poke ufo=0 value=0"));
		SETUP(say("poke ufo=1 value=0"));
		SETUP(fctx_new(d, fd, v, all_jobs[i / 2 % 4], &c));
		EXPECT_BLOCKED(r, CCB(&c, "cmd=fence ufo=0 value=1 timeout_ms=50"));
		EXPECT_OK(r, CCB(&c, "cmd=update ufo=1 value=99 nowait=1"));
		if (by_close)
			close(fd);
		else
			EXPECT_OK(r, ctx_destroy(fd, c.handle));
		destroyed++;
		EXPECT_OK(r, say("health"));
		SETUP(say("poke ufo=0 value=1"));
		SETUP(fctx_new(d, d->fd, vm, all_jobs[i / 2 % 4], &next));
		EXPECT_OK(r, CCB(&next, "cmd=update ufo=2 value=%u", i + 1));
		EXPECT(r, word(2) == i + 1, "the update of a new context gave %u, expected %u", word(2), i + 1);
		EXPECT(r, word(1) == 0, "a command of a destroyed context ran");
		EXPECT_OK(r, ctx_destroy(d->fd, next.handle));
	}
	vm_destroy(d->fd, vm);
	snprintf(r->detail, sizeof(r->detail), "%u contexts destroyed or closed while blocked on a fence",
		 destroyed);
	return R_PASS;
}
AWAKE(fwcmd_fence_destroy, "contexts destroyed while blocked")

/* ------------------------------------------------------------ sync checkpoints, forced updates */
/*
 * Fences and updates on sync checkpoints: an active one blocks, a signalled and an
 * errored one pass, an update signals it. FORCE_UPDATE must release a ring blocked on
 * an active checkpoint and leave a mark on it; on a ring that is not blocked, or
 * blocked on a plain word, it must do no harm.
 */
static enum result b_fwcmd_checkpoint(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	uint32_t vm;

	SETUP(vm_create(d->fd, &vm));
	SETUP(say("poke ufo=1 mark=active"));
	const uint32_t active = word(1);

	SETUP(say("poke ufo=1 mark=signaled"));
	const uint32_t signaled = word(1);

	for (uint32_t k = 0; k < 4; k++) {
		const char *ring = job_type_name(all_jobs[k]);
		struct fctx c;

		SETUP(fctx_new(d, d->fd, vm, all_jobs[k], &c));
		static const char *const marks[] = { "signaled", "errored" };

		for (uint32_t m = 0; m < 2; m++) {
			SETUP(say("poke ufo=0 mark=%s", marks[m]));
			EXPECT_OK(r, CCB(&c, "cmd=fence ufo=0 checkpoint=1"));
			SETUP(say("poke ufo=0 mark=active"));
			EXPECT_BLOCKED(r, CCB(&c, "cmd=fence ufo=0 checkpoint=1 timeout_ms=100"));
			EXPECT_OK(r, say("poke ufo=0 mark=%s", marks[m]));
			EXPECT(r, drained(&c, 1000) == 0, "%s ring: not released by a checkpoint marked %s", ring,
			       marks[m]);
		}
		SETUP(say("poke ufo=0 mark=active"));
		EXPECT_OK(r, CCB(&c, "cmd=update ufo=0 checkpoint=1"));
		EXPECT(r, word(0) == signaled, "%s ring: an update left the checkpoint at 0x%x", ring, word(0));

		/* forced: not blocked, blocked on a checkpoint, blocked on a word */
		EXPECT_OK(r, say("unblock id=%lu job=%u", c.id, c.job));
		SETUP(say("poke ufo=0 mark=active"));
		EXPECT_BLOCKED(r, CCB(&c, "cmd=fence ufo=0 checkpoint=1 timeout_ms=100"));
		EXPECT_OK(r, say("unblock id=%lu job=%u", c.id, c.job));
		EXPECT(r, drained(&c, 1000) == 0, "%s ring: not released by FORCE_UPDATE", ring);
		EXPECT(r, word(0) != active, "%s ring: FORCE_UPDATE left the checkpoint active", ring);
		SETUP(say("poke ufo=0 value=0"));
		EXPECT_BLOCKED(r, CCB(&c, "cmd=fence ufo=0 value=1 timeout_ms=100"));
		EXPECT_OK(r, say("unblock id=%lu job=%u", c.id, c.job));
		EXPECT_OK(r, say("poke ufo=0 value=1"));
		EXPECT(r, drained(&c, 1000) == 0, "%s ring: stuck after FORCE_UPDATE on a plain fence", ring);
		EXPECT_OK(r, ctx_destroy(d->fd, c.handle));
	}
	vm_destroy(d->fd, vm);
	snprintf(r->detail, sizeof(r->detail),
		 "checkpoints active, signalled, errored and forced, on 4 rings");
	return R_PASS;
}
AWAKE(fwcmd_checkpoint, "sync checkpoints")

/* ------------------------------------------------------------ a corrupt ring */
/*
 * A command header without the magic word. The firmware cannot go on in that ring, but
 * it must keep serving the others, take more kicks of the bad one, and forget it when
 * its context is destroyed: then the GPU must be able to suspend.
 */
static enum result b_fwcmd_bad_header(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	uint32_t vm;

	SETUP(vm_create(d->fd, &vm));
	for (uint32_t k = 0; k < 4; k++) {
		const char *ring = job_type_name(all_jobs[k]);
		struct fctx bad, good;

		SETUP(fctx_new(d, d->fd, vm, all_jobs[k], &bad));
		SETUP(fctx_new(d, d->fd, vm, all_jobs[k], &good));
		SETUP(say("poke ufo=0 value=0"));
		SETUP(say("poke ufo=1 value=0"));
		EXPECT_BLOCKED(r, CCB(&bad, "cmd=null type=0x12345678 size=8 timeout_ms=100"));
		for (uint32_t i = 1; i <= 5; i++) {
			EXPECT_BLOCKED(r, CCB(&bad, "cmd=update ufo=1 value=1 timeout_ms=20"));
			EXPECT_OK(r, CCB(&good, "cmd=update ufo=0 value=%u", i));
			EXPECT(r, word(0) == i, "%s ring next to a corrupt one: %u, expected %u", ring, word(0), i);
		}
		EXPECT(r, word(1) == 0, "%s ring: a command after a corrupt header ran", ring);
		EXPECT_OK(r, ctx_destroy(d->fd, bad.handle));
		EXPECT_OK(r, CCB(&good, "cmd=update ufo=0 value=50"));
		EXPECT_OK(r, ctx_destroy(d->fd, good.handle));
	}
	vm_destroy(d->fd, vm);
	snprintf(r->detail, sizeof(r->detail), "a corrupt header in 4 rings, next to good ones");
	return R_PASS;
}

enum result t_fwcmd_bad_header(struct dev *d, const struct opts *o, struct report *r)
{
	enum result res = run_awake(d, o, r, b_fwcmd_bad_header, "a corrupt ring");
	char ctl[32];

	if (res != R_PASS || dev_power_read(d->path, "control", ctl, sizeof(ctl)) ||
	    strncmp(ctl, "auto", 4))
		return res;
	EXPECT(r, wait_runtime_status(d->path, "suspended", autosuspend_delay_ms(d->path) + 3000) == 0,
	       "the GPU does not suspend after a corrupt ring was destroyed");
	return res;
}

/* ------------------------------------------------------------ payloads */
/*
 * PRIORITY with every level and out of range, and POST_TIMESTAMP at addresses where
 * nothing may be written (null, unmapped, not aligned, beyond 40 bits, a read of the
 * page tables that ends early) and with no payload, and unknown command types: each
 * must be consumed, and the GPU's mapped memory next to them must not change.
 */
static enum result b_fwcmd_payload(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	uint32_t vm, sent = 0;
	struct bo b;

	SETUP(vm_create(d->fd, &vm));
	SETUP(bo_new(d, d->fd, vm, DRM_PVR_HEAP_GENERAL, 8192, DRM_PVR_BO_ALLOW_CPU_USERSPACE_ACCESS, &b));
	memset(b.map, 0xa5, 8192);
	const uint64_t addrs[] = { 0, 16, b.va + 8, b.va + 1, b.va + (1ull << 30), b.va + (1ull << 21),
				   (1ull << 40) - 16, 1ull << 40, ~0ull << 4 };

	for (uint32_t k = 0; k < 4; k++) {
		const char *ring = job_type_name(all_jobs[k]);
		struct fctx c;

		SETUP(fctx_new(d, d->fd, vm, all_jobs[k], &c));
		for (uint32_t p = 0; p < 5; p++, sent++)
			EXPECT_OK(r, CCB(&c, "cmd=priority p0=%u", p < 4 ? p : ~0u));
		EXPECT_OK(r, CCB(&c, "cmd=priority p0=0"));
		for (size_t i = 0; i < sizeof(addrs) / sizeof(addrs[0]); i++, sent++) {
			int e = CCB(&c, "cmd=post_timestamp p0=0x%llx", (unsigned long long)addrs[i]);

			EXPECT(r, e == 0, "%s ring: a timestamp at 0x%llx: %s", ring,
			       (unsigned long long)addrs[i], errname(e));
		}
		EXPECT_OK(r, CCB(&c, "cmd=post_timestamp size=0"));
		/* command types no firmware knows, without and with the "task" bit */
		EXPECT_OK(r, CCB(&c, "cmd=null type=0x2abc00fa size=8"));
		EXPECT_OK(r, CCB(&c, "cmd=null type=0x2abc80fa size=8"));
		sent += 3;
		SETUP(say("poke ufo=0 value=0"));
		EXPECT_OK(r, CCB(&c, "cmd=update ufo=0 value=3"));
		EXPECT(r, word(0) == 3, "%s ring: the update after them gave %u", ring, word(0));
		EXPECT_OK(r, ctx_destroy(d->fd, c.handle));
	}
	uint32_t changed = 0;

	for (uint32_t i = 0; i < 8192; i++)
		changed += ((const volatile uint8_t *)b.map)[i] != 0xa5;
	EXPECT(r, changed == 0, "%u bytes written by timestamps at bad addresses", changed);
	bo_free(d->fd, &b);
	vm_destroy(d->fd, vm);
	snprintf(r->detail, sizeof(r->detail), "%u priority, timestamp and unknown commands on 4 rings", sent);
	return R_PASS;
}
AWAKE(fwcmd_payload, "unusual payloads")

/* ------------------------------------------------------------ cleanup */
/*
 * CLEANUP of a context whose ring is blocked must answer "busy"; again, or of an idle
 * one, not. The kernel frees the memory after either, so the firmware must have let go
 * of it: a new kick makes it known again. Free lists, datasets and unknown types with a
 * null address must be answered too.
 */
static enum result b_fwcmd_cleanup(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	uint32_t vm;

	SETUP(vm_create(d->fd, &vm));
	for (uint32_t k = 0; k < 4; k++) {
		const char *ring = job_type_name(all_jobs[k]);
		struct fctx c;

		SETUP(fctx_new(d, d->fd, vm, all_jobs[k], &c));
		SETUP(say("poke ufo=0 value=0"));
		/* never kicked, then idle */
		for (uint32_t i = 0; i < 2; i++) {
			EXPECT_OK(r, say("cleanup what=context id=%lu job=%u", c.id, c.job));
			EXPECT(r, last_rtn() == RTN_EXECUTED, "%s ring: cleanup when idle returned 0x%x", ring,
			       last_rtn());
			EXPECT_OK(r, CCB(&c, "cmd=null"));
		}
		EXPECT_BLOCKED(r, CCB(&c, "cmd=fence ufo=0 value=1 timeout_ms=100"));
		EXPECT_OK(r, say("cleanup what=context id=%lu job=%u", c.id, c.job));
		EXPECT(r, last_rtn() == (RTN_EXECUTED | RTN_BUSY), "%s ring: cleanup when blocked returned 0x%x",
		       ring, last_rtn());
		EXPECT_OK(r, say("cleanup what=context id=%lu job=%u", c.id, c.job));
		EXPECT_OK(r, say("poke ufo=0 value=1"));
		EXPECT_OK(r, CCB(&c, "cmd=null"));
		EXPECT_OK(r, ctx_destroy(d->fd, c.handle));
	}
	EXPECT_OK(r, say("cleanup what=hwrt addr=0"));
	EXPECT_OK(r, say("cleanup what=freelist addr=0"));
	EXPECT_OK(r, say("cleanup what=zsbuffer addr=0"));
	EXPECT_OK(r, say("cleanup what=99 addr=0"));
	vm_destroy(d->fd, vm);
	snprintf(r->detail, sizeof(r->detail), "contexts never used, idle and blocked on 4 rings; null resources");
	return R_PASS;
}
AWAKE(fwcmd_cleanup, "cleanup requests")

/* A ZS buffer backed on demand, as a partial render uses it (a fake one, see patch 0002). */
static enum result b_fwcmd_zsbuffer(struct dev *d, const struct opts *o, struct report *r)
{
	(void)d;
	(void)o;
	SETUP(say("poke ufo=0 value=0"));       /* makes the scratch page */
	EXPECT_OK(r, say("zs_set on_demand=0 state=backed"));
	EXPECT_OK(r, say("cleanup what=zsbuffer zs=1"));
	EXPECT(r, last_rtn() == RTN_EXECUTED, "always backed: cleanup returned 0x%x", last_rtn());
	EXPECT_OK(r, say("zs_set on_demand=1 state=unbacked"));
	EXPECT_OK(r, say("cleanup what=zsbuffer zs=1"));
	EXPECT(r, last_rtn() == RTN_EXECUTED, "not backed: cleanup returned 0x%x", last_rtn());
	EXPECT_OK(r, say("zs_set on_demand=1 state=unbacked submitted=2 executed=1"));
	EXPECT_OK(r, say("cleanup what=zsbuffer zs=1"));
	EXPECT(r, last_rtn() == (RTN_EXECUTED | RTN_BUSY), "in use: cleanup returned 0x%x", last_rtn());

	/* the host's answers: backed, failed, backed again */
	EXPECT_OK(r, say("zs_set on_demand=1 state=unbacked"));
	const uint32_t unbacked = zs_state();

	EXPECT_OK(r, say("zs_done back=1 done=1"));
	const uint32_t backed = zs_state();

	EXPECT(r, backed != unbacked, "still not backed after the host backed it");
	EXPECT_OK(r, say("zs_done back=1 done=0"));
	EXPECT(r, zs_state() == unbacked, "state %u after the host failed to back it", zs_state());
	EXPECT_OK(r, say("zs_done back=1 done=1"));

	/* freed while backed: the firmware asks the host to unback it, busy until then */
	for (uint32_t i = 0; i < 2; i++) {
		EXPECT_OK(r, say("cleanup what=zsbuffer zs=1"));
		EXPECT(r, last_rtn() == (RTN_EXECUTED | RTN_BUSY), "backed: cleanup %u returned 0x%x", i + 1,
		       last_rtn());
	}
	EXPECT_OK(r, say("zs_done back=0 done=1"));
	EXPECT(r, zs_state() == unbacked, "state %u after the host unbacked it", zs_state());
	EXPECT_OK(r, say("cleanup what=zsbuffer zs=1"));
	EXPECT(r, last_rtn() == RTN_EXECUTED, "unbacked: cleanup returned 0x%x", last_rtn());
	snprintf(r->detail, sizeof(r->detail), "on-demand ZS buffer: backed, failed, unbacked, cleaned up");
	return R_PASS;
}
AWAKE(fwcmd_zsbuffer, "ZS buffer backing")

/* ------------------------------------------------------------ power requests, MMU caches */
/*
 * Power requests the driver never sends (number of units, power-off latency), and
 * forced idle with an all-zero compute job submitted meanwhile: it must wait, and end
 * after the request is cancelled.
 */
static enum result b_fwcmd_pow(struct dev *d, const struct opts *o, struct report *r)
{
	const uint64_t to = (uint64_t)OPT(o->timeout_s, 30u) * 1000000000ull;
	static const uint32_t args[] = { 1, 0, 1000, UINT32_MAX };
	static struct null_env n;
	uint32_t so;

	for (size_t i = 0; i < sizeof(args) / sizeof(args[0]); i++) {
		EXPECT_OK(r, say("pow req=units arg=%u", args[i]));
		EXPECT_OK(r, say("pow req=apm arg=%u", args[i]));
	}
	EXPECT_OK(r, say("pow req=idle_cancel"));       /* nothing to cancel */
	SETUP(null_init(d, d->fd, &n, false));
	SETUP(syncobj_create(d->fd, false, &so));
	EXPECT_OK(r, say("pow req=idle"));
	EXPECT_OK(r, say("pow req=idle"));
	EXPECT_OK(r, null_submit(d, d->fd, &n, DRM_PVR_JOB_TYPE_COMPUTE, so));
	int held = syncobj_wait(d->fd, so, 300000000ull);

	EXPECT_OK(r, say("pow req=idle_cancel"));
	EXPECT(r, held == -ETIME, "a job ran while the GPU was in forced idle: %s", errname(held));
	EXPECT(r, syncobj_wait(d->fd, so, to) == 0, "the job did not end after forced idle was cancelled");
	syncobj_destroy(d->fd, so);
	null_fini(d->fd, &n);
	snprintf(r->detail, sizeof(r->detail), "units, latency, forced idle with a job waiting, cancel");
	return R_PASS;
}
AWAKE(fwcmd_pow, "power requests")

/*
 * KCCB commands the driver only sends after a message of the firmware, with nothing in
 * them: a free list grown at a null address, a reconstruction of no free list, and the
 * state flags with no flag to set (1) or clear (2). Each must be executed, change
 * nothing, and leave the rings running. (Operation 0 replaces every flag: not sent.)
 */
static enum result b_fwcmd_empty(struct dev *d, const struct opts *o, struct report *r)
{
	(void)o;
	static const char *const lines[] = {
		"raw 0x2abc006e 0 0 0 0",       /* FREELIST_GROW_UPDATE */
		"raw 0x2abc0070 0",             /* FREELISTS_RECONSTRUCTION_UPDATE */
		"raw 0x2abc00d1 0 1",           /* STATEFLAGS_CTRL: set no flag */
		"raw 0x2abc00d1 0 2",           /* STATEFLAGS_CTRL: clear no flag */
	};
	uint32_t vm, n = 0;
	struct fctx c;

	SETUP(vm_create(d->fd, &vm));
	SETUP(fctx_new(d, d->fd, vm, DRM_PVR_JOB_TYPE_COMPUTE, &c));
	SETUP(say("poke ufo=0 value=0"));
	for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
		EXPECT(r, inject(hook, lines[i]) == 0, "\"%s\" not executed", lines[i]);
		EXPECT(r, last_rtn() == RTN_EXECUTED, "\"%s\" returned 0x%x", lines[i], last_rtn());
		EXPECT_OK(r, CCB(&c, "cmd=update ufo=0 value=%u", ++n));
		EXPECT(r, word(0) == n, "after \"%s\" an update gave %u, expected %u", lines[i], word(0), n);
	}
	EXPECT_OK(r, ctx_destroy(d->fd, c.handle));
	vm_destroy(d->fd, vm);
	snprintf(r->detail, sizeof(r->detail), "%u commands with nothing to do", n);
	return R_PASS;
}
AWAKE(fwcmd_empty, "empty commands")

/* MMUCACHE with each flag, alone and together, with and without a sync word to write. */
static enum result b_fwcmd_mmucache(struct dev *d, const struct opts *o, struct report *r)
{
	(void)d;
	(void)o;
	static const uint32_t flags[] = { 0, 0x1, 0x2, 0x4, 0x8, 0x10, 0x18, 0x1f, 0x800, 0x400001f };
	uint32_t n = 0;

	SETUP(say("poke ufo=0 value=0"));
	for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
		for (uint32_t sync = 0; sync < 2; sync++) {
			const uint32_t value = ++n, before = word(0);

			EXPECT_OK(r, say("mmucache flags=0x%x sync=%u ufo=0 value=%u", flags[i], sync, value));
			EXPECT(r, !(last_rtn() & RTN_POLL_FAILURE), "flags 0x%x: the invalidation timed out",
			       flags[i]);
			EXPECT(r, word(0) == (sync ? value : before), "flags 0x%x, sync %u: the word is %u", flags[i],
			       sync, word(0));
		}
	}
	snprintf(r->detail, sizeof(r->detail), "%u MMU cache commands", n);
	return R_PASS;
}
AWAKE(fwcmd_mmucache, "MMU cache commands")
