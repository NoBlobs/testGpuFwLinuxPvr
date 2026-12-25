// SPDX-License-Identifier: GPL-3.0-or-later
/* Copyright (C) 2026 Thalles Campagnani */
/* linuxfwtest: command line, test registry and runner. */
#include "lfwt.h"

#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define VERSION "0.3"

int lfwt_trace;

/* tests */
#define T(fn) enum result fn(struct dev *, const struct opts *, struct report *)
T(t_query); T(t_query_size); T(t_bo); T(t_prime); T(t_vm); T(t_vm_race); T(t_ctx); T(t_freelist);
T(t_hwrt); T(t_fuzz_uapi); T(t_submit_inval); T(t_syncobj); T(t_ctx_churn); T(t_rt_churn);
T(t_fd_close); T(t_fork_exit); T(t_ctx_race); T(t_pm_idle); T(t_pm_awake); T(t_pm_delay);
T(t_dev_unbind); T(t_dev_reload); T(t_soak); T(t_null_cdm); T(t_null_tq); T(t_null_destroy);
T(t_rec_replay); T(t_rec_serial); T(t_rec_repeat); T(t_rec_parallel); T(t_rec_low);
T(t_rec_split); T(t_rec_merge); T(t_rec_shrink); T(t_rec_vmchurn); T(t_rec_trace); T(t_rec_pm);
T(t_rec_close); T(t_rec_kill); T(t_rec_destroy); T(t_rec_sweep); T(t_rec_detect); T(t_fuzz_stream);
T(t_rt_limits); T(t_rec_flood); T(t_rec_hang); T(t_hwr_matrix); T(t_hwr_pm); T(t_hwr_storm);
T(t_null_threads); T(t_rec_gap); T(t_geom_hold); T(t_sys_suspend); T(t_rec_churn);
T(t_bo_map); T(t_vm_heaps); T(t_ctx_callstack); T(t_deps); T(t_ctx_faulty); T(t_hwr_recon);
T(t_prio_latency); T(t_pm_load); T(t_fw_swap); T(t_fw_stall); T(t_rec_mix); T(t_rec_scenario); T(t_leaks);
T(t_hwrt_layers); T(t_fwcmd_ccb); T(t_hwr_reset); T(t_stall_kick); T(t_fwccb_restart);
T(t_fwcmd_slcflushinval); T(t_fwcmd_bp); T(t_fwcmd_zs_backing); T(t_fwcmd_zs_unbacking); T(t_fwcmd_regconfig); T(t_fwcmd_hwperf_update); T(t_fwcmd_hwperf_ctrl_blks); T(t_fwcmd_hwperf_custom); T(t_fwcmd_hwperf_enable_blks); T(t_fwcmd_hwperf_da_blks); T(t_fwcmd_coreclk); T(t_fwcmd_pdvfs_max); T(t_fwcmd_pdvfs_min); T(t_fwcmd_os_state); T(t_fwcmd_counter_dump); T(t_fwcmd_force_update); T(t_fwcmd_notify_woff); T(t_fwcmd_phr_cfg); T(t_fwcmd_wdg_cfg); T(t_fwcmd_stateflags); T(t_fwcmd_osid_prio); T(t_fwcmd_raw);
T(t_fwcmd_ctx_table); T(t_fwcmd_ccb_wrap); T(t_fwcmd_fence); T(t_fwcmd_fence_destroy); T(t_fwcmd_checkpoint); T(t_fwcmd_bad_header);
T(t_fwcmd_payload); T(t_fwcmd_cleanup); T(t_fwcmd_zsbuffer); T(t_fwcmd_pow); T(t_fwcmd_mmucache); T(t_fwcmd_empty); T(t_ctx_table); T(t_queue_deep); T(t_ctx_lost); T(t_job_timestamp); T(t_vm_bind); T(t_bind_race); T(t_bind_gate);
#undef T

