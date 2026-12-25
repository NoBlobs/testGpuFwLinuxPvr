.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=================
Status and limits
=================

The results on each board are in the
`documentation of Imagination_Rogue <https://github.com/NoBlobs/Imagination_Rogue/tree/main/docs/acceptance-tests>`__.

.. list-table::
   :header-rows: 1
   :widths: 22 39 39

   * - Group
     - BXE-2-32
     - BXM-4-64
   * - ``uapi``, ``life``, ``pm``
     - 2026-12-25: 25 pass, 0 fail; ``pm-load`` and ``rec`` skipped, without a recording
     - not run with this version
   * - ``rec``
     - ``rec-pm``, ``rec-parallel``, ``rec-gap`` pass; the others not run with this version
     - not run with this version
   * - ``hwr``
     - most of them pass; ``hwr-matrix`` loses the innocent render next to a guilty transfer
     - not run with this version
   * - ``stream``, ``device``, ``stress``, ``fuzz``
     - not run with this version
     - not run with this version
   * - ``fwcmd``
     - the tests of patch ``0002`` never ran
     - never ran

Known limits
============

* Partial renders, the growth of free lists that they start, context switches between running jobs and render target
  arrays need valid command streams. Use the ``rec-*`` tests, or testGpuFwVulkan.
* ``geom-hold`` fails on a kernel without its patch, because the patch does not change the UAPI.
* A recording only replays on the core that made it.
* The copies of a job timestamp in other buffers are not recognized. ``learn`` puts them in the mask.
