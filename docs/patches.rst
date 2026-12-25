.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

======================
Patches for some tests
======================

Some tests need a kernel or a firmware that misbehaves on purpose. The patches are in ``patchs/``, and none is
for production.

Kernel driver
=============

.. code-block:: sh

   cd ../linux && git apply ../testGpuFwLinuxPvr/patchs/linux/000*.patch

Then build ``powervr.ko`` again. The patches are GPL-2.0-only.

.. list-table::
   :header-rows: 1
   :widths: 12 48 40

   * - Patch
     - Adds
     - Needed by
   * - ``0001``
     - ``kccb_inject`` and ``contexts`` in ``/sys/kernel/debug/dri/N/pvr_test/``
     - The kernel and client commands of :doc:`firmware-commands`, ``hwr-reset``, ``stall-kick`` and
       ``fwccb-restart``
   * - ``0002``, on top of it
     - Power requests, MMU cache flags, cleanup, forced updates, sync checkpoints, and the file ``queues``
     - The scheduler tests of :doc:`firmware-commands`

They apply on Linux 7.4 with all of the patches of Imagination_Rogue.

Other tests need patches of
`Imagination_Rogue <https://github.com/NoBlobs/Imagination_Rogue>`__ that are for production:

.. list-table::
   :header-rows: 1
   :widths: 50 50

   * - Patch
     - Needed by
   * - ``patchs-vk1.4/01-context-state``
     - ``ctx-lost``
   * - ``patchs-vk1.4/03-job-timestamp``
     - ``job-timestamp``
   * - ``patchs-vk1.4/05-vm-bind``
     - ``vm-bind``, ``bind-race``, ``bind-gate``
   * - ``patchs-bug-fix/06-power-between-geometry-and-fragment``
     - ``geom-hold``, ``rec-gap``
   * - ``patchs-bug-fix/08-unbind-while-in-use``
     - ``dev-unbind``
   * - ``patchs-bug-fix/09-hard-reset-of-a-hung-gpu``, ``patchs-bug-fix/10-irq-handler-waits-for-suspend``
     - ``null-*`` and ``hwr-*`` with ``TEST_FW_GPU_RESTART_ON_HWR``

Firmware
========

Builds of the clean-room firmware with a switch that is off by default. The patches are GPL-3.0-or-later.

.. code-block:: sh

   cd ../Imagination_Rogue && git apply ../testGpuFwLinuxPvr/patchs/Imagination_BXE-2-32/*.patch
   cd src && make -B EXP="-DTEST_FW_STALL_ON_CLEANUP" BUILD=../build-stall

Put the file in a folder of its own, ``<dir>/powervr/rogue_36.29.52.182_v1.fw``. The test loads the module again with
``firmware_class.path``.

.. list-table::
   :header-rows: 1
   :widths: 34 33 33

   * - Switch
     - The firmware
     - Needed by
   * - ``TEST_FW_STALL_ON_CLEANUP``
     - stops reading its commands at the first ``CLEANUP``
     - ``fw-stall``, with ``LFWT_FW_STALL_DIR=<dir>``
   * - ``TEST_FW_NO_LOCKUP_DETECT``
     - never finds a lockup; page faults are still recovered
     - ``ctx-faulty`` and ``rec-hang``, to see the timeout of the kernel
   * - ``TEST_FW_GPU_RESTART_ON_HWR``
     - every recovery fails and asks for a GPU restart
     - ``null-*`` and ``hwr-*``

They apply to the firmware of 2026-12-25.
