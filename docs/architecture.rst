.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

============
Architecture
============

Source files
============

.. list-table::
   :header-rows: 1
   :widths: 38 62

   * - In ``src/``
     - Content
   * - ``lfwt.c``, ``lfwt.h``
     - command line, table of tests, run loop, artifacts, JSON and exit code; the helper API
   * - ``pvr.c``
     - wrappers of the ioctls (0 or ``-errno``), device query, kernel log
   * - ``sys.c``
     - sysfs and debugfs: runtime power state, firmware trace, unbind and reload, fault injection, which firmware is loaded
   * - ``stream.c``, ``stream.h``
     - frame of the command streams, and all-zero streams of the right length
   * - ``leak.c``
     - counters of files, mappings, DRM clients, dma-bufs and kernel memory
   * - ``inject.h``
     - debugfs files of the test-only patches
   * - ``rec_preload.c``
     - the recorder, ``liblfwt-rec.so``
   * - ``replay.c``, ``rec.h``
     - replay, masks and comparisons; format of a recording
   * - ``cache.h``
     - CPU cache maintenance of ``DRM_PVR_BO_CPU_CACHED`` buffers
   * - ``uapi_vk1.4.h``
     - UAPI of driver 1.2 that is not in the vendored header
   * - ``t_uapi.c``, ``t_uapi2.c``, ``t_limits.c``, ``t_bind.c``
     - group ``uapi``
   * - ``t_life.c``, ``t_more.c``, ``t_sys.c``, ``t_dev2.c``
     - groups ``life``, ``pm``, ``device`` and ``stress``, and all-zero jobs
   * - ``t_hwr.c``, ``t_jobs.c``, ``t_paths.c``
     - group ``hwr``
   * - ``t_rec.c``
     - group ``rec``
   * - ``t_fwcmd.c``, ``t_fwpath.c``
     - group ``fwcmd``
   * - ``third_party/``
     - ``pvr_drm.h``, the public UAPI header

One test
========

#. The runner opens the render node, and remembers the end of the kernel log.
#. The test runs. Each check that does not hold prints its line, and the test goes on.
#. The runner reads the new lines of the kernel log. A warning, an oops or a debug report makes the result ``KERNEL``.
#. With ``--artifacts``, the kernel log and the firmware trace of a test that did not pass are kept.

Jobs without Mesa
=================

A command stream depends on the core, and only Mesa knows how to make a useful one. This program has two other
sources:

* **All-zero streams.** Their length is measured: an array of two jobs is sent, where the second one has a bad pointer.
  ``EFAULT`` means that the driver accepted the length of the first one, and nothing runs. An all-zero job faults or hangs,
  which is what the recovery tests need.
* **Recordings** of a program that uses Mesa: :doc:`record-and-replay`.

An all-zero compute job with a timestamp also shows what an address maps: the firmware writes the time through the page
tables, and the buffer that changed is the one that was mapped. ``vm-bind`` and ``bind-gate`` use this.