const struct test tests[] = {
	{ "query", "uapi", t_query, 0, "every DEV_QUERY type, size negotiation, heap and static area layout" },
	{ "query-size", "uapi", t_query_size, 0, "DEV_QUERY with larger and smaller structs, bad pointers, short heap arrays" },
	{ "bo", "uapi", t_bo, 0, "CREATE_BO sizes and flags, mmap, GEM_CLOSE" },
	{ "prime", "uapi", t_prime, 0, "dma-buf export/import, self import, mmap and sync of the dma-buf, exporter closed first" },
	{ "vm", "uapi", t_vm, 0, "VM contexts, VM_MAP / VM_UNMAP bounds, heaps, partial and shared maps" },
	{ "vm-race", "uapi", t_vm_race, 0, "threads mapping and unmapping in one VM (shared page table levels)" },
	{ "vm-bind", "uapi", t_vm_bind, 0, "VM_BIND: refused arguments change nothing, replacing and partial unmaps, 100 binds and 100 jobs chained by syncobjs, each job writes through the map that is current" },
	{ "bind-race", "uapi", t_bind_race, 0, "threads with VM_BIND, VM_MAP and VM_UNMAP on one VM and on their own, VMs destroyed with binds queued" },
	{ "ctx", "uapi", t_ctx, 0, "CREATE_CONTEXT types, priorities, static state, handles (FW context create / cleanup)" },
	{ "freelist", "uapi", t_freelist, 0, "CREATE_FREE_LIST parameter rules and backing BO (FW free list create / cleanup)" },
	{ "hwrt", "uapi", t_hwrt, 0, "CREATE_HWRT_DATASET, free list references and destroy order (FW HWRT cleanup)" },
	{ "bo-map", "uapi", t_bo_map, 0, "a CPU-mapped BO across fork (child exits or is killed), GEM_CLOSE while mapped, partial munmap, mremap, remap" },
	{ "vm-heaps", "uapi", t_vm_heaps, 0, "user maps over every static data area (result recorded), the smallest heap mapped to its last page, nothing past its end" },
	{ "ctx-callstack", "uapi", t_ctx_callstack, 0, "call stack address: taken by render contexts, refused by compute and transfer" },
	{ "rt-limits", "uapi", t_rt_limits, 0, "free list and HWRT dataset fields at their extremes: max pages, grow thresholds 0/100, 2048 layers, region header sizes, ISP merge, shared free lists" },
	{ "hwrt-layers", "uapi", t_hwrt_layers, T_NOT_ALL, "HWRT datasets of 2, 16 and 2048 layers (-n: one count), then 2^24 layers measured: hung the BXE-2-32 board at 2048 with the clean-room firmware" },
	{ "fuzz-uapi", "uapi", t_fuzz_uapi, 0, "random UAPI operations checked against a model of the expected state (-n, -S)" },
	{ "submit-inval", "stream", t_submit_inval, T_NOT_ALL, "SUBMIT_JOBS argument validation; measures the command stream lengths (malformed streams: needs patch/linux/0001)" },
	{ "syncobj", "stream", t_syncobj, T_NOT_ALL, "job sync ops: bad flags, handle types, points, missing syncobjs and fences (needs patch/linux/0001)" },
	{ "ctx-churn", "life", t_ctx_churn, 0, "contexts of every type created and destroyed many times (FW cleanup)" },
	{ "rt-churn", "life", t_rt_churn, 0, "free lists and HWRT datasets created and destroyed many times" },
	{ "fd-close", "life", t_fd_close, 0, "an fd with every object type closed without destroying anything" },
	{ "fork-exit", "life", t_fork_exit, 0, "child processes that create objects and exit without cleanup" },
	{ "ctx-race", "life", t_ctx_race, 0, "threads creating and destroying contexts at the same time, one fd each and one shared fd" },
	{ "leaks", "life", t_leaks, 0, "-n rounds of contexts, render targets, populated fds (and replays): fds, maps, DRM clients and dma-bufs back to the baseline, kernel memory within 16 MiB" },
	{ "pm-idle", "pm", t_pm_idle, 0, "objects alive across runtime suspend; fd closed while suspended" },
	{ "pm-awake", "pm", t_pm_awake, 0, "GPU kept awake and idle (power/control=on): watchdog HEALTH_CHECK commands" },
	{ "pm-load", "pm", t_pm_load, T_NEEDS_REC, "power/control and the autosuspend delay changed every 20 ms while replays run: the replay must match" },
	{ "pm-delay", "pm", t_pm_delay, 0, "work under autosuspend delays 0, 1, 10 and 200 ms (POW commands between jobs)" },
	{ "sys-suspend", "device", t_sys_suspend, T_NOT_ALL, "suspend to RAM (rtcwake -m mem, -n seconds) with live objects, after cleanups, and during a replay" },
	{ "fw-swap", "device", t_fw_swap, T_NOT_ALL, "module reloads alternating the firmware directories of $LFWT_FW_DIRS (firmware_class.path)" },
	{ "fw-stall", "device", t_fw_stall, T_NOT_ALL, "a firmware that stops answering ($LFWT_FW_STALL_DIR): the kernel watchdog must report it and reset" },
	{ "fwcmd-slcflushinval", "fwcmd", t_fwcmd_slcflushinval, T_NOT_ALL, "KCCB slcflushinval through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-bp", "fwcmd", t_fwcmd_bp, T_NOT_ALL, "KCCB bp through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-zs-backing", "fwcmd", t_fwcmd_zs_backing, T_NOT_ALL, "KCCB zs_backing through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-zs-unbacking", "fwcmd", t_fwcmd_zs_unbacking, T_NOT_ALL, "KCCB zs_unbacking through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-regconfig", "fwcmd", t_fwcmd_regconfig, T_NOT_ALL, "KCCB regconfig through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-hwperf-update", "fwcmd", t_fwcmd_hwperf_update, T_NOT_ALL, "KCCB hwperf_update through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-hwperf-ctrl-blks", "fwcmd", t_fwcmd_hwperf_ctrl_blks, T_NOT_ALL, "KCCB hwperf_ctrl_blks through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-hwperf-custom", "fwcmd", t_fwcmd_hwperf_custom, T_NOT_ALL, "KCCB hwperf_custom through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-hwperf-enable-blks", "fwcmd", t_fwcmd_hwperf_enable_blks, T_NOT_ALL, "KCCB hwperf_enable_blks through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-hwperf-da-blks", "fwcmd", t_fwcmd_hwperf_da_blks, T_NOT_ALL, "KCCB hwperf_da_blks through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-coreclk", "fwcmd", t_fwcmd_coreclk, T_NOT_ALL, "KCCB coreclk through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-pdvfs-max", "fwcmd", t_fwcmd_pdvfs_max, T_NOT_ALL, "KCCB pdvfs_max through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-pdvfs-min", "fwcmd", t_fwcmd_pdvfs_min, T_NOT_ALL, "KCCB pdvfs_min through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-os-state", "fwcmd", t_fwcmd_os_state, T_NOT_ALL, "KCCB os_state through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-counter-dump", "fwcmd", t_fwcmd_counter_dump, T_NOT_ALL, "KCCB counter_dump through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-force-update", "fwcmd", t_fwcmd_force_update, T_NOT_ALL, "KCCB force_update through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-notify-woff", "fwcmd", t_fwcmd_notify_woff, T_NOT_ALL, "KCCB notify_woff through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-phr-cfg", "fwcmd", t_fwcmd_phr_cfg, T_NOT_ALL, "KCCB phr_cfg through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-wdg-cfg", "fwcmd", t_fwcmd_wdg_cfg, T_NOT_ALL, "KCCB wdg_cfg through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-stateflags", "fwcmd", t_fwcmd_stateflags, T_NOT_ALL, "KCCB stateflags through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-osid-prio", "fwcmd", t_fwcmd_osid_prio, T_NOT_ALL, "KCCB osid_prio through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-raw", "fwcmd", t_fwcmd_raw, T_NOT_ALL, "KCCB raw through the test-only kccb_inject patch: valid, out of range, repeated, during a replay" },
	{ "fwcmd-ccb", "fwcmd", t_fwcmd_ccb, T_NOT_ALL, "every client CCB command type (null, abort, fence, update, timestamps, tq_2d, tq_tdm, ...) into the rings of fresh contexts: consumed, updates written" },
	{ "fwcmd-ctx-table", "fwcmd", t_fwcmd_ctx_table, T_NOT_ALL, "80 live contexts (-n) kicked in turn, no GPU job: no kick may be lost (test patches 0001, 0002)" },
	{ "fwcmd-ccb-wrap", "fwcmd", t_fwcmd_ccb_wrap, T_NOT_ALL, "4 rings wrapped with padding, then filled behind a fence and released (test patches 0001, 0002)" },
	{ "fwcmd-fence", "fwcmd", t_fwcmd_fence, T_NOT_ALL, "rings blocked on a word and released by another ring; wrapping and 32-word fences (test patches 0001, 0002)" },
	{ "fwcmd-fence-destroy", "fwcmd", t_fwcmd_fence_destroy, T_NOT_ALL, "contexts destroyed, or their fd closed, while blocked on a fence (test patches 0001, 0002)" },
	{ "fwcmd-checkpoint", "fwcmd", t_fwcmd_checkpoint, T_NOT_ALL, "sync checkpoint fences and updates, and FORCE_UPDATE of a blocked ring (test patches 0001, 0002)" },
	{ "fwcmd-bad-header", "fwcmd", t_fwcmd_bad_header, T_NOT_ALL, "a corrupt command header: the other rings go on, the GPU still suspends (test patches 0001, 0002)" },
	{ "fwcmd-payload", "fwcmd", t_fwcmd_payload, T_NOT_ALL, "PRIORITY values, and POST_TIMESTAMP at addresses where nothing may be written (test patches 0001, 0002)" },
	{ "fwcmd-cleanup", "fwcmd", t_fwcmd_cleanup, T_NOT_ALL, "CLEANUP of unused, idle and blocked contexts, and of null resources (test patches 0001, 0002)" },
	{ "fwcmd-zsbuffer", "fwcmd", t_fwcmd_zsbuffer, T_NOT_ALL, "an on-demand ZS buffer: backed, failed, in use, unbacked, cleaned up (test patches 0001, 0002)" },
	{ "fwcmd-pow", "fwcmd", t_fwcmd_pow, T_NOT_ALL, "power requests: units, latency, forced idle with a job waiting, cancel (test patches 0001, 0002)" },
	{ "fwcmd-mmucache", "fwcmd", t_fwcmd_mmucache, T_NOT_ALL, "MMUCACHE with each flag, with and without a sync word (test patches 0001, 0002)" },
	{ "fwcmd-empty", "fwcmd", t_fwcmd_empty, T_NOT_ALL, "free list and state flag updates with nothing to do (test patches 0001, 0002)" },
	{ "hwr-reset", "hwr", t_hwr_reset, T_NOT_ALL, "soft and hard GPU resets forced by the kernel (test patch), with live objects and a replay: all works afterwards" },
	{ "stall-kick", "hwr", t_stall_kick, T_NOT_ALL, "commands the firmware never sees (doorbell skipped, test patch): watchdog vs scheduler timeout, timed" },
	{ "fwccb-restart", "hwr", t_fwccb_restart, T_NOT_ALL, "fake FWCCB GPU_RESTART, unknown and bad-magic messages (test patch): handled, device still works" },
	{ "dev-unbind", "device", t_dev_unbind, T_NOT_ALL, "driver unbound with live objects (and a replay running), then bound again" },
	{ "dev-reload", "device", t_dev_reload, T_NOT_ALL, "module reload refused with an fd open, then reloaded N times (-n)" },
	{ "soak", "stress", t_soak, T_NOT_ALL, "random mix of everything for -n seconds (default 600), seed -S" },
	{ "null-cdm", "hwr", t_null_cdm, T_NOT_ALL, "a compute job with all-zero registers: must finish (likely with an error), GPU still usable" },
	{ "null-tq", "hwr", t_null_tq, T_NOT_ALL, "a transfer job with all-zero registers: same" },
	{ "null-destroy", "hwr", t_null_destroy, T_NOT_ALL, "all-zero compute jobs queued, then context and fd destroyed at once" },
	{ "rec-hang", "hwr", t_rec_hang, T_NEEDS_REC | T_NOT_ALL, "replay a recording with a faulting or endless job (vkfwtest hwr-*): which of firmware reset, kernel watchdog and drm_sched timeout ends it, and when" },
	{ "hwr-matrix", "hwr", t_hwr_matrix, T_NEEDS_REC | T_NOT_ALL, "an all-zero job of each type beside an innocent replay, with recorded and with growing free lists: the replay must match" },
	{ "hwr-pm", "hwr", t_hwr_pm, T_NOT_ALL, "all-zero jobs that resume the GPU from runtime suspend or race its autosuspend timer" },
	{ "hwr-storm", "hwr", t_hwr_storm, T_NOT_ALL, "-n recoveries in a row (default 100), then two guilty data masters at once" },
	{ "deps", "hwr", t_deps, T_NOT_ALL, "job dependencies across contexts, fds (sync_file), processes, timeline points, signalled syncobjs and a chain; a future point is refused" },
	{ "ctx-faulty", "hwr", t_ctx_faulty, T_NOT_ALL, "a context is refused (EIO) after a job, exactly when the scheduler timed out; other and new contexts keep working" },
	{ "hwr-recon", "hwr", t_hwr_recon, T_NOT_ALL, "all-zero geometry and fragment jobs with growable free lists: free list reconstruction after the reset" },
	{ "geom-hold", "hwr", t_geom_hold, T_NOT_ALL, "a geometry job without its fragment keeps the GPU on, until the fragment job, the dataset or the fd ends (kernel patch 06)" },
	{ "bind-gate", "hwr", t_bind_gate, T_NOT_ALL, "binds behind a job that hangs: not applied before it ends, other VMs do not wait, applied across the reset; VM, fd and process gone while they wait" },
	{ "ctx-table", "hwr", t_ctx_table, T_NOT_ALL, "80 contexts (-n) in 10 VMs with an all-zero job each, and a job waiting for all" },
	{ "queue-deep", "hwr", t_queue_deep, T_NOT_ALL, "24 jobs queued on one HWRT dataset, destroyed while they wait" },
	{ "ctx-lost", "hwr", t_ctx_lost, T_NOT_ALL, "GET_CONTEXT_STATE (driver 1.2) after guilty jobs: lost, guilty, fault address" },
	{ "job-timestamp", "hwr", t_job_timestamp, T_NOT_ALL, "job timestamps (driver 1.2): page edges, unwritable memory, across a suspend" },
	{ "null-threads", "hwr", t_null_threads, T_NOT_ALL, "threads submitting all-zero jobs on one fd and one context (-t, -n)" },
	{ "rec-replay", "rec", t_rec_replay, T_NEEDS_REC, "replay a recording, compare every observed page" },
	{ "rec-detect", "rec", t_rec_detect, T_NEEDS_REC, "negative controls: corrupted expected pages and dropped jobs must show as bad pages" },
	{ "rec-serial", "rec", t_rec_serial, T_NEEDS_REC, "replay with a wait after every submission" },
	{ "rec-repeat", "rec", t_rec_repeat, T_NEEDS_REC, "replay N times in a row (-n, default 5)" },
	{ "rec-parallel", "rec", t_rec_parallel, T_NEEDS_REC, "N processes replaying at the same time (-t, default 4)" },
	{ "rec-low", "rec", t_rec_low, T_NEEDS_REC, "replay with every context at LOW priority while another replays at NORMAL" },
	{ "rec-split", "rec", t_rec_split, T_NEEDS_REC, "every job of an array submitted alone, chained by syncobjs (no combined kicks)" },
	{ "rec-merge", "rec", t_rec_merge, T_NEEDS_REC, "consecutive submissions merged into one array (combined geometry/fragment kicks)" },
	{ "rec-shrink", "rec", t_rec_shrink, T_NEEDS_REC, "free lists start at the minimum and grow 16 pages at a time (FREELIST_GROW)" },
	{ "rec-vmchurn", "rec", t_rec_vmchurn, T_NEEDS_REC, "a map and unmap in every VM before each submission (MMUCACHE)" },
	{ "rec-trace", "rec", t_rec_trace, T_NEEDS_REC, "firmware trace mask changed before each submission (LOGTYPE_UPDATE)" },
	{ "rec-pm", "rec", t_rec_pm, T_NEEDS_REC, "drain and wait for runtime suspend before every submission (POW)" },
	{ "rec-gap", "rec", t_rec_gap, T_NEEDS_REC | T_NOT_ALL, "every geometry job alone, then the GPU idle past its autosuspend delay before the fragment job (kernel patch 06)" },
	{ "rec-close", "rec", t_rec_close, T_NEEDS_REC, "close the fd right after submission N (-a), then a clean replay" },
	{ "rec-kill", "rec", t_rec_kill, T_NEEDS_REC, "SIGKILL the replaying process after submission N, then a clean replay" },
	{ "rec-destroy", "rec", t_rec_destroy, T_NEEDS_REC, "destroy every context right after submission N, then a clean replay" },
	{ "prio-latency", "rec", t_prio_latency, T_NEEDS_REC | T_NOT_ALL, "mean wait latency alone, HIGH beside a LOW load, LOW beside a HIGH load" },
	{ "rec-mix", "rec", t_rec_mix, T_NOT_ALL, "every recording of --recs DIR replayed at once, each in its own process (-t at most)" },
	{ "rec-scenario", "rec", t_rec_scenario, T_NEEDS_REC | T_NOT_ALL, "-n generated scenarios (seed -S): recombinations, copies at once, interruptions" },
	{ "rec-flood", "rec", t_rec_flood, T_NEEDS_REC, "replays with the recorded waits skipped: full command rings, then a clean replay" },
	{ "rec-churn", "rec", t_rec_churn, T_NEEDS_REC, "contexts, render targets and populated fds created and destroyed beside replays (-t)" },
	{ "rec-sweep", "rec", t_rec_sweep, T_NEEDS_REC | T_NOT_ALL, "interrupt the replay at many submissions (-n points), clean replays between" },
	{ "fuzz-stream", "fuzz", t_fuzz_stream, T_NEEDS_REC | T_NOT_ALL, "mutated replays (register bits, job flags, context state): every job ends, GPU still works" },
};
const size_t ntests = sizeof(tests) / sizeof(tests[0]);

