.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=============================
Firmware commands (``fwcmd``)
=============================

The kernel driver sends only some of the commands that the firmware accepts. This group, which
is not in ``all``, sends the others, and puts the scheduler of the firmware in states that the
kernel never makes.

The tests need two test-only patches of the kernel driver, and are skipped without them: see
``patchs/linux/``. testGpuFwLinuxPvr only writes lines of text, such as ``slcflushinval
inval=1``, to a debugfs file. The kernel builds the command, so this program contains no
firmware structure.

No expected value comes from the behaviour of another firmware.

Kernel commands
===============

These need the first patch. Each test sends:

* the valid case, which must be executed;
* out-of-range values, which must be consumed or ignored, never left unexecuted, with a
  ``HEALTH_CHECK`` after each one;
* the command 50 times in a row;
* with ``--rec``, the command during a replay, which must still match.

.. code-block:: text

   fwcmd-slcflushinval fwcmd-bp fwcmd-zs-backing fwcmd-zs-unbacking
   fwcmd-regconfig fwcmd-hwperf-update fwcmd-hwperf-ctrl-blks fwcmd-hwperf-custom
   fwcmd-hwperf-enable-blks fwcmd-hwperf-da-blks fwcmd-coreclk fwcmd-pdvfs-max
   fwcmd-pdvfs-min fwcmd-os-state fwcmd-counter-dump fwcmd-force-update
   fwcmd-notify-woff fwcmd-phr-cfg fwcmd-wdg-cfg fwcmd-stateflags
   fwcmd-osid-prio fwcmd-raw

``fwcmd-raw`` sends unknown types.

Client commands
===============

``fwcmd-ccb`` writes every client CCB command type (``null``, ``abort``, ``fence``, ``update``,
``rmw_update``, the unfenced updates, ``fence_pr``, the timestamps, ``fbsc_invalidate``,
``priority``, ``tq_2d``, ``tq_tdm``, an unknown type and an oversized payload) into the rings of
fresh compute, transfer and render contexts. The patch stops the queue's scheduler while it
writes, kicks, and waits until the firmware consumed the ring. Each command must be consumed,
and the update commands must write their value into a scratch UFO page. The fences wait for the
value that the word already has; ``fwcmd-fence`` has the ones that block.

``fwcmd-stateflags`` sets and clears no flag: the operation that replaces all of them would
leave the firmware without its configuration until it boots again.

Scheduler of the firmware
=========================

These also need the second patch. They follow the firmware's scheduler through the paths that
need a blocked, full or corrupt ring. Nearly all of them run without a GPU job, so a failure
points at the firmware and not at the GPU. ``power/control`` is ``on`` while they run.

.. list-table::
   :header-rows: 1
   :widths: 25 75

   * - Test
     - What it does
   * - ``fwcmd-ctx-table``
     - ``-n`` live contexts (default 80), each kicked twice, then half of them replaced: no kick may be lost, and a ring that waits on a fence all the while must not be forgotten
   * - ``fwcmd-ccb-wrap``
     - the four kinds of ring wrapped three times (``-n``), then filled behind a fence and released: every update runs exactly once
   * - ``fwcmd-fence``
     - each kind of ring blocked on a word and released by another ring in another VM, by the exact value only; exact read-modify-write sums; ``fence_pr`` across the wrap of 32 bits; fences and updates of 32 words
   * - ``fwcmd-fence-destroy``
     - contexts destroyed, or their fd closed, while blocked: the commands behind the fence never run, new contexts work
   * - ``fwcmd-checkpoint``
     - sync checkpoints: active blocks, signalled and errored pass, an update signals; ``FORCE_UPDATE`` releases a blocked ring
   * - ``fwcmd-bad-header``
     - a command without the magic word: its ring stops, the others go on, and the GPU still suspends once the context is destroyed
   * - ``fwcmd-payload``
     - ``priority`` values; ``post_timestamp`` at null, unaligned, unmapped and out-of-range addresses (nothing may be written); unknown command types
   * - ``fwcmd-cleanup``
     - ``CLEANUP`` of contexts never used, idle and blocked ("busy"), of null resources and of an unknown type
   * - ``fwcmd-zsbuffer``
     - an on-demand ZS buffer (a fake one) backed, refused by the host, in use, unbacked and cleaned up
   * - ``fwcmd-pow``
     - number of units, power-off latency, and forced idle: a job submitted meanwhile waits, and ends after the cancel
   * - ``fwcmd-mmucache``
     - ``MMUCACHE`` with each flag, with and without a sync word
   * - ``fwcmd-empty``
     - free list grow, free list reconstruction and state flag updates with nothing to do

**Not reached without a recording:** partial renders and the free list growth they start,
context switches between running jobs and render target arrays. They need valid command streams:
use the ``rec-*`` tests, or testGpuFwVulkan.
