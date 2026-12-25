.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=====
Tests
=====

The checks don't use the behaviour of another firmware as a reference. They come from the UAPI, from the source of
the kernel driver, or from what the same program gave in an earlier run.

.. contents::
   :local:
   :depth: 1

Kernel interface (``uapi``)
===========================

In ``all``. Every ioctl with valid and invalid arguments.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``query``
     - every ``DEV_QUERY`` type: size negotiation with a null pointer, unknown type, heap info count/stride, heap alignment and overlap, static data areas inside their heaps, input padding
   * - ``query-size``
     - a larger struct (the tail is cleared), a smaller one, bad pointers, a heap array shorter than the heap count
   * - ``bo``
     - ``CREATE_BO`` sizes and flags (all valid combinations, reserved bits, ``PM_FW_PROTECT`` with CPU access), mmap of non-CPU BOs, new memory is zero, two mappings agree, 64 MiB BO, 512 BOs, handles are per fd
   * - ``prime``
     - dma-buf export (refused for ``PM_FW_PROTECT``), self import gives the same handle, import on another fd shares the memory and maps in its VM, mmap and ``DMA_BUF_IOCTL_SYNC`` of the dma-buf, the exporter's handle closed first
   * - ``vm``
     - ``VM_MAP``/``VM_UNMAP`` bounds (address 0, unaligned, outside every heap, across a heap's end, offset/size overflow, flags, padding), exact-size unmap, partial maps, one BO in two VMs, map over a live mapping, GEM close while mapped, one map per heap, 256 mappings, VM destroyed with live mappings
   * - ``vm-race``
     - threads mapping and unmapping disjoint ranges of one VM (shared page table levels)
   * - ``vm-bind``
     - needs ``05-vm-bind`` of Imagination_Rogue: ``VM_BIND`` with wrong arguments changes nothing, maps that replace others, unmaps of a part, and 100 binds and 100 jobs in a chain of syncobjs, where each job writes through the mapping that is current
   * - ``bind-race``
     - needs ``05-vm-bind`` of Imagination_Rogue: threads with ``VM_BIND``, ``VM_MAP`` and ``VM_UNMAP`` on one VM and on their own, and VMs destroyed with binds queued
   * - ``ctx``
     - ``CREATE_CONTEXT`` of every type and priority, bad priority/type/flags/VM, static state stream framing (length, padding word, bad pointer, all-ones registers), destroy twice, context outliving its VM, 96 live contexts. Each create and destroy is a firmware context and a firmware cleanup command
   * - ``freelist``
     - ``CREATE_FREE_LIST`` parameter rules (threshold, initial/max/grow, alignment) and backing object rules (mapped, ``PM_FW_PROTECT``, no CPU access, large enough), destroy order
   * - ``hwrt``
     - ``CREATE_HWRT_DATASET`` with 1–8 samples, bad samples and free lists, local free list below the minimum, free lists destroyed first, datasets left for fd close
   * - ``bo-map``
     - a CPU-mapped BO across ``fork()`` (the child exits, or is killed, with the mapping alive; its write is seen by the parent), ``GEM_CLOSE`` while mapped, a 4-page mapping unmapped in the middle, ``mremap`` of the rest, a new mapping of the same BO
   * - ``vm-heaps``
     - a user BO mapped over every static data area (the UAPI does not say whether that is allowed: the result is recorded, an accepted map must unmap cleanly); the smallest heap mapped from its first free page to its last, nothing mapped past its end, everything unmapped
   * - ``ctx-callstack``
     - ``callstack_addr``: render contexts take any address; compute and transfer contexts refuse a non-zero one
   * - ``rt-limits``
     - free lists of ``free_list_max_pages``, grow thresholds 0, 100 and 101, a grow step of the whole range or above it, more entries than the BO holds; HWRT datasets with 0, 2048 and ``UINT32_MAX`` layers, region header size 0 and ``UINT32_MAX``, sizes 0, 1, 65536 and ``UINT32_MAX``, ISP merge values at both ends, odd sample counts; 16 datasets on one free list pair. Values the UAPI does not bound are only recorded (accepted or refused)
   * - ``fuzz-uapi``
     - 5000 random operations (``-n``) on VMs, BOs, maps, contexts, free lists and datasets, each result checked against a model of the expected state; bogus handles; fd closed with everything alive. The seed is printed (``-S`` repeats a run)
   * - ``hwrt-layers``
     - HWRT datasets of 2, 16 and 2048 layers (``-n``: one count), then 2^24 layers, timed. **Not in ``all``**: it hung the BXE-2-32 board at 2048 layers with an old firmware

Object lifetime (``life``)
==========================

In ``all``. Objects created and destroyed in large numbers, by several threads and by processes that go away.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``ctx-churn``
     - 300 contexts created and destroyed (all types and priorities)
   * - ``rt-churn``
     - 100 free list + HWRT dataset cycles
   * - ``fd-close``
     - 30 fds, each with one of every object, closed without destroying anything
   * - ``fork-exit``
     - 20 child processes that create objects and exit, half killed by SIGKILL
   * - ``ctx-race``
     - 4 threads creating and destroying contexts at random, one fd each, then all on one fd
   * - ``leaks``
     - ``-n`` rounds of contexts, render targets, populated fds and replays: open files, mappings, DRM clients and dma-bufs must be back to what they were, and the kernel memory within 16 MiB

Power (``pm``)
==============

In ``all``. Runtime suspend with live objects, and work that arrives while the GPU powers off.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``pm-idle``
     - first, one fd per stage (empty, VM, BOs, free lists, HWRT, each context type, CPU-written BO, syncobj) closed: the GPU must suspend after each cleanup. Then objects alive while the GPU runtime-suspends; resumed by using them; an fd closed while suspended (cleanup must resume the GPU)
   * - ``pm-awake``
     - ``power/control=on`` and nothing to do for 3 s: the kernel watchdog sends ``HEALTH_CHECK`` commands; the firmware must still answer
   * - ``pm-load``
     - needs ``--rec``: two replays with their waits skipped keep jobs in flight while ``power/control`` and the autosuspend delay change every 20 ms; a third replay must match
   * - ``pm-delay``
     - work (or replays) under autosuspend delays of 0, 1, 10 and 200 ms

Recordings (``rec``)
====================

In ``all`` with ``--rec``, except those marked. A recorded program is replayed in other ways, and has to give the same pages: see :doc:`record-and-replay`.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``rec-replay``
     - replay ``--rec``, compare every page the recording saw after a wait
   * - ``rec-detect``
     - negative controls: the compared pages are not all zero; ``--corrupt-expect 7`` reports exactly the corrupted pages; the first and four evenly spaced compute/transfer jobs, each dropped alone, change at least one compared page
   * - ``rec-serial``
     - replay with a wait after every submission
   * - ``rec-repeat``
     - replay 5 times (``-n``)
   * - ``rec-parallel``
     - 4 processes (``-t``) replaying at once
   * - ``rec-low``
     - a LOW-priority and a NORMAL-priority replay at once
   * - ``rec-split``
     - ``--split``: separate geometry and fragment kicks, chained dependencies
   * - ``rec-merge``
     - ``--merge``: combined kicks and in-array dependencies
   * - ``rec-shrink``
     - ``--shrink-freelists``: free list grow requests from the firmware
   * - ``rec-vmchurn``
     - ``--vm-churn``: MMU cache flushes between jobs
   * - ``rec-trace``
     - ``--trace-toggle``: trace mask updates between jobs
   * - ``rec-pm``
     - ``--pm-pause 1``: runtime suspend before every submission
   * - ``rec-gap``
     - ``--gap``, longer than the autosuspend delay (20 ms during the test, as root), after the first ``-n`` geometry jobs (default 64): the render must survive. The detail says in how many pauses the GPU was off. The clean-room firmware needs the kernel patch ``06-power-between-geometry-and-fragment`` of Imagination_Rogue; without it the render is lost. Not in ``all``
   * - ``rec-close``
     - close every fd right after submission N (no destroy), then a clean replay must match
   * - ``rec-kill``
     - SIGKILL the replaying process after submission N, then a clean replay
   * - ``rec-destroy``
     - destroy every context right after submission N, then a clean replay
   * - ``prio-latency``
     - mean wait latency of a replay alone, at HIGH beside a LOW load, and at LOW beside a HIGH load (the load replays with its waits skipped). Reported; fails only when HIGH is more than twice as slow as LOW. Not in ``all``
   * - ``rec-mix``
     - every recording of ``--recs DIR`` at once, each in its own process (at most ``-t``, default 8); each must give its recorded pages. Not in ``all``
   * - ``rec-scenario``
     - ``-n`` scenarios (default 20) from seed ``-S``: a random combination of recombinations, 1 to 3 copies at once, and an interruption in half of them; every copy must match, then a clean replay. Each scenario is printed with the options that repeat it. Not in ``all``
   * - ``rec-flood``
     - ``-n`` replays (default 3) with ``--no-wait``: every submission queued at once, command rings wrapping and full; then a clean replay must match. Without the waits the jobs can lose memory that the application unmaps: their errors are counted, not failed
   * - ``rec-churn``
     - ``-t`` replays (default 2) while, on other fds, contexts, free lists with HWRT datasets and populated fds are created and destroyed; the replays must match
   * - ``rec-sweep``
     - the three interruptions in turn at up to 32 submissions (``-n``), with clean replays in between

.. _disruptive:

Malformed command streams (``stream``)
======================================

Not in ``all``.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``submit-inval``
     - measures the command stream length of every job type, then every ``SUBMIT_JOBS`` refusal: no stream, bad context, wrong context type, missing or bad HWRT, bad flags, stream framing, extension headers, job array stride and tail
   * - ``syncobj``
     - sync ops with bad flags or handle types, binary syncobj with a point, missing syncobj, wait on a syncobj without a fence, short stride

Recovery (``hwr``)
==================

Not in ``all``. Jobs with all-zero registers, which fault or hang, and what the kernel and the firmware do then.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``null-cdm``
     - a compute job with all-zero registers: it must finish (with a fence error or not), a second one too, then the device must still work
   * - ``null-tq``
     - the same with a transfer job
   * - ``null-destroy``
     - 8 all-zero compute jobs queued, then the context and the fd destroyed at once
   * - ``deps``
     - all-zero compute jobs with dependencies: another context (native wait), another fd and another process (through a ``sync_file``), a timeline point before and after it signals, a syncobj created signalled, a chain of ``-n`` jobs (default 32) on alternating contexts; a future timeline point is refused. Each waiting job must end no earlier than the job it waits for (fence timestamps)
   * - ``ctx-faulty``
     - an all-zero transfer job runs until the firmware or the scheduler (60 s) ends it; a second job on its context must get ``EIO`` exactly when the driver says that the context is lost (``GET_CONTEXT_STATE``, driver 1.2), or, with an older driver, when a scheduler timeout was logged; other and new contexts keep working
   * - ``hwr-recon``
     - all-zero geometry and fragment jobs on an HWRT dataset with growable free lists: the reset must make the firmware ask for a free list reconstruction (looked for in the clean-room firmware trace); the free lists must still work, and a replay of ``--rec`` must match. ``GPU_RESTART`` is not reachable with all-zero jobs
   * - ``hwr-reset``
     - needs ``patchs/linux/``: ``-n`` soft and hard GPU resets forced by the kernel, with live objects and a replay running; everything works afterwards without a module reload
   * - ``stall-kick``
     - needs patchs/linux/0001: a command whose doorbell is skipped, so the firmware never sees it. A lone ``HEALTH_CHECK`` must time out, and whether the watchdog notices is recorded (it only runs while a PM reference is held). Then an all-zero job's kick: the job must end, and the times of the watchdog's ``FW stalled`` and of the ``drm_sched`` timeout are given
   * - ``fwccb-restart``
     - needs patchs/linux/0001: fake FWCCB ``REQUEST_GPU_RESTART`` (3 times), an unknown type and a bad magic word, as if the firmware had sent them; the kernel must reset or log and ignore, and the device must keep working
   * - ``hwr-pm``
     - all-zero compute jobs that wake the GPU from runtime suspend, and that arrive just as the autosuspend delay runs out, under delays 0, 10 and 50 ms (``-n`` rounds)
   * - ``hwr-storm``
     - ``-n`` recoveries in a row (default 100), then two guilty data masters at once: compute with geometry, compute with fragment, geometry with fragment
   * - ``null-threads``
     - ``-t`` threads (default 4) submitting ``-n`` all-zero compute jobs each (default 25) on one fd and one context, which all of them replace when it is lost
   * - ``bind-gate``
     - needs ``05-vm-bind`` of Imagination_Rogue: binds behind a job that hangs are not applied before it ends, and are applied across the reset; another VM does not wait; the VM, the fd and the process can go while binds wait. Not in ``all``
   * - ``geom-hold``
     - needs the kernel patch ``patchs-bug-fix/06-power-between-geometry-and-fragment`` of Imagination_Rogue: after an all-zero geometry job without its fragment job, the GPU must stay on past the autosuspend delay, and be suspended after the fragment job, after the dataset is destroyed, or after the fd is closed. The patch does not change the UAPI, so a kernel without it **fails** here
   * - ``ctx-table``
     - ``-n`` contexts (default 80) of two priorities in 10 VMs, all alive, with one all-zero compute job each, and a last job that waits for all of them: every job must end. More contexts than a firmware's table may hold, more VMs than MMU slots, and a dependency list split over several fences
   * - ``queue-deep``
     - 12 geometry and 12 fragment all-zero jobs queued on one HWRT dataset behind an all-zero transfer job; the dataset and its free lists are destroyed while the jobs wait. Every job must end without a kernel warning. The detail says so when the first job ended too early for the others to queue
   * - ``ctx-lost``
     - needs a driver with ``GET_CONTEXT_STATE`` (1.2, Imagination_Rogue's ``patchs-vk1.4/01-context-state``): after an all-zero job of each type, a context is lost and guilty exactly when its job failed, a lost one refuses jobs, a context without jobs is not lost
   * - ``job-timestamp``
     - needs a driver and a firmware with job timestamps (1.2, ``patchs-vk1.4/03-job-timestamp``): written at both ends of pages and of the buffer, between the CPU times before and after the job, increasing, also after a runtime suspend, with nothing written beside them; the job also ends when the address is unmapped or protected; bad addresses are refused
   * - ``hwr-matrix``
     - needs ``--rec``: an all-zero job of each type (compute, geometry, fragment, transfer) while a replay runs in another process, with the recorded free lists and with ``--shrink-freelists`` (grown lists reconstructed after the reset). The guilty job must end. The replay must give the recorded pages, or a job error when the reset took its render too; wrong pages without an error fail
   * - ``rec-hang``
     - needs ``--rec`` of a faulting or endless job (testGpuFwVulkan ``hwr-lockup``, ``hwr-fault``, ``hwr-frag``, ``hwr-3d-fault``): the replay must end, and the detail gives the time of each recovery event in the kernel log (firmware context reset, kernel watchdog, ``drm_sched`` timeout, page fault, device lost)

Driver and machine (``device``)
===============================

Not in ``all``.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``fw-swap``
     - module reloads alternating the firmware directories of ``$LFWT_FW_DIRS`` (``dirA:dirB``, each with ``powervr/<file>``) through ``firmware_class.path``; after each, the loaded firmware is identified, contexts must work, and a replay of ``--rec`` must end (not compared). The default path is restored at the end
   * - ``fw-stall``
     - needs ``$LFWT_FW_STALL_DIR``: a firmware build that stops reading the KCCB. The kernel watchdog must log ``FW stalled`` and reset within 10 s; the normal firmware is reloaded at the end
   * - ``sys-suspend``
     - suspend to RAM with ``rtcwake -m mem`` (``-n`` seconds, default 5): with live objects, right after a burst of context cleanups, and during a replay (``--rec``). The objects and the replay must survive
   * - ``dev-unbind``
     - the driver unbound with live objects (and a replay running when ``--rec``); every ioctl on the old fd fails and the replay ends; bound again; health check. Needs ``patchs-bug-fix/08-unbind-while-in-use`` of Imagination_Rogue: mainline frees what the open files still use, which can crash the kernel
   * - ``dev-reload``
     - ``modprobe -r`` refused with an fd open, then N reloads (``-n``, default 3), each with a health check

Long runs (``stress``)
======================

Not in ``all``.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``soak``
     - random mix for ``-n`` seconds (default 600): contexts, render targets, fd close, runtime suspend, plain and recombined replays

Mutated streams (``fuzz``)
==========================

Not in ``all``.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Test
     - What it does
   * - ``fuzz-stream``
     - 20 mutated replays (``-n``; register bits, job flags, context state) at 5 %: every job must end, and a clean replay must still match. A failure prints the command that repeats it, then minimizes it: each mutated submission is replayed alone (``--mutate-only N``, the mutations are seeded per submission, so they are the same), then the context mutations alone, and the smallest failing command is printed

Good to know
============

Every ``rec-*`` replay, plain or recombined, must give the same pages as the recording, because
the stream contents are the same; only the pages in the mask are skipped. Mutated replays
(``fuzz-stream``) are not compared.

**Lost contexts.** Since driver 1.2 (Imagination_Rogue's ``patchs-vk1.4/01-context-state``), a
context that lost a job refuses the next ones with ``EIO``; before, it took them. The tests of
the ``hwr`` group that go on after a guilty job ask the driver, and continue on a new context
when theirs is lost. ``ctx-lost`` and ``ctx-faulty`` check the refusal itself.

The ``hwr``, ``pm`` and ``device`` tests also run a clean replay of ``--rec`` at the end, when
it is given, as proof that the GPU still renders correctly.

**Groups ``stream``, ``hwr`` and test ``fuzz-stream`` are not in ``all``.**

* **``stream`` and ``hwr``** need the command stream length of each job type. testGpuFwLinuxPvr
  measures it with job arrays of two jobs: the job under test, then a job whose stream
  pointer faults. ``EFAULT`` means the first job was accepted, and nothing runs, because
  the whole array is refused. Each wrong length is a malformed stream, though.
* **``fuzz-stream``** sends valid streams with mutated register values.

**Group ``device``** unbinds the driver, reloads the module and suspends the system, and
**``soak``** runs for ten minutes. Neither is in ``all``.