const char *result_name(enum result r)
{
	switch (r) {
	case R_PASS: return "PASS";
	case R_FAIL: return "FAIL";
	case R_TIMEOUT: return "TIMEOUT";
	case R_JOBERR: return "JOBERR";
	case R_SETUP: return "ERROR";
	case R_KERNEL: return "KERNEL";
	case R_SKIP: return "SKIP";
	}
	return "?";
}

static int severity(enum result r)
{
	switch (r) {
	case R_PASS: return 0;
	case R_SKIP: return 1;
	case R_SETUP: return 2;
	case R_FAIL: return 3;
	case R_JOBERR: return 4;
	case R_TIMEOUT: return 5;
	case R_KERNEL: return 6;
	}
	return 7;
}

static enum result result_parse(const char *s)
{
	static const enum result all[] = { R_PASS, R_FAIL, R_TIMEOUT, R_JOBERR, R_SETUP, R_KERNEL, R_SKIP };

	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
		if (strcmp(s, result_name(all[i])) == 0)
			return all[i];
	return R_SETUP;
}

enum result result_worse(enum result a, enum result b)
{
	return severity(a) >= severity(b) ? a : b;
}

void check_fail(struct report *r, const char *file, int line, const char *fmt, ...)
{
	va_list ap;

	r->failures++;
	if (r->failures > 32)
		return;
	fprintf(stderr, "  %s:%d: ", file, line);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	if (r->failures == 32)
		fprintf(stderr, "  (more failures not printed)\n");
}

