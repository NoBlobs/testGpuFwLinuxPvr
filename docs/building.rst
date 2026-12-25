.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=====
Build
=====

Requirements
============

* GCC with C23 (``-std=gnu23``, GCC 14 or newer);
* the DRM headers of the kernel (``<drm/drm.h>``, from ``libdrm-dev`` or ``linux-libc-dev``).

There are no other dependencies. The UAPI header of the driver is in ``src/third_party/pvr_drm.h``, and
``src/uapi_vk1.4.h`` has the additions of driver 1.2.

Native and cross builds
=======================

.. code-block:: sh

   make                                                 # build/
   make CC=riscv64-linux-gnu-gcc BUILD=build-riscv64    # cross
   make clean

.. list-table::
   :header-rows: 1
   :widths: 35 65

   * - File
     - Content
   * - ``testGpuFwLinuxPvr``
     - The program
   * - ``liblfwt-rec.so``
     - The recorder. ``record`` loads it from the folder of the program, so keep both together

``CC``, ``CFLAGS``, ``LDFLAGS`` and ``BUILD`` can be overridden. The build uses ``-Wall -Wextra -Werror
-Wshadow -Wformat=2``.

This documentation
==================

.. code-block:: sh

   make -C docs            # docs/_build/html/index.html
   make -C docs serve      # http://127.0.0.1:8765
