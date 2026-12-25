<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Thalles Campagnani -->

# Patches needed by some tests

Each patch keeps the license of the tree it applies to:
- `linux/` patches modify the kernel driver: **GPL-2.0-only** (the driver files
  are `GPL-2.0-only OR MIT`);
- `Imagination_BXE-2-32/` patches modify the clean-room firmware:
  **GPL-3.0-or-later**, like that repository.

None of them is derived from the manufacturer's firmware.

## `linux/` (apply in `../linux`, then rebuild `powervr.ko`)

```bash
cd ../linux && git apply ../testGpuFwLinuxPvr/patchs/linux/000*.patch
```

| Patch | Kind | Needed by |
|---|---|---|
| `0001-drm-imagination-TEST-ONLY-firmware-command-injection-debugfs.patch` | **test only, never for production** | groups `fwcmd` (4.3), and `hwr-reset` (5.6), `stall-kick` (6.4, 3.4), `fwccb-restart` (4.2) |
| `0002-drm-imagination-TEST-ONLY-firmware-command-injection-2.patch` (on top of `0001`) | **test only, never for production** | `fwcmd-ctx-table`, `-ccb-wrap`, `-fence`, `-fence-destroy`, `-checkpoint`, `-bad-header`, `-payload`, `-cleanup`, `-zsbuffer`, `-pow`, `-mmucache`, `-empty` |

`0002` adds lines to `kccb_inject` (power requests, MMU cache flags, cleanup, forced
updates, sync checkpoints, writes to the scratch page) and the file `queues`. Both
apply to Linux 7.4 with the patches of Imagination_Rogue and compile there (riscv64, GCC 14);
the tests that use them have not run on a board with it yet.

`0001` adds `/sys/kernel/debug/dri/N/pvr_test/kccb_inject` and `contexts`.
Without them, the tests that need it are skipped.

## `Imagination_BXE-2-32/` (apply in `../Imagination_BXE-2-32`)

Test builds of the clean-room firmware. Every switch is off by default: only a build
with `EXP="-D<switch>"` contains it. Never ship a firmware built with one.

```bash
cd ../Imagination_BXE-2-32 && git apply ../testGpuFwLinuxPvr/patch/Imagination_BXE-2-32/*.patch
cd src && make -B EXP="-DTEST_FW_STALL_ON_CLEANUP" BUILD=../build-stall
```

Then put the firmware in a directory of its own, `<dir>/powervr/rogue_36.29.52.182_v1.fw`,
and point the test at it. The test reloads the module through `firmware_class.path`.

| Patch | Switch | What the firmware does | Needed by |
|---|---|---|---|
| `0001-TEST-stall-kccb-on-cleanup.patch` | `TEST_FW_STALL_ON_CLEANUP` | stops reading the KCCB at the first `CLEANUP` | `fw-stall` (6.4), `LFWT_FW_STALL_DIR=<dir>` |
| `0002-TEST-no-lockup-detection.patch` | `TEST_FW_NO_LOCKUP_DETECT` | never detects a lockup (page faults are still recovered) | `ctx-faulty` (3.5), `rec-hang` (3.4): load it with `fw-swap` or by hand |
| `0003-TEST-gpu-restart-on-hwr.patch` | `TEST_FW_GPU_RESTART_ON_HWR` | sends `REQUEST_GPU_RESTART` before every recovery | `null-*`, `hwr-*` with this firmware (4.2) |

They apply to the firmware's HEAD (`0e12f10`) and on top of the uncommitted work in
progress at the time of writing. A default build and a build with each switch
compile.