/* ------------------------------------------------------------ device info */
static void print_device(const struct dev *d)
{
	printf("device   %s\n", d->path);
	printf("gpu      BVNC %u.%u.%u.%u, %u phantom(s)\n",
	       (unsigned)(d->gpu_id >> 48), (unsigned)(d->gpu_id >> 32) & 0xffff,
	       (unsigned)(d->gpu_id >> 16) & 0xffff, (unsigned)d->gpu_id & 0xffff, d->phantoms);
	if (d->has_fw_info)
		printf("firmware %u.%u\n", d->fw_major, d->fw_minor);
	else
		printf("firmware (DRM_PVR_DEV_QUERY_FW_INFO_GET not supported)\n");
	printf("freelist %llu..%llu pages\n", (unsigned long long)d->rt.free_list_min_pages,
	       (unsigned long long)d->rt.free_list_max_pages);
	printf("common store: alloc %u, partition %u, max coeffs %u, cdm local mem %u (dwords)\n",
	       d->rt.common_store_alloc_region_size, d->rt.common_store_partition_space_size,
	       d->rt.max_coeffs, d->rt.cdm_max_local_mem_size_regs);
	static const char *const hn[] = { "general", "pds", "usc", "rgnhdr", "vis_test", "transfer_frag" };

	for (uint32_t h = 0; h < d->nheaps; h++)
		printf("heap %-13s base 0x%010llx size 0x%010llx page %u\n",
		       h < 6 ? hn[h] : "?", (unsigned long long)d->heaps[h].base,
		       (unsigned long long)d->heaps[h].size, 1u << d->heaps[h].page_size_log2);
	static const char *const sn[] = { "eot", "fence", "vdm_sync", "yuv_csc" };

	for (uint32_t i = 0; i < d->nsda; i++)
		if (d->sda[i].size)
			printf("area %-13s heap %u offset 0x%llx size %u\n",
			       d->sda[i].area_usage < 4 ? sn[d->sda[i].area_usage] : "?",
			       d->sda[i].location_heap_id, (unsigned long long)d->sda[i].offset,
			       d->sda[i].size);
	printf("quirks  ");
	for (uint32_t i = 0; i < d->nquirks; i++)
		printf(" %u%s", d->quirks[i], i < d->musthave ? "*" : "");
	printf("   (* must have)\nenhancements");
	for (uint32_t i = 0; i < d->nenh; i++)
		printf(" %u", d->enh[i]);
	printf("\n");
	char buf[256];

	if (dev_power_read(d->path, "runtime_status", buf, sizeof(buf)) == 0)
		printf("runtime  %s, autosuspend %u ms\n", buf, autosuspend_delay_ms(d->path));
	if (fw_debugfs_dir(buf, sizeof(buf)) == 0)
		printf("debugfs  %s\n", buf);
}

/* ------------------------------------------------------------ baseline */
struct base_entry {
	char name[64];
	enum result res;
};

static struct base_entry *base;
static size_t nbase;

static int baseline_load(const char *path)
{
	FILE *f = fopen(path, "re");
	char line[256], name[64], res[32];

	if (!f)
		return -errno;
	while (fgets(line, sizeof(line), f)) {
		if (line[0] == '#' || sscanf(line, "%63s %31s", name, res) != 2)
			continue;
		base = realloc(base, (nbase + 1) * sizeof(*base));
		snprintf(base[nbase].name, sizeof(base[nbase].name), "%s", name);
		base[nbase].res = result_parse(res);
		nbase++;
	}
	fclose(f);
	return 0;
}

static const struct base_entry *baseline_find(const char *name)
{
	for (size_t i = 0; i < nbase; i++)
		if (strcmp(base[i].name, name) == 0)
			return &base[i];
	return nullptr;
}

/* ------------------------------------------------------------ runner */
static void save_artifacts(const struct opts *o, const struct test *t, unsigned it,
			   const struct report *r, enum result res)
{
	char dir[PATH_MAX - 64], p[PATH_MAX];
	const bool clean = o->fw == FW_CLEAN;

	snprintf(dir, sizeof(dir), "%s/%s-%u%s", o->artifacts, t->name, it, clean ? "" : "-proprietary");
	mkdir(o->artifacts, 0755);
	if (mkdir(dir, 0755) && errno != EEXIST)
		return;
	snprintf(p, sizeof(p), "%s/result.txt", dir);
	FILE *f = fopen(p, "we");

	if (f) {
		fw_result_header(f);
		fprintf(f, "%s %s\nchecks %llu failures %llu\n%s\n", t->name, result_name(res),
			(unsigned long long)r->checks, (unsigned long long)r->failures, r->detail);
		fclose(f);
	}
	snprintf(p, sizeof(p), "%s/kmsg.txt", dir);
	if ((f = fopen(p, "we"))) {
		fputs(kmsg_text(), f);
		fclose(f);
	}
	/*
	 * The firmware trace is the firmware's own output: only the clean-room
	 * firmware's is kept. The proprietary one's must not leave the board.
	 */
	if (clean) {
		snprintf(p, sizeof(p), "%s/fw_trace_0.txt", dir);
		fw_trace_copy(p);
	} else {
		snprintf(p, sizeof(p), "%s/PROPRIETARY-FIRMWARE.txt", dir);
		if ((f = fopen(p, "we"))) {
			fw_result_header(f);
			fputs("# The firmware trace was not saved.\n", f);
			fclose(f);
		}
	}
}

static enum result run_one(const struct test *t, const struct opts *o, unsigned iteration,
			   enum result *worst)
{
	struct report r = { 0 };
	struct dev d;
	bool kmsg = !o->no_kmsg && kmsg_mark();
	uint64_t t0 = now_ns();
	enum result res;
	char trace_old[32] = "";

