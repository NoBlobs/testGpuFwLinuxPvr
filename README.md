<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Thalles Campagnani -->

# testGpuFwLinuxPvr

Exercises the GPU firmware and mainline `powervr` kernel driver through the DRM
UAPI directly, without Mesa. It complements [testGpuFwVulkan](https://github.com/NoBlobs/testGpuFwVulkan),
which drives the same firmware through Vulkan.

testGpuFwVulkan checks rendering, but a failure there can come from Mesa, the kernel or the
firmware. testGpuFwLinuxPvr removes Mesa from the path and covers what Mesa never sends:
- invalid arguments;
- objects destroyed in an unusual order;
- fds closed and processes killed while jobs run;
- several threads creating and destroying firmware contexts at once;
- jobs that fault the GPU on purpose.

It can also record the ioctls of any program (vkfwtest, for example) and replay them,
alone or with the lifecycle disruptions above, comparing the GPU output page by page
with what the recording saw.

## Build

Requirements: GCC with C23 (`-std=gnu23`, GCC ≥ 14) and the kernel's DRM headers
(`<drm/drm.h>`). The powervr UAPI header is vendored in `src/third_party/pvr_drm.h`.
There are no other dependencies.

```
make                                                 # build/testGpuFwLinuxPvr, build/liblfwt-rec.so
make CC=riscv64-linux-gnu-gcc BUILD=build-riscv64    # cross
```

Keep `liblfwt-rec.so` next to `testGpuFwLinuxPvr`: `record` loads it from there.

## Usage

```
testGpuFwLinuxPvr [options] <test|group:NAME>... | all | list | info
testGpuFwLinuxPvr record [-o FILE] -- COMMAND [ARGS...]
testGpuFwLinuxPvr replay [options] FILE
testGpuFwLinuxPvr learn [-n RUNS] FILE        # writes FILE.mask
testGpuFwLinuxPvr diff [-v] A B               # two replay --save files
testGpuFwLinuxPvr timediff [-v] [-p PCT] A B  # two replay --timing files
testGpuFwLinuxPvr suite [options] DIR         # every DIR/*.lfwt (--learn N: their masks)
testGpuFwLinuxPvr recinfo FILE
```

| Option | Meaning |
|---|---|
| `-d, --device PATH` | render node (default: the first `powervr` one) |
| `-R, --rec FILE` | recording for the `rec-*` tests; `FILE.mask` is used when present |
| `--recs DIR` | directory of recordings for `rec-mix` (each `X.lfwt` with its `X.lfwt.mask`) |
| `-T, --timeout SEC` | per-wait timeout (default 30) |
| `-r, --repeat N` | run each test N times |
| `-n, --iters N` | iterations, rounds or seconds of the loop tests |
| `-t, --threads N` | threads or processes for race and parallel tests |
| `-a, --abort-at N` | `rec-close` / `rec-kill` / `rec-destroy`: interrupt after submission N (default: the middle) |
| `-S, --seed N` | seed of `fuzz-uapi`, `soak` and `fuzz-stream` (printed in every result) |
| `-B, --baseline FILE` | `<test> <RESULT>` lines: the exit code fails only when a test is worse; `BASE` lines show the changes |
| `--artifacts DIR` | for each test that does not pass, `DIR/<test>-<n>/` gets `result.txt`, `kmsg.txt` and `fw_trace_0.txt`. On the clean-room firmware, the firmware trace is on while each test runs (mask `0x80007ffe`, or `$LFWT_TRACE_MASK`), then restored. The trace ring holds about 2000 lines, so it keeps only the end of a long test |
| `--fault slab\|page\|both` | kernel fault injection for the test process (`--fault-prob P`, `--fault-times N`) |
| `-k, --keep-going` | run the remaining tests after a failure |
| `-j, --json` | one JSON line per test |
| `--no-kmsg` | do not scan `/dev/kmsg` |
| `-v` / `-vv` / `-vvv` | verbose; `-vv` prints every checked call before it runs, `-vvv` also every stream probe (to find where a hang starts) |

Replay options (also for `suite` and `learn`):

| Option | Meaning |
|---|---|
| `--serialize` | wait for each submission before the next record |
| `--priority low\|normal\|high` | override every context's priority |
| `--abort close\|kill\|destroy` | interrupt after `--abort-at` submissions |
| `--no-compare` | do not compare buffer contents |
| `--split` | every job of an array submitted alone, chained by syncobjs: no combined geometry/fragment kick |
| `--merge` | consecutive submissions on one fd merged into one array |
| `--shrink-freelists` | free lists start at the minimum and grow 16 pages at a time: `FREELIST_GROW` round trips |
| `--vm-churn` | map and unmap a scratch BO in every VM before each submission: MMU cache flushes between jobs |
| `--trace-toggle` | change the firmware trace mask before each submission: `LOGTYPE_UPDATE` |
| `--pm-pause N` | before every Nth submission, wait for every job and for runtime suspend: power off/on between jobs |
| `--gap MS` | `--split`, and after every geometry job wait for it and leave the GPU idle for MS: the kernel may power it off between a geometry job and its fragment job |
| `--mutate SEED` | with `--mutate-regs` (one bit of one register word), `--mutate-flags` (valid job flags), `--mutate-ctx` (static context state); `--mutate-rate P` percent (default 10), `--mutate-only N` one submission. Every mutation is printed with its record, submission and word |
| `--corrupt-expect N` | negative control: every Nth page is compared against a copy of the recorded page with one byte flipped; each must be reported |
| `--drop-job N` | negative control: the Nth compute or transfer job is left out and its syncobjs are signalled by the CPU; the output it did not write must be reported |
| `--mask FILE` | pages to ignore (default: `FILE.mask` next to the recording) |
| `--save FILE` | a hash per compared page, for `diff` |
| `--timing FILE` | the latency of every recorded wait (from the last submission before it to the end of the wait), the total time and the number of firmware context resets in the kernel log, for `timediff` |
| `--no-wait` | skip the recorded waits: every submission is queued at once and the command rings fill up. Implies `--no-compare` |
| `--learn N` | replay N times and write the mask instead |

Run it as root to scan the kernel log, write sysfs and debugfs, and create
HIGH-priority contexts. Every test opens its own fd. Before each test, testGpuFwLinuxPvr marks
the end of `/dev/kmsg`. After the test, it reads the new lines. Any of these turns the
result into `KERNEL`:
- a `WARNING:`, `BUG:` or `Oops`;
- a KASAN, lockdep, UBSAN or debugobjects report;
- a hung task or an RCU stall.

**Exit codes:**

| Code | Result | Meaning |
|---|---|---|
| 0 | `PASS` | |
| 1 | `FAIL` | an ioctl returned another result than expected, or a value is wrong |
| 2 | `TIMEOUT` | a job did not finish in time |
| 3 | `JOBERR` | a job finished with a fence error |
| 4 | `ERROR` | setup error or bad option |
| 5 | `KERNEL` | the kernel log shows a warning, BUG, oops or debug report |
| 77 | `SKIP` | every test skipped |

On a failed check the test prints `file:line: call: got X, expected Y` and continues, so one
run lists every check that did not hold.

### On the board

```bash
BOARD=thalles@192.168.0.110 KH=known_hosts tools/board-run.sh -k all
```

`tools/board-run.sh` does the following:
- builds for riscv64 and copies the binaries to the board;
- streams `dmesg -w` to `out/<date>/dmesg.txt`, so the last kernel lines survive a
  hung board;
- runs the tests and brings back `--artifacts`.

If the board stops answering, the script names the test that was running (the runner
prints `>> start TEST` when `$LFWT_PROGRESS` is set), the last checked call (with `-vv`)
and the last kernel lines. With `BISECT=1` (the default) it then:
1. waits up to `WAIT_BOARD` seconds (default 900) for the board to come back, after a
   power cycle or a watchdog reboot;
2. loads `powervr` (`MODPROBE_ARGS`, default `exp_hw_support=1`);
3. runs the same command again with `-vv --no-kmsg` and `$LFWT_ONLY` set to the hung
   test, so only that test runs and every checked call is printed before it runs.

If it hangs again, the last printed call is the one that hung (`bisect.txt`,
`bisect-dmesg.txt`). If it does not, the hang needs the tests that ran before it.

`tools/kcov.sh` does the same and adds the driver's line coverage.

## Tests

`all` runs groups `uapi`, `life` and `pm`, and `rec` when `--rec` is given.

| Test | Group | What it does |
|---|---|---|
| `query` | uapi | every `DEV_QUERY` type: size negotiation with a null pointer, unknown type, heap info count/stride, heap alignment and overlap, static data areas inside their heaps, input padding |
| `query-size` | uapi | a larger struct (the tail is cleared), a smaller one, bad pointers, a heap array shorter than the heap count |
| `bo` | uapi | `CREATE_BO` sizes and flags (all valid combinations, reserved bits, `PM_FW_PROTECT` with CPU access), mmap of non-CPU BOs, new memory is zero, two mappings agree, 64 MiB BO, 512 BOs, handles are per fd |
| `prime` | uapi | dma-buf export (refused for `PM_FW_PROTECT`), self import gives the same handle, import on another fd shares the memory and maps in its VM, mmap and `DMA_BUF_IOCTL_SYNC` of the dma-buf, the exporter's handle closed first |
| `vm` | uapi | `VM_MAP`/`VM_UNMAP` bounds (address 0, unaligned, outside every heap, across a heap's end, offset/size overflow, flags, padding), exact-size unmap, partial maps, one BO in two VMs, map over a live mapping, GEM close while mapped, one map per heap, 256 mappings, VM destroyed with live mappings |
| `vm-race` | uapi | threads mapping and unmapping disjoint ranges of one VM (shared page table levels) |
| `vm-bind` | uapi | needs `05-vm-bind` of Imagination_Rogue: `VM_BIND` with wrong arguments changes nothing, maps that replace others, unmaps of a part, and 100 binds and 100 jobs in a chain of syncobjs, where each job writes through the mapping that is current |
| `bind-race` | uapi | needs `05-vm-bind` of Imagination_Rogue: threads with `VM_BIND`, `VM_MAP` and `VM_UNMAP` on one VM and on their own, and VMs destroyed with binds queued |
| `ctx` | uapi | `CREATE_CONTEXT` of every type and priority, bad priority/type/flags/VM, static state stream framing (length, padding word, bad pointer, all-ones registers), destroy twice, context outliving its VM, 96 live contexts. Each create and destroy is a firmware context and a firmware cleanup command |
| `freelist` | uapi | `CREATE_FREE_LIST` parameter rules (threshold, initial/max/grow, alignment) and backing object rules (mapped, `PM_FW_PROTECT`, no CPU access, large enough), destroy order |
| `hwrt` | uapi | `CREATE_HWRT_DATASET` with 1–8 samples, bad samples and free lists, local free list below the minimum, free lists destroyed first, datasets left for fd close |
| `bo-map` | uapi | a CPU-mapped BO across `fork()` (the child exits, or is killed, with the mapping alive; its write is seen by the parent), `GEM_CLOSE` while mapped, a 4-page mapping unmapped in the middle, `mremap` of the rest, a new mapping of the same BO |
| `vm-heaps` | uapi | a user BO mapped over every static data area (the UAPI does not say whether that is allowed: the result is recorded, an accepted map must unmap cleanly); the smallest heap mapped from its first free page to its last, nothing mapped past its end, everything unmapped |
| `ctx-callstack` | uapi | `callstack_addr`: render contexts take any address; compute and transfer contexts refuse a non-zero one |
| `rt-limits` | uapi | free lists of `free_list_max_pages`, grow thresholds 0, 100 and 101, a grow step of the whole range or above it, more entries than the BO holds; HWRT datasets with 0, 2048 and `UINT32_MAX` layers, region header size 0 and `UINT32_MAX`, sizes 0, 1, 65536 and `UINT32_MAX`, ISP merge values at both ends, odd sample counts; 16 datasets on one free list pair. Values the UAPI does not bound are only recorded (accepted or refused) |
| `fuzz-uapi` | uapi | 5000 random operations (`-n`) on VMs, BOs, maps, contexts, free lists and datasets, each result checked against a model of the expected state; bogus handles; fd closed with everything alive. The seed is printed (`-S` repeats a run) |
| `ctx-churn` | life | 300 contexts created and destroyed (all types and priorities) |
| `rt-churn` | life | 100 free list + HWRT dataset cycles |
| `fd-close` | life | 30 fds, each with one of every object, closed without destroying anything |
| `fork-exit` | life | 20 child processes that create objects and exit, half killed by SIGKILL |
| `ctx-race` | life | 4 threads creating and destroying contexts at random, one fd each, then all on one fd |
| `pm-idle` | pm | first, one fd per stage (empty, VM, BOs, free lists, HWRT, each context type, CPU-written BO, syncobj) closed: the GPU must suspend after each cleanup. Then objects alive while the GPU runtime-suspends; resumed by using them; an fd closed while suspended (cleanup must resume the GPU) |
| `pm-awake` | pm | `power/control=on` and nothing to do for 3 s: the kernel watchdog sends `HEALTH_CHECK` commands; the firmware must still answer |
| `pm-load` | pm | needs `--rec`: two replays with their waits skipped keep jobs in flight while `power/control` and the autosuspend delay change every 20 ms; a third replay must match |
| `pm-delay` | pm | work (or replays) under autosuspend delays of 0, 1, 10 and 200 ms |
| `submit-inval` | stream | measures the command stream length of every job type, then every `SUBMIT_JOBS` refusal: no stream, bad context, wrong context type, missing or bad HWRT, bad flags, stream framing, extension headers, job array stride and tail |
| `syncobj` | stream | sync ops with bad flags or handle types, binary syncobj with a point, missing syncobj, wait on a syncobj without a fence, short stride |
| `fw-swap` | device | module reloads alternating the firmware directories of `$LFWT_FW_DIRS` (`dirA:dirB`, each with `powervr/<file>`) through `firmware_class.path`; after each, the loaded firmware is identified, contexts must work, and a replay of `--rec` must end (not compared). The default path is restored at the end |
| `fw-stall` | device | needs `$LFWT_FW_STALL_DIR`: a firmware build that stops reading the KCCB. The kernel watchdog must log `FW stalled` and reset within 10 s; the normal firmware is reloaded at the end |
| `sys-suspend` | device | suspend to RAM with `rtcwake -m mem` (`-n` seconds, default 5): with live objects, right after a burst of context cleanups, and during a replay (`--rec`). The objects and the replay must survive |
| `dev-unbind` | device | the driver unbound with live objects (and a replay running when `--rec`); every ioctl on the old fd fails; bound again; health check |
| `dev-reload` | device | `modprobe -r` refused with an fd open, then N reloads (`-n`, default 3), each with a health check |
| `soak` | stress | random mix for `-n` seconds (default 600): contexts, render targets, fd close, runtime suspend, plain and recombined replays |
| `null-cdm` | hwr | a compute job with all-zero registers: it must finish (with a fence error or not), a second one too, then the device must still work |
| `null-tq` | hwr | the same with a transfer job |
| `null-destroy` | hwr | 8 all-zero compute jobs queued, then the context and the fd destroyed at once |
| `deps` | hwr | all-zero compute jobs with dependencies: another context (native wait), another fd and another process (through a `sync_file`), a timeline point before and after it signals, a syncobj created signalled, a chain of `-n` jobs (default 32) on alternating contexts; a future timeline point is refused. Each waiting job must end no earlier than the job it waits for (fence timestamps) |
| `ctx-faulty` | hwr | an all-zero transfer job runs until the firmware or the scheduler (60 s) ends it; a second job on its context must get `EIO` exactly when the driver says that the context is lost (`GET_CONTEXT_STATE`, driver 1.2), or, with an older driver, when a scheduler timeout was logged; other and new contexts keep working |
| `hwr-recon` | hwr | all-zero geometry and fragment jobs on an HWRT dataset with growable free lists: the reset must make the firmware ask for a free list reconstruction (looked for in the clean-room firmware trace); the free lists must still work, and a replay of `--rec` must match. `GPU_RESTART` is not reachable with all-zero jobs |
| `hwr-reset` | hwr | needs [patchs/linux/0001](patchs/linux/): `-n` soft and hard GPU resets forced by the kernel, with live objects and a replay running; everything works afterwards without a module reload (5.6) |
| `stall-kick` | hwr | needs patchs/linux/0001: a command whose doorbell is skipped, so the firmware never sees it. A lone `HEALTH_CHECK` must time out, and whether the watchdog notices is recorded (it only runs while a PM reference is held). Then an all-zero job's kick: the job must end, and the times of the watchdog's `FW stalled` and of the `drm_sched` timeout are given (6.4, 3.4) |
| `fwccb-restart` | hwr | needs patchs/linux/0001: fake FWCCB `REQUEST_GPU_RESTART` (3 times), an unknown type and a bad magic word, as if the firmware had sent them; the kernel must reset or log and ignore, and the device must keep working (4.2) |
| `hwr-pm` | hwr | all-zero compute jobs that wake the GPU from runtime suspend, and that arrive just as the autosuspend delay runs out, under delays 0, 10 and 50 ms (`-n` rounds) |
| `hwr-storm` | hwr | `-n` recoveries in a row (default 100), then two guilty data masters at once: compute with geometry, compute with fragment, geometry with fragment |
| `null-threads` | hwr | `-t` threads (default 4) submitting `-n` all-zero compute jobs each (default 25) on one fd and one context, which all of them replace when it is lost |
| `bind-gate` | hwr | needs `05-vm-bind` of Imagination_Rogue: binds behind a job that hangs are not applied before it ends, and are applied across the reset; another VM does not wait; the VM, the fd and the process can go while binds wait. Not in `all` |
| `geom-hold` | hwr | needs the kernel patch `patchs-bug-fix/06-power-between-geometry-and-fragment` of Imagination_Rogue: after an all-zero geometry job without its fragment job, the GPU must stay on past the autosuspend delay, and be suspended after the fragment job, after the dataset is destroyed, or after the fd is closed. The patch does not change the UAPI, so a kernel without it **fails** here |
| `ctx-table` | hwr | `-n` contexts (default 80) of two priorities in 10 VMs, all alive, with one all-zero compute job each, and a last job that waits for all of them: every job must end. More contexts than a firmware's table may hold, more VMs than MMU slots, and a dependency list split over several fences |
| `queue-deep` | hwr | 12 geometry and 12 fragment all-zero jobs queued on one HWRT dataset behind an all-zero transfer job; the dataset and its free lists are destroyed while the jobs wait. Every job must end without a kernel warning. The detail says so when the first job ended too early for the others to queue |
| `ctx-lost` | hwr | needs a driver with `GET_CONTEXT_STATE` (1.2, Imagination_Rogue's `patchs-vk1.4/01-context-state`): after an all-zero job of each type, a context is lost and guilty exactly when its job failed, a lost one refuses jobs, a context without jobs is not lost |
| `job-timestamp` | hwr | needs a driver and a firmware with job timestamps (1.2, `patchs-vk1.4/03-job-timestamp`): written at both ends of pages and of the buffer, between the CPU times before and after the job, increasing, also after a runtime suspend, with nothing written beside them; the job also ends when the address is unmapped or protected; bad addresses are refused |
| `hwr-matrix` | hwr | needs `--rec`: an all-zero job of each type (compute, geometry, fragment, transfer) while a replay runs in another process, with the recorded free lists and with `--shrink-freelists` (grown lists reconstructed after the reset). The guilty job must end; the replay must give the recorded pages |
| `rec-hang` | hwr | needs `--rec` of a faulting or endless job (vkfwtest `hwr-lockup`, `hwr-fault`, `hwr-frag`, `hwr-3d-fault`): the replay must end, and the detail gives the time of each recovery event in the kernel log (firmware context reset, kernel watchdog, `drm_sched` timeout, page fault, device lost) |
| `rec-replay` | rec | replay `--rec`, compare every page the recording saw after a wait |
| `rec-detect` | rec | negative controls: the compared pages are not all zero; `--corrupt-expect 7` reports exactly the corrupted pages; the first and four evenly spaced compute/transfer jobs, each dropped alone, change at least one compared page |
| `rec-serial` | rec | replay with a wait after every submission |
| `rec-repeat` | rec | replay 5 times (`-n`) |
| `rec-parallel` | rec | 4 processes (`-t`) replaying at once |
| `rec-low` | rec | a LOW-priority and a NORMAL-priority replay at once |
| `rec-split` | rec | `--split`: separate geometry and fragment kicks, chained dependencies |
| `rec-merge` | rec | `--merge`: combined kicks and in-array dependencies |
| `rec-shrink` | rec | `--shrink-freelists`: free list grow requests from the firmware |
| `rec-vmchurn` | rec | `--vm-churn`: MMU cache flushes between jobs |
| `rec-trace` | rec | `--trace-toggle`: trace mask updates between jobs |
| `rec-pm` | rec | `--pm-pause 1`: runtime suspend before every submission |
| `rec-gap` | rec | `--gap`, longer than the autosuspend delay (20 ms during the test, as root), after the first `-n` geometry jobs (default 64): the render must survive. The detail says in how many pauses the GPU was off. The clean-room firmware needs the kernel patch `06-power-between-geometry-and-fragment` of Imagination_Rogue; without it the render is lost. Not in `all` |
| `rec-close` | rec | close every fd right after submission N (no destroy), then a clean replay must match |
| `rec-kill` | rec | SIGKILL the replaying process after submission N, then a clean replay |
| `rec-destroy` | rec | destroy every context right after submission N, then a clean replay |
| `prio-latency` | rec | mean wait latency of a replay alone, at HIGH beside a LOW load, and at LOW beside a HIGH load (the load replays with its waits skipped). Reported; fails only when HIGH is more than twice as slow as LOW. Not in `all` |
| `rec-mix` | rec | every recording of `--recs DIR` at once, each in its own process (at most `-t`, default 8); each must give its recorded pages. Not in `all` |
| `rec-scenario` | rec | `-n` scenarios (default 20) from seed `-S`: a random combination of recombinations, 1 to 3 copies at once, and an interruption in half of them; every copy must match, then a clean replay. Each scenario is printed with the options that repeat it. Not in `all` |
| `rec-flood` | rec | `-n` replays (default 3) with `--no-wait`: every submission queued at once, command rings wrapping and full; then a clean replay must match. Without the waits the jobs can lose memory that the application unmaps: their errors are counted, not failed |
| `rec-churn` | rec | `-t` replays (default 2) while, on other fds, contexts, free lists with HWRT datasets and populated fds are created and destroyed; the replays must match |
| `rec-sweep` | rec | the three interruptions in turn at up to 32 submissions (`-n`), with clean replays in between |
| `fuzz-stream` | fuzz | 20 mutated replays (`-n`; register bits, job flags, context state) at 5 %: every job must end, and a clean replay must still match. A failure prints the command that repeats it, then minimizes it: each mutated submission is replayed alone (`--mutate-only N`, the mutations are seeded per submission, so they are the same), then the context mutations alone, and the smallest failing command is printed |

Every `rec-*` replay, plain or recombined, must give the same pages as the recording,
because the stream contents are the same; only the pages in the mask are skipped.
Mutated replays (`fuzz-stream`) are not compared.

**Lost contexts.** Since driver 1.2 (Imagination_Rogue's `patchs-vk1.4/01-context-state`), a
context that lost a job refuses the next ones with `EIO`; before, it took them. The tests of
the `hwr` group that go on after a guilty job ask the driver, and continue on a new context
when theirs is lost. `ctx-lost` and `ctx-faulty` check the refusal itself.

The `hwr`, `pm` and `device` tests also run a clean replay of `--rec` at the end, when
it is given, as proof that the GPU still renders correctly.

**Groups `stream`, `hwr` and test `fuzz-stream` are not in `all`.**
- **`stream` and `hwr`** need the command stream length of each job type. testGpuFwLinuxPvr
  measures it with job arrays of two jobs: the job under test, then a job whose stream
  pointer faults. `EFAULT` means the first job was accepted, and nothing runs, because
  the whole array is refused. Each wrong length is a malformed stream, though.
- **`fuzz-stream`** sends valid streams with mutated register values.

**Group `device`** unbinds the driver, reloads the module and suspends the system, and
**`soak`** runs for ten minutes. Neither is in `all`.

**Group `fwcmd`** (not in `all`) sends firmware commands the kernel never sends: one test
`fwcmd-<command>` per KCCB command (`slcflushinval`, `bp`, `zs-backing`, `zs-unbacking`,
`regconfig`, `hwperf-*`, `coreclk`, `pdvfs-max`, `pdvfs-min`, `os-state`, `counter-dump`,
`force-update`, `notify-woff`, `phr-cfg`, `wdg-cfg`, `stateflags`, `osid-prio`) and
`fwcmd-raw` for unknown command types. Each test sends:
- the valid case, which must be executed;
- out-of-range values, which must be consumed or ignored, never left unexecuted, with a
  `HEALTH_CHECK` after each one;
- the command 50 times in a row;
- with `--rec`, the command during a replay, which must still match.

The oracles are generic: no expectation comes from another firmware's behaviour.
These tests need the test-only kernel patchs
[patchs/linux/0001](patchs/linux/0001-drm-imagination-TEST-ONLY-firmware-command-injection-debugfs.patchs)
(never for production). It adds `/sys/kernel/debug/dri/N/pvr_test/kccb_inject`, and the
kernel builds each command from the driver's own `pvr_rogue_fwif.h`. testGpuFwLinuxPvr only
writes text lines such as `slcflushinval inval=1`, and contains no firmware structure.
`fwcmd-ccb` writes every client CCB command type (`null`, `abort`, `fence`, `update`,
`rmw_update`, the unfenced updates, `fence_pr`, the timestamps, `fbsc_invalidate`,
`priority`, `tq_2d`, `tq_tdm`, an unknown type and an oversized payload) into the rings
of fresh compute, transfer and render contexts. The patchs stops the queue's scheduler
while it writes, kicks, and waits until the firmware consumed the ring. Each command
must be consumed, and the update commands must write their value into a scratch UFO
page. The fences wait for the value that the word already has; `fwcmd-fence` has the ones
that block.

`fwcmd-stateflags` sets and clears no flag: the operation that replaces all of them would
leave the firmware without its configuration until it boots again.

The tests below also need
[patchs/linux/0002](patchs/linux/0002-drm-imagination-TEST-ONLY-firmware-command-injection-2.patch).
They follow the firmware's scheduler through the paths that need a blocked, full or
corrupt ring. Nearly all of them run without a GPU job, so a failure points at the
firmware and not at the GPU. `power/control` is `on` while they run.

| Test | What it does |
|---|---|
| `fwcmd-ctx-table` | `-n` live contexts (default 80), each kicked twice, then half of them replaced: no kick may be lost, and a ring that waits on a fence all the while must not be forgotten |
| `fwcmd-ccb-wrap` | the four kinds of ring wrapped three times (`-n`), then filled behind a fence and released: every update runs exactly once |
| `fwcmd-fence` | each kind of ring blocked on a word and released by another ring in another VM, by the exact value only; exact read-modify-write sums; `fence_pr` across the wrap of 32 bits; fences and updates of 32 words |
| `fwcmd-fence-destroy` | contexts destroyed, or their fd closed, while blocked: the commands behind the fence never run, new contexts work |
| `fwcmd-checkpoint` | sync checkpoints: active blocks, signalled and errored pass, an update signals; `FORCE_UPDATE` releases a blocked ring |
| `fwcmd-bad-header` | a command without the magic word: its ring stops, the others go on, and the GPU still suspends once the context is destroyed |
| `fwcmd-payload` | `priority` values; `post_timestamp` at null, unaligned, unmapped and out-of-range addresses (nothing may be written); unknown command types |
| `fwcmd-cleanup` | `CLEANUP` of contexts never used, idle and blocked ("busy"), of null resources and of an unknown type |
| `fwcmd-zsbuffer` | an on-demand ZS buffer (a fake one) backed, refused by the host, in use, unbacked and cleaned up |
| `fwcmd-pow` | number of units, power-off latency, and forced idle: a job submitted meanwhile waits, and ends after the cancel |
| `fwcmd-mmucache` | `MMUCACHE` with each flag, with and without a sync word |
| `fwcmd-empty` | free list grow, free list reconstruction and state flag updates with nothing to do |

**Not reached without a recording:** partial renders and the free list growth they
start, context switches between running jobs and render target arrays. They need valid
command streams: use the `rec-*` tests, or testGpuFwVulkan.

**Syzkaller.** has syzlang descriptions of the whole
powervr UAPI (plan step 2.8), not yet compiled by syzkaller.

## Record and replay

```
sudo ./testGpuFwLinuxPvr record -o mf.lfwt -- ~/vkfwtest-clean/build/vkfwtest multiframe pre-cdm
./testGpuFwLinuxPvr recinfo mf.lfwt
sudo ./testGpuFwLinuxPvr learn -n 5 mf.lfwt          # mf.lfwt.mask: pages that vary between runs
sudo ./testGpuFwLinuxPvr replay mf.lfwt
sudo ./testGpuFwLinuxPvr -R mf.lfwt group:rec
```

`record` runs the command with `LD_PRELOAD=liblfwt-rec.so` and `LFWT_REC=FILE`. In
`FILE`, `%p` is replaced by the pid. The recorder interposes `ioctl`, `mmap`, `munmap`
and `close` on every `powervr` fd, and writes:
- every ioctl that changes state, with its arguments and result: BOs, VM maps, contexts
  with their static state, free lists, HWRT datasets, syncobjs, and submissions with
  their command streams, sync ops and timestamp addresses (driver 1.2);
- **UPLOAD**: the bytes the CPU wrote into a BO. Every writable BO mapping is
  write-protected. The first write to a 64 KiB block faults, and the handler marks the
  block dirty and unprotects it. Before each submission, the dirty blocks are written
  out and protected again. Bytes the GPU wrote are therefore not uploaded;
- **EXPECT**: after each successful wait, the mapped pages that changed without a CPU
  write, which is the GPU output the recording saw.

Both sides write back and invalidate the CPU caches of buffers made with
`DRM_PVR_BO_CPU_CACHED` (driver 1.2), because the kernel leaves that to userspace. A driver
that refuses the flag gets the buffer without it.

`replay` creates the same objects at the same GPU addresses, applies the uploads and
submits the same jobs. Every handle is translated to the one this run got. Each job
also signals a private syncobj. Before an EXPECT is compared, the replayer waits for
every job submitted so far, and counts the fence errors. The time that a job timestamp writes differs in every run, so its 8 bytes are
not compared; that it was written is. A copy of it elsewhere (query results) is not
recognized: use `learn`. On a driver or a firmware without timestamps, the jobs are
submitted without them and the replay says so. Recordings made before timestamps were
recorded (format version 1) still replay.

It reports:
- pages that differ, with the record, page, BO, GPU VA, offset and first wrong word;
- ioctls whose success or failure differs from the recording;
- job errors and timeouts.

## patchses

[patchs/](patchs/README.md) holds the patchses some tests need:
- [patchs/linux/](patchs/linux/) has the test-only injection hooks `0001` and `0002`;
- [patchs/Imagination_BXE-2-32/](patchs/Imagination_BXE-2-32/) has test builds of the
  clean-room firmware, each behind an `EXP` switch that is off by default: a firmware
  that stops reading the KCCB (`fw-stall`), one without lockup detection
  (`ctx-faulty`, `rec-hang`), and one that requests a GPU restart before every recovery.

[patchs/README.md](patchs/README.md) says which test needs which patchs and how to build
the firmwares.

## Clean-room note

This program is written from the public UAPI header (`third_party/pvr_drm.h`,
`GPL-2.0-only WITH Linux-syscall-note OR MIT`) and the mainline kernel driver's source
(`drivers/gpu/drm/imagination`, GPL), which is read to diagnose failures and to write
the kernel bug reports and the test-only kernel patchs. That patchs builds the `fwcmd`
commands from the driver's firmware interface headers (`pvr_rogue_fwif*.h`,
`GPL-2.0-only OR MIT`); testGpuFwLinuxPvr itself contains no firmware structure. None of this
comes from the proprietary firmware.

## Licence

GPL-3.0-or-later; see `LICENSE`. `third_party/pvr_drm.h` keeps its own licence.
