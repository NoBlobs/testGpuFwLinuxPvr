.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

===============
Troubleshooting
===============

.. list-table::
   :header-rows: 1
   :widths: 36 64

   * - What you see
     - What to do
   * - No ``powervr`` node
     - Load the module. The two GPUs need ``exp_hw_support=1``. Give another node with ``-d``
   * - Every ``rec-*`` test is skipped
     - They need a recording: ``--rec FILE``
   * - ``KERNEL``
     - The test may be right, but the kernel logged a warning. ``--artifacts`` keeps the log
   * - The board stops answering
     - ``tools/board-run.sh`` says which test ran, and runs it again with ``-vv``: the last call printed is the one that hung
   * - A replay has wrong pages
     - Some pages change in every run. Make a mask with ``learn``, on the firmware that made the recording
   * - A replay fails on another machine
     - A recording is only for the same core, and the same Mesa build is the best choice when comparing firmwares
   * - The job does not end
     - Endless jobs end at the limit of their context, 30 s with Mesa and in most of these tests. ``-T`` limits each wait

``info`` prints the core, the driver version, the firmware version, and whether the firmware is the clean-room one.
