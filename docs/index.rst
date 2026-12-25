.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=================
testGpuFwLinuxPvr
=================

Tests for the GPU firmware and the mainline ``powervr`` kernel driver, through the DRM UAPI
directly, **without Mesa**. It complements
`testGpuFwVulkan <https://github.com/NoBlobs/testGpuFwVulkan>`__, which drives the same firmware through
Vulkan.

A failure in testGpuFwVulkan can come from Mesa, the kernel or the firmware. This suite takes Mesa out of
the way, and covers what Mesa never sends:

* invalid arguments;
* objects destroyed in an unusual order;
* files closed and processes killed while jobs run;
* threads that create and destroy firmware contexts at once;
* jobs that make the GPU fault on purpose.

It can also record the ioctls of any program and replay them, alone or with these disruptions, and
compare the output of the GPU with the recorded one.

.. warning::

   Some groups can hang the GPU, reload the driver or suspend the machine. None of them is in ``all``: see
   :ref:`disruptive`. Don't run them on the GPU that drives your display.

.. toctree::
   :maxdepth: 2

   building
   usage
   tests
   firmware-commands
   record-and-replay
   patches
   architecture
   writing-tests
   troubleshooting
   status