	/* the test about to run, for tools/board-run.sh to find after a hang */
	if (getenv("LFWT_PROGRESS")) {
		fprintf(stderr, "  >> start %s\n", t->name);
		fflush(stderr);
	}

	/*
	 * --artifacts saves the firmware trace of a failed test: trace while it
	 * runs (clean-room firmware only; the proprietary trace is never saved).
	 */
	if (o->artifacts && fw_identify(nullptr, 0) == FW_CLEAN) {
		const char *m = getenv("LFWT_TRACE_MASK");

		if (fw_trace_mask_set(m ? strtoul(m, nullptr, 0) : 0x80007ffeul, trace_old,
				      sizeof(trace_old)))
			trace_old[0] = 0;
	}

	if ((t->flags & T_NEEDS_REC) && !o->rec) {
		res = R_SKIP;
		snprintf(r.detail, sizeof(r.detail), "needs --rec FILE");
	} else if ((res = dev_open(&d, o->dev)) == R_PASS) {
		if (o->fault)
			fault_task(true);
		res = t->fn(&d, o, &r);
		if (o->fault)
			fault_task(false);
		dev_close(&d);
	}
	if (res == R_PASS && r.failures)
		res = R_FAIL;
	if (res == R_PASS || res == R_FAIL)
		res = result_worse(res, r.worst);
	/* under fault injection ioctls are meant to fail: only the kernel log counts */
	if (o->fault && (res == R_FAIL || res == R_SETUP || res == R_JOBERR)) {
		size_t l = strlen(r.detail);

		snprintf(r.detail + l, sizeof(r.detail) - l, "%s%llu checks failed under fault injection",
			 l ? "; " : "", (unsigned long long)r.failures);
		res = R_PASS;
	}
	double ms = (double)(now_ns() - t0) / 1e6;
	char ks[64] = "";

	if (kmsg) {
		enum result k = kmsg_scan(o->verbose, ks, sizeof(ks));

		res = result_worse(res, k);
	}
	if (o->artifacts && res != R_PASS && res != R_SKIP)
		save_artifacts(o, t, iteration, &r, res);
	fw_trace_mask_restore(trace_old);
	if (o->json) {
		printf("{\"test\":\"%s\",\"firmware\":\"%s\",\"iteration\":%u,\"result\":\"%s\","
		       "\"code\":%d,\"ms\":%.1f,"
		       "\"checks\":%llu,\"failures\":%llu,\"kmsg\":\"%s\",\"detail\":\"",
		       t->name, o->fw == FW_CLEAN ? "clean" : "proprietary", iteration, result_name(res),
		       (int)res, ms,
		       (unsigned long long)r.checks, (unsigned long long)r.failures, ks);
		for (const char *p = r.detail; *p; p++)
			if (*p == '"' || *p == '\\')
				printf("\\%c", *p);
			else
				putchar(*p);
		printf("\"}\n");
	} else if (o->verbose >= 0 || res != R_PASS) {
		printf("%-7s %-14s %9.1f ms  %llu checks%s%s\n", result_name(res), t->name, ms,
		       (unsigned long long)r.checks, r.detail[0] ? "  " : "", r.detail);
		if (r.failures)
			printf("        %llu of %llu checks failed\n",
			       (unsigned long long)r.failures, (unsigned long long)r.checks);
		if (ks[0])
			printf("        %s\n", ks);
	}
	enum result counted = res;

	if (nbase) {
		const struct base_entry *b = baseline_find(t->name);

		if (!b)
			printf("BASE    %-14s not in the baseline (%s)\n", t->name, result_name(res));
		else if (severity(res) > severity(b->res))
			printf("BASE    %-14s worse: %s, baseline %s\n", t->name, result_name(res),
			       result_name(b->res));
		else if (severity(res) < severity(b->res))
			printf("BASE    %-14s better: %s, baseline %s\n", t->name, result_name(res),
			       result_name(b->res));
		/* only a test that got worse fails the run */
		if (b && severity(res) <= severity(b->res))
			counted = R_PASS;
	}
	fflush(stdout);
	*worst = result_worse(*worst, counted);
	return counted;
}

static bool select_test(const struct test *t, const char *arg)
{
	if (strcmp(arg, "all") == 0)
		return !(t->flags & T_NOT_ALL);
	if (strncmp(arg, "group:", 6) == 0)
		return strcmp(t->group, arg + 6) == 0;
	return strcmp(t->name, arg) == 0;
}

static void usage(FILE *f)
{
	fprintf(f,
"linuxfwtest " VERSION ": exercise the powervr kernel driver and GPU firmware through the DRM UAPI\n"
"\n"
"usage: linuxfwtest [options] <test|group:NAME>... | all | list | info\n"
"       linuxfwtest record [-o FILE] -- COMMAND [ARGS...]\n"
"       linuxfwtest replay [options] FILE\n"
"       linuxfwtest learn [-n RUNS] FILE          write FILE.mask (volatile pages)\n"
"       linuxfwtest diff [-v] A B                 compare two replay --save files\n"
"       linuxfwtest timediff [-v] [-p PCT] A B    compare two replay --timing files\n"
"       linuxfwtest suite [options] DIR           replay every DIR/*.lfwt (--learn N: masks)\n"
"       linuxfwtest recinfo FILE\n"
"\n"
"  all runs groups uapi, life and pm, and rec when --rec is given\n"
"  groups: uapi stream life pm device stress hwr rec fuzz fwcmd\n"
"  stream, hwr and fuzz-stream send malformed command streams: on a kernel without\n"
"  patch/linux/0001 each one double-frees (slab corruption, oops or hang)\n"
"  device unbinds the driver or reloads the module\n"
"\n"
"  -d, --device PATH      render node (default: first powervr node)\n"
"  -R, --rec FILE         recording for the rec-* tests (FILE.mask is used when present)\n"
"      --recs DIR         directory of recordings for rec-mix\n"
"  -T, --timeout SEC      per-wait timeout (default 30)\n"
"  -r, --repeat N         run each test N times\n"
"  -n, --iters N          iterations / rounds / seconds of the loop tests\n"
"  -t, --threads N        threads or processes for race / parallel tests\n"
"  -a, --abort-at N       rec-close/kill/destroy: abort after submission N (default: middle)\n"
"  -S, --seed N           seed of fuzz-uapi, soak and fuzz-stream\n"
"  -B, --baseline FILE    \"<test> <RESULT>\" lines: fail only when a test is worse\n"
"      --artifacts DIR    keep the kernel log and firmware trace of each failed test\n"
"      --fault slab|page|both  kernel fault injection for the test process\n"
"      --fault-prob P     percent (default 10); --fault-times N (default unlimited)\n"
"  -k, --keep-going       run the remaining tests after a failure\n"
"  -j, --json             one JSON line per test\n"
"      --no-kmsg          do not scan /dev/kmsg for kernel warnings\n"
"  -v / -vv / -vvv        verbose; -vv prints every checked call before it runs\n"
"  -q, --quiet / -V, --version / -h, --help\n"
"\n"
"replay options:\n"
"      --serialize        wait for each submission before the next record\n"
"      --priority P       low|normal|high: override every context's priority\n"
"      --abort MODE       close|kill|destroy after --abort-at submissions\n"
"      --no-compare       do not compare the observed buffer contents\n"
"      --split / --merge  submit job by job / merge consecutive submissions\n"
"      --shrink-freelists free lists start at the minimum and grow in small steps\n"
"      --vm-churn         map and unmap a scratch BO in every VM before each submission\n"
"      --trace-toggle     change the firmware trace mask before each submission\n"
"      --pm-pause N       drain and wait for runtime suspend before every Nth submission\n"
"      --gap MS           submit job by job, idle for MS after every geometry job\n"
"      --mutate SEED      mutate (with --mutate-regs/--mutate-flags/--mutate-ctx)\n"
"      --mutate-rate P    percent of jobs or contexts mutated (default 10)\n"
"      --mutate-only N    only submission N\n"
"      --corrupt-expect N compare every Nth page against a copy with one flipped byte\n"
"      --drop-job N       leave out the Nth compute or transfer job (signals done by the CPU)\n"
"      --mask FILE        ignore these pages (default: FILE.mask next to the recording)\n"
"      --save FILE        write a hash per compared page, for `diff`\n"
"      --timing FILE      write the latency of each recorded wait and the reset count, for `timediff`\n"
"      --no-wait          skip the recorded waits (submissions pile up; implies --no-compare)\n"
"      --learn N          replay N times and write the mask instead\n"
"\n"
"exit codes: 0 pass, 1 fail, 2 timeout, 3 job error, 4 setup, 5 kernel warning, 77 all skipped\n");
}

