<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<!-- Copyright (C) 2026 Thalles Campagnani -->

# testGpuFwLinuxPvr

Tests for the GPU firmware and the mainline `powervr` kernel driver, through the DRM UAPI
directly, without Mesa. It complements [testGpuFwVulkan](https://github.com/NoBlobs/testGpuFwVulkan),
which drives the same firmware through Vulkan.

It covers what Mesa never sends:
- invalid arguments;
- objects destroyed in an unusual order;
- fds closed and processes killed while jobs run;
- several threads creating and destroying firmware contexts at once;
- jobs that fault the GPU on purpose.

It can also record the ioctls of any program and replay them, alone or with the disruptions
above, and compare the GPU output page by page.

## Build

GCC 14 or newer (C23) and the kernel's DRM headers (`<drm/drm.h>`).

```
make                                                 # build/testGpuFwLinuxPvr, build/liblfwt-rec.so
make CC=riscv64-linux-gnu-gcc BUILD=build-riscv64    # cross
```

## Use

```
sudo build/testGpuFwLinuxPvr -k all              # groups uapi, life and pm
sudo build/testGpuFwLinuxPvr list                # every test, with what it does
sudo build/testGpuFwLinuxPvr record -o mf.lfwt -- ../testGpuFwVulkan/build/testGpuFwVulkan multiframe
sudo build/testGpuFwLinuxPvr -k -R mf.lfwt group:rec
```

The groups `stream`, `hwr`, `fwcmd`, `device`, `stress` and `fuzz` can hang the GPU, reload the
driver or suspend the machine. They are not in `all`.

## Documentation

The options, every test, recordings, patches and how to write a test are in [docs/](docs/index.rst).
`make -C docs` builds the HTML in `docs/_build/html`.

## Clean-room note

Written from the public UAPI header (`src/third_party/pvr_drm.h`) and the source of the mainline
kernel driver. Nothing comes from the proprietary firmware.

## Licence

GPL-3.0-or-later; see `LICENSE`. `src/third_party/pvr_drm.h` keeps its own licence.
