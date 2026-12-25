.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=================
Record and replay
=================

.. code-block:: sh

   sudo ./testGpuFwLinuxPvr record -o mf.lfwt -- ../testGpuFwVulkan/build/testGpuFwVulkan multiframe pre-cdm
   ./testGpuFwLinuxPvr recinfo mf.lfwt
   sudo ./testGpuFwLinuxPvr learn -n 5 mf.lfwt          # mf.lfwt.mask: pages that vary between runs
   sudo ./testGpuFwLinuxPvr replay mf.lfwt
   sudo ./testGpuFwLinuxPvr -R mf.lfwt group:rec

``record`` runs the command with ``LD_PRELOAD=liblfwt-rec.so`` and ``LFWT_REC=FILE``. In
``FILE``, ``%p`` is replaced by the pid. The recorder interposes ``ioctl``, ``mmap``, ``munmap``
and ``close`` on every ``powervr`` fd, and writes:

* every ioctl that changes state, with its arguments and result: BOs, VM maps, contexts
  with their static state, free lists, HWRT datasets, syncobjs, and submissions with
  their command streams, sync ops and timestamp addresses (driver 1.2);
* **UPLOAD**: the bytes the CPU wrote into a BO. Every writable BO mapping is
  write-protected. The first write to a 64 KiB block faults, and the handler marks the
  block dirty and unprotects it. Before each submission, the dirty blocks are written
  out and protected again. Bytes the GPU wrote are therefore not uploaded;
* **EXPECT**: after each successful wait, the mapped pages that changed without a CPU
  write, which is the GPU output the recording saw.

Both sides write back and invalidate the CPU caches of buffers made with
``DRM_PVR_BO_CPU_CACHED`` (driver 1.2), because the kernel leaves that to userspace. A driver
that refuses the flag gets the buffer without it.

``replay`` creates the same objects at the same GPU addresses, applies the uploads and submits
the same jobs. Every handle is translated to the one this run got. Each job also signals a
private syncobj. Before an EXPECT is compared, the replayer waits for every job submitted so
far, and counts the fence errors. The time that a job timestamp writes differs in every run, so
its 8 bytes are not compared; that it was written is. A copy of it elsewhere (query results) is
not recognized: use ``learn``. On a driver or a firmware without timestamps, the jobs are
submitted without them and the replay says so. Recordings made before timestamps were recorded
(format version 1) still replay.

It reports:

* pages that differ, with the record, page, BO, GPU VA, offset and first wrong word;
* ioctls whose success or failure differs from the recording;
* job errors and timeouts.