static int cmd_record(int argc, char **argv)
{
	const char *out = "linuxfwtest.lfwt";
	int i = 1;

	for (; i < argc; i++) {
		if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
			out = argv[++i];
		} else if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		} else {
			break;
		}
	}
	if (i >= argc) {
		usage(stderr);
		return R_SETUP;
	}
	/* liblfwt-rec.so lives next to the executable */
	char exe[PATH_MAX], lib[PATH_MAX + 32];
	ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);

	if (n <= 0) {
		perror("readlink /proc/self/exe");
		return R_SETUP;
	}
	exe[n] = 0;
	char *slash = strrchr(exe, '/');

	if (slash)
		*slash = 0;
	snprintf(lib, sizeof(lib), "%s/liblfwt-rec.so", exe);
	if (access(lib, R_OK) != 0) {
		fprintf(stderr, "linuxfwtest: %s: %s\n", lib, strerror(errno));
		return R_SETUP;
	}
	const char *old = getenv("LD_PRELOAD");
	char *pre = nullptr;

	if (old && *old) {
		if (asprintf(&pre, "%s:%s", lib, old) < 0)
			return R_SETUP;
	} else {
		pre = strdup(lib);
	}
	setenv("LD_PRELOAD", pre, 1);
	setenv("LFWT_REC", out, 1);
	execvp(argv[i], argv + i);
	fprintf(stderr, "linuxfwtest: %s: %s\n", argv[i], strerror(errno));
	return R_SETUP;
}

static void print_replay(const char *name, enum result res, const struct replay_stats *st)
{
	static bool warned;

	if (!warned && fw_identify(nullptr, 0) != FW_CLEAN) {
		printf("== firmware: %s -- results for test-tooling development only\n",
		       fw_kind_name(fw_identify(nullptr, 0)));
		warned = true;
	}
	printf("%-7s %s  %llu records, %llu submits (%llu jobs), %llu waits, %llu/%llu pages bad",
	       result_name(res), name, (unsigned long long)st->records,
	       (unsigned long long)st->submits, (unsigned long long)st->jobs,
	       (unsigned long long)st->waits, (unsigned long long)st->bad_pages,
	       (unsigned long long)st->compared_pages);
	if (st->masked_pages)
		printf(" (%llu masked)", (unsigned long long)st->masked_pages);
	printf(", %llu ioctl mismatches, %llu job errors, %llu timeouts",
	       (unsigned long long)st->ioctl_mismatch, (unsigned long long)st->job_errors,
	       (unsigned long long)st->timeouts);
	if (st->mutations)
		printf(", %llu mutations", (unsigned long long)st->mutations);
	if (st->pm_waits || st->pm_missed)
		printf(", %llu suspends (%llu missed)", (unsigned long long)st->pm_waits,
		       (unsigned long long)st->pm_missed);
	if (st->gaps)
		printf(", GPU off in %llu of %llu pauses after a geometry", (unsigned long long)st->gaps_off,
		       (unsigned long long)st->gaps);
	if (st->ts_jobs)
		printf(", %llu timestamps (%llu not requested: driver < 1.2)", (unsigned long long)st->ts_jobs,
		       (unsigned long long)st->ts_dropped);
	if (st->compared_pages)
		printf(", %llu pages all zero", (unsigned long long)st->zero_pages);
	if (st->corrupted_pages)
		printf(", %llu corrupted", (unsigned long long)st->corrupted_pages);
	if (st->skipped_waits)
		printf(", %llu waits skipped", (unsigned long long)st->skipped_waits);
	if (st->resets)
		printf(", %llu context resets", (unsigned long long)st->resets);
	if (st->dropped_jobs)
		printf(", %llu of %llu compute/transfer jobs dropped", (unsigned long long)st->dropped_jobs,
		       (unsigned long long)st->droppable_jobs);
	printf("\n");
}

static int name_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Replay (or learn) every .lfwt file of DIR. */
static enum result cmd_suite(const struct opts *o, const struct replay_opts *base_ro, const char *dir,
			     uint32_t learn)
{
	DIR *dp = opendir(dir);
	char **names = nullptr;
	size_t n = 0;

	if (!dp) {
		fprintf(stderr, "linuxfwtest: %s: %s\n", dir, strerror(errno));
		return R_SETUP;
	}
	for (struct dirent *e; (e = readdir(dp));) {
		size_t l = strlen(e->d_name);

		if (l > 5 && strcmp(e->d_name + l - 5, ".lfwt") == 0) {
			names = realloc(names, (n + 1) * sizeof(*names));
			names[n++] = strdup(e->d_name);
		}
	}
	closedir(dp);
	if (n)
		qsort(names, n, sizeof(*names), name_cmp);
	enum result worst = R_PASS;
	unsigned pass = 0;

	for (size_t i = 0; i < n; i++) {
		char path[PATH_MAX - 16], mask[PATH_MAX];

		snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
		struct replay_opts ro = *base_ro;
		struct replay_stats st = { 0 };
		bool kmsg = !o->no_kmsg && kmsg_mark();
		enum result res;

		if (learn) {
			snprintf(mask, sizeof(mask), "%s.mask", path);
			res = replay_learn(o->dev, path, learn, &ro, mask);
		} else {
			if (!ro.mask)
				ro.mask = replay_default_mask(path);
			res = replay_file(o->dev, path, &ro, &st);
		}
		if (kmsg)
			res = result_worse(res, kmsg_scan(o->verbose, nullptr, 0));
		if (!learn)
			print_replay(names[i], res, &st);
		pass += res == R_PASS;
		worst = result_worse(worst, res);
		free(names[i]);
		if (res != R_PASS && !o->keep_going && !learn) {
			for (size_t k = i + 1; k < n; k++)
				free(names[k]);
			break;
		}
	}
	printf("== suite %s: %u of %zu recordings pass\n", dir, pass, n);
	free(names);
	return worst;
}

int main(int argc, char **argv)
{
	struct opts o = { .timeout_s = 30, .fault_prob = 10 };
	struct replay_opts ro = { .prio_override = INT32_MIN };
	enum { M_TESTS, M_REPLAY, M_LEARN, M_SUITE } mode = M_TESTS;

	if (argc > 1 && strcmp(argv[1], "record") == 0)
		return cmd_record(argc - 1, argv + 1);
	if (argc > 2 && strcmp(argv[1], "recinfo") == 0)
		return replay_info(argv[2]) ? R_SETUP : R_PASS;
	if (argc > 1 && strcmp(argv[1], "diff") == 0) {
		int v = argc > 2 && strcmp(argv[2], "-v") == 0;

		if (argc != 4 + v) {
			usage(stderr);
			return R_SETUP;
		}
		return replay_diff(argv[2 + v], argv[3 + v], v);
	}
	if (argc > 1 && strcmp(argv[1], "timediff") == 0) {
		int v = 0;
		uint32_t pct = 20;
		int i = 2;

		for (; i < argc && argv[i][0] == '-'; i++) {
			if (strcmp(argv[i], "-v") == 0)
				v = 1;
			else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
				pct = (uint32_t)strtoul(argv[++i], nullptr, 0);
		}
		if (argc - i != 2) {
			usage(stderr);
			return R_SETUP;
		}
		return replay_timediff(argv[i], argv[i + 1], pct, v);
	}
	if (argc > 1 && (strcmp(argv[1], "replay") == 0 || strcmp(argv[1], "learn") == 0 ||
			 strcmp(argv[1], "suite") == 0)) {
		mode = argv[1][0] == 'r' ? M_REPLAY : argv[1][0] == 'l' ? M_LEARN : M_SUITE;
		argc--;
		argv++;
	}

	enum {
		O_NOKMSG = 256, O_SERIAL, O_PRIO, O_ABORT, O_NOCMP, O_SPLIT, O_MERGE, O_SHRINK, O_CHURN,
		O_TRACE, O_PMPAUSE, O_GAP, O_MUT, O_MUTRATE, O_MUTONLY, O_CORRUPT, O_DROP, O_MUTREGS, O_MUTFLAGS, O_MUTCTX,
		O_MASK, O_SAVE, O_RECS, O_TIMING, O_NOWAIT, O_ARTIF, O_FAULT, O_FAULTP, O_FAULTT, O_LEARN,
	};
	static const struct option lo[] = {
		{ "device", required_argument, 0, 'd' },
		{ "rec", required_argument, 0, 'R' },
		{ "timeout", required_argument, 0, 'T' },
		{ "repeat", required_argument, 0, 'r' },
		{ "iters", required_argument, 0, 'n' },
		{ "threads", required_argument, 0, 't' },
		{ "abort-at", required_argument, 0, 'a' },
		{ "seed", required_argument, 0, 'S' },
		{ "baseline", required_argument, 0, 'B' },
		{ "keep-going", no_argument, 0, 'k' },
		{ "json", no_argument, 0, 'j' },
		{ "verbose", no_argument, 0, 'v' },
		{ "quiet", no_argument, 0, 'q' },
		{ "version", no_argument, 0, 'V' },
		{ "help", no_argument, 0, 'h' },
		{ "no-kmsg", no_argument, 0, O_NOKMSG },
		{ "serialize", no_argument, 0, O_SERIAL },
		{ "priority", required_argument, 0, O_PRIO },
		{ "abort", required_argument, 0, O_ABORT },
		{ "no-compare", no_argument, 0, O_NOCMP },
		{ "split", no_argument, 0, O_SPLIT },
		{ "merge", no_argument, 0, O_MERGE },
		{ "shrink-freelists", no_argument, 0, O_SHRINK },
		{ "vm-churn", no_argument, 0, O_CHURN },
		{ "trace-toggle", no_argument, 0, O_TRACE },
		{ "pm-pause", required_argument, 0, O_PMPAUSE },
		{ "gap", required_argument, 0, O_GAP },
		{ "mutate", required_argument, 0, O_MUT },
		{ "mutate-rate", required_argument, 0, O_MUTRATE },
		{ "mutate-only", required_argument, 0, O_MUTONLY },
		{ "corrupt-expect", required_argument, 0, O_CORRUPT },
		{ "drop-job", required_argument, 0, O_DROP },
		{ "mutate-regs", no_argument, 0, O_MUTREGS },
		{ "mutate-flags", no_argument, 0, O_MUTFLAGS },
		{ "mutate-ctx", no_argument, 0, O_MUTCTX },
		{ "mask", required_argument, 0, O_MASK },
		{ "save", required_argument, 0, O_SAVE },
		{ "timing", required_argument, 0, O_TIMING },
		{ "recs", required_argument, 0, O_RECS },
		{ "no-wait", no_argument, 0, O_NOWAIT },
		{ "artifacts", required_argument, 0, O_ARTIF },
		{ "fault", required_argument, 0, O_FAULT },
		{ "fault-prob", required_argument, 0, O_FAULTP },
		{ "fault-times", required_argument, 0, O_FAULTT },
		{ "learn", required_argument, 0, O_LEARN },
		{ 0, 0, 0, 0 },
	};
	uint32_t learn_runs = 0;
	int c;

	while ((c = getopt_long(argc, argv, "d:R:T:r:n:t:a:S:B:kjvqVh", lo, nullptr)) != -1) {
		switch (c) {
		case 'd': o.dev = optarg; break;
		case 'R': o.rec = optarg; break;
		case 'T': o.timeout_s = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case 'r': o.repeat = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case 'n': o.iters = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case 't': o.threads = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case 'a': o.abort_at = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case 'S': o.seed = strtoull(optarg, nullptr, 0); break;
		case 'B': o.baseline = optarg; break;
		case 'k': o.keep_going = true; break;
		case 'j': o.json = true; break;
		case 'v': o.verbose++; break;
		case 'q': o.verbose = -1; break;
		case 'V': printf("linuxfwtest " VERSION "\n"); return 0;
		case 'h': usage(stdout); return 0;
		case O_NOKMSG: o.no_kmsg = true; break;
		case O_SERIAL: ro.serialize = true; break;
		case O_NOCMP: ro.no_compare = true; break;
		case O_SPLIT: ro.split = true; break;
		case O_MERGE: ro.merge = true; break;
		case O_SHRINK: ro.shrink_freelists = true; break;
		case O_CHURN: ro.vm_churn = true; break;
		case O_TRACE: ro.trace_toggle = true; break;
		case O_GAP: ro.gap_ms = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_PMPAUSE: ro.pm_pause = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_MUT: ro.mutate_seed = strtoull(optarg, nullptr, 0); break;
		case O_MUTRATE: ro.mutate_rate = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_MUTONLY: ro.mutate_only = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_CORRUPT: ro.corrupt_expect = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_DROP: ro.drop_job = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_MUTREGS: ro.mutate_regs = true; break;
		case O_MUTFLAGS: ro.mutate_flags = true; break;
		case O_MUTCTX: ro.mutate_ctx = true; break;
		case O_MASK: ro.mask = optarg; break;
		case O_SAVE: ro.save = optarg; break;
		case O_TIMING: ro.timing = optarg; break;
		case O_RECS: o.recs = optarg; break;
		case O_NOWAIT: ro.no_wait = ro.no_compare = true; break;
		case O_ARTIF: o.artifacts = optarg; break;
		case O_LEARN: learn_runs = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_FAULT:
			o.fault = strcmp(optarg, "slab") == 0 ? 1 : strcmp(optarg, "page") == 0 ? 2 :
				  strcmp(optarg, "both") == 0 ? 3 : 0;
			if (!o.fault) {
				fprintf(stderr, "bad fault type %s\n", optarg);
				return R_SETUP;
			}
			break;
		case O_FAULTP: o.fault_prob = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_FAULTT: o.fault_times = (uint32_t)strtoul(optarg, nullptr, 0); break;
		case O_PRIO:
			if (strcmp(optarg, "low") == 0)
				ro.prio_override = DRM_PVR_CTX_PRIORITY_LOW;
			else if (strcmp(optarg, "normal") == 0)
				ro.prio_override = DRM_PVR_CTX_PRIORITY_NORMAL;
			else if (strcmp(optarg, "high") == 0)
				ro.prio_override = DRM_PVR_CTX_PRIORITY_HIGH;
			else {
				fprintf(stderr, "bad priority %s\n", optarg);
				return R_SETUP;
			}
			break;
		case O_ABORT:
			if (strcmp(optarg, "close") == 0)
				ro.abort_mode = ABORT_CLOSE;
			else if (strcmp(optarg, "kill") == 0)
				ro.abort_mode = ABORT_KILL;
			else if (strcmp(optarg, "destroy") == 0)
				ro.abort_mode = ABORT_DESTROY;
			else {
				fprintf(stderr, "bad abort mode %s\n", optarg);
				return R_SETUP;
			}
			break;
		default: usage(stderr); return R_SETUP;
		}
	}
	o.fw = fw_identify(nullptr, 0);
	lfwt_trace = o.verbose >= 2 ? o.verbose - 1 : 0;
	setvbuf(stdout, nullptr, _IOLBF, 0);
	ro.timeout_s = o.timeout_s;
	ro.verbose = o.verbose;
	ro.abort_at = o.abort_at;
	if (ro.mutate_seed && !ro.mutate_regs && !ro.mutate_flags && !ro.mutate_ctx)
		ro.mutate_regs = true;

	if (mode != M_TESTS) {
		if (optind != argc - 1) {
			usage(stderr);
			return R_SETUP;
		}
		const char *arg = argv[optind];

		if (mode == M_SUITE)
			return cmd_suite(&o, &ro, arg, learn_runs);
		if (mode == M_LEARN || learn_runs) {
			char mask[PATH_MAX];

			snprintf(mask, sizeof(mask), "%s.mask", arg);
			return replay_learn(o.dev, arg, OPT(learn_runs ? learn_runs : o.iters, 5u), &ro,
					    ro.mask ? ro.mask : mask);
		}
		struct replay_stats st = { 0 };

		if (ro.abort_mode != ABORT_NONE && !ro.abort_at) {
			uint32_t n = 0;

			if (replay_count_submits(arg, &n) == 0)
				ro.abort_at = n / 2 ? n / 2 : 1;
		}
		if (!ro.mask)
			ro.mask = replay_default_mask(arg);
		bool kmsg = !o.no_kmsg && kmsg_mark();
		enum result res = replay_file(o.dev, arg, &ro, &st);

		if (kmsg)
			res = result_worse(res, kmsg_scan(o.verbose, nullptr, 0));
		print_replay("replay", res, &st);
		return res;
	}

	if (optind >= argc) {
		usage(stderr);
		return R_SETUP;
	}
	if (strcmp(argv[optind], "list") == 0) {
		for (size_t i = 0; i < ntests; i++)
			printf("%-14s %-6s %s%s%s\n", tests[i].name, tests[i].group, tests[i].what,
			       tests[i].flags & T_NOT_ALL ? " [not in all]" : "",
			       tests[i].flags & T_NEEDS_REC ? " [needs --rec]" : "");
		return 0;
	}
	if (strcmp(argv[optind], "info") == 0) {
		struct dev d;
		enum result r = dev_open(&d, o.dev);

		if (r != R_PASS)
			return r;
		print_device(&d);
		for (uint32_t t = 0; t < 2; t++) {
			int e = ctx_probe_static_len(&d, t);

			printf("static %s context state: %s%u bytes\n", t ? "compute" : "render",
			       e ? errname(e) : "", e ? 0 : d.static_len[t]);
		}
		dev_close(&d);
		return 0;
	}
	if (o.baseline && baseline_load(o.baseline)) {
		fprintf(stderr, "linuxfwtest: cannot read baseline %s\n", o.baseline);
		return R_SETUP;
	}

	/* the selection, in registry order, each test once */
	bool sel[sizeof(tests) / sizeof(tests[0])] = { 0 };
	bool any = false;

	for (int a = optind; a < argc; a++) {
		bool matched = false;

		for (size_t i = 0; i < ntests; i++)
			if (select_test(&tests[i], argv[a])) {
				sel[i] = true;
				matched = any = true;
			}
		if (!matched) {
			fprintf(stderr, "linuxfwtest: unknown test or group '%s' (try 'list')\n", argv[a]);
			return R_SETUP;
		}
	}
	if (!any)
		return R_SETUP;
	if (o.fault) {
		int e = fault_setup(o.fault, o.fault_prob, o.fault_times);

		if (e) {
			fprintf(stderr, "linuxfwtest: fault injection: %s (CONFIG_FAULT_INJECTION_DEBUG_FS, "
				"CONFIG_FAILSLAB / CONFIG_FAIL_PAGE_ALLOC, root)\n", errname(e));
			return R_SETUP;
		}
	}

	if (o.verbose >= 0 && !o.json) {
		struct dev d;

		if (dev_open(&d, o.dev) == R_PASS) {
			printf("== %s, BVNC %u.%u.%u.%u", d.path, (unsigned)(d.gpu_id >> 48),
			       (unsigned)(d.gpu_id >> 32) & 0xffff, (unsigned)(d.gpu_id >> 16) & 0xffff,
			       (unsigned)d.gpu_id & 0xffff);
			if (d.has_fw_info)
				printf(", firmware %u.%u", d.fw_major, d.fw_minor);
			if (o.fault)
				printf(", fault injection %u%%", o.fault_prob);
			printf("\n== firmware: %s\n", fw_kind_name(o.fw));
			if (o.fw != FW_CLEAN)
				printf("== PROPRIETARY FIRMWARE: results are for test-tooling development only;\n"
				       "== do not commit, document or pass them to the clean-room team\n");
			dev_close(&d);
		}
	}

	enum result worst = R_PASS;
	unsigned counts[8] = { 0 }, total = 0, skipped = 0;
	bool stop = false;

	/* $LFWT_ONLY: of the selected tests, run only this one (tools/board-run.sh after a hang) */
	const char *only = getenv("LFWT_ONLY");

	for (size_t i = 0; i < ntests && !stop; i++) {
		if (!sel[i] || (only && strcmp(only, tests[i].name) != 0))
			continue;
		for (unsigned it = 0; it < OPT(o.repeat, 1u) && !stop; it++) {
			enum result r = run_one(&tests[i], &o, it, &worst);

			counts[severity(r)]++;
			total++;
			if (r == R_SKIP)
				skipped++;
			if (r != R_PASS && r != R_SKIP && !o.keep_going)
				stop = true;
		}
	}
	if (o.fault)
		fault_teardown();
	if (!o.json && o.verbose >= 0)
		printf("== %u pass, %u fail, %u timeout, %u job error, %u kernel, %u error, %u skip\n",
		       counts[0], counts[3], counts[5], counts[4], counts[6], counts[2], counts[1]);
	if (total && skipped == total)
		return R_SKIP;
	return worst == R_SKIP ? R_PASS : worst;
}
