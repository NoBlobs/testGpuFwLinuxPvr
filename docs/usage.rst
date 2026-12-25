.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=====
Usage
=====

.. code-block:: text

   testGpuFwLinuxPvr [options] <test|group:NAME>... | all | list | info
   testGpuFwLinuxPvr record [-o FILE] -- COMMAND [ARGS...]
   testGpuFwLinuxPvr replay [options] FILE
   testGpuFwLinuxPvr learn [-n RUNS] FILE        # writes FILE.mask
   testGpuFwLinuxPvr diff [-v] A B               # two replay --save files
   testGpuFwLinuxPvr timediff [-v] [-p PCT] A B  # two replay --timing files
   testGpuFwLinuxPvr suite [options] DIR         # every DIR/*.lfwt (--learn N: their masks)
   testGpuFwLinuxPvr recinfo FILE

``all`` runs the groups ``uapi``, ``life`` and ``pm``, and also ``rec`` with ``--rec``. ``list`` prints every test, and ``info``
what the driver and the firmware say.

Most of the tests run as a normal user that can open the render node. The kernel log, the firmware trace, the
``pm`` and ``device`` groups and ``record`` need root.

Options
=======

.. list-table::
   :header-rows: 1
   :widths: 25 75

   * - Option
     - Meaning
   * - ``-d, --device PATH``
     - render node (default: the first ``powervr`` one)
   * - ``-R, --rec FILE``
     - recording for the ``rec-*`` tests; ``FILE.mask`` is used when present
   * - ``--recs DIR``
     - directory of recordings for ``rec-mix`` (each ``X.lfwt`` with its ``X.lfwt.mask``)
   * - ``-T, --timeout SEC``
     - per-wait timeout (default 30)
   * - ``-r, --repeat N``
     - run each test N times
   * - ``-n, --iters N``
     - iterations, rounds or seconds of the loop tests
   * - ``-t, --threads N``
     - threads or processes for race and parallel tests
   * - ``-a, --abort-at N``
     - ``rec-close`` / ``rec-kill`` / ``rec-destroy``: interrupt after submission N (default: the middle)
   * - ``-S, --seed N``
     - seed of ``fuzz-uapi``, ``soak`` and ``fuzz-stream`` (printed in every result)
   * - ``-B, --baseline FILE``
     - ``<test> <RESULT>`` lines: the exit code fails only when a test is worse; ``BASE`` lines show the changes
   * - ``--artifacts DIR``
     - for each test that does not pass, ``DIR/<test>-<n>/`` gets ``result.txt``, ``kmsg.txt`` and ``fw_trace_0.txt``. On the clean-room firmware, the firmware trace is on while each test runs (mask ``0x80007ffe``, or ``$LFWT_TRACE_MASK``), then restored. The trace ring holds about 2000 lines, so it keeps only the end of a long test
   * - ``--fault slab|page|both``
     - kernel fault injection for the test process (``--fault-prob P``, ``--fault-times N``)
   * - ``-k, --keep-going``
     - run the remaining tests after a failure
   * - ``-j, --json``
     - one JSON line per test
   * - ``--no-kmsg``
     - do not scan ``/dev/kmsg``
   * - ``-v`` / ``-vv`` / ``-vvv``
     - verbose; ``-vv`` prints every checked call before it runs, ``-vvv`` also every stream probe (to find where a hang starts)

Replay options (also for ``suite`` and ``learn``):

.. list-table::
   :header-rows: 1
   :widths: 25 75

   * - Option
     - Meaning
   * - ``--serialize``
     - wait for each submission before the next record
   * - ``--priority low|normal|high``
     - override every context's priority
   * - ``--abort close|kill|destroy``
     - interrupt after ``--abort-at`` submissions
   * - ``--no-compare``
     - do not compare buffer contents
   * - ``--split``
     - every job of an array submitted alone, chained by syncobjs: no combined geometry/fragment kick
   * - ``--merge``
     - consecutive submissions on one fd merged into one array
   * - ``--shrink-freelists``
     - free lists start at the minimum and grow 16 pages at a time: ``FREELIST_GROW`` round trips
   * - ``--vm-churn``
     - map and unmap a scratch BO in every VM before each submission: MMU cache flushes between jobs
   * - ``--trace-toggle``
     - change the firmware trace mask before each submission: ``LOGTYPE_UPDATE``
   * - ``--pm-pause N``
     - before every Nth submission, wait for every job and for runtime suspend: power off/on between jobs
   * - ``--gap MS``
     - ``--split``, and after every geometry job wait for it and leave the GPU idle for MS: the kernel may power it off between a geometry job and its fragment job
   * - ``--mutate SEED``
     - with ``--mutate-regs`` (one bit of one register word), ``--mutate-flags`` (valid job flags), ``--mutate-ctx`` (static context state); ``--mutate-rate P`` percent (default 10), ``--mutate-only N`` one submission. Every mutation is printed with its record, submission and word
   * - ``--corrupt-expect N``
     - negative control: every Nth page is compared against a copy of the recorded page with one byte flipped; each must be reported
   * - ``--drop-job N``
     - negative control: the Nth compute or transfer job is left out and its syncobjs are signalled by the CPU; the output it did not write must be reported
   * - ``--mask FILE``
     - pages to ignore (default: ``FILE.mask`` next to the recording)
   * - ``--save FILE``
     - a hash per compared page, for ``diff``
   * - ``--timing FILE``
     - the latency of every recorded wait (from the last submission before it to the end of the wait), the total time and the number of firmware context resets in the kernel log, for ``timediff``
   * - ``--no-wait``
     - skip the recorded waits: every submission is queued at once and the command rings fill up. Implies ``--no-compare``
   * - ``--learn N``
     - replay N times and write the mask instead

Run it as root to scan the kernel log, write sysfs and debugfs, and create HIGH-priority
contexts. Every test opens its own fd. Before each test, testGpuFwLinuxPvr marks the end of
``/dev/kmsg``. After the test, it reads the new lines. Any of these turns the result into
``KERNEL``:

* a ``WARNING:``, ``BUG:`` or ``Oops``;
* a KASAN, lockdep, UBSAN or debugobjects report;
* a hung task or an RCU stall.

**Exit codes:**

.. list-table::
   :header-rows: 1
   :widths: 33 33 33

   * - Code
     - Result
     - Meaning
   * - 0
     - ``PASS``
     - 
   * - 1
     - ``FAIL``
     - an ioctl returned another result than expected, or a value is wrong
   * - 2
     - ``TIMEOUT``
     - a job did not finish in time
   * - 3
     - ``JOBERR``
     - a job finished with a fence error
   * - 4
     - ``ERROR``
     - setup error or bad option
   * - 5
     - ``KERNEL``
     - the kernel log shows a warning, BUG, oops or debug report
   * - 77
     - ``SKIP``
     - every test skipped

On a failed check the test prints ``file:line: call: got X, expected Y`` and continues, so one
run lists every check that did not hold.

On the board
============

.. code-block:: sh

   BOARD=thalles@192.168.0.110 KH=known_hosts tools/board-run.sh -k all

``tools/board-run.sh`` does the following:

* builds for riscv64 and copies the binaries to the board;
* streams ``dmesg -w`` to ``out/<date>/dmesg.txt``, so the last kernel lines survive a
  hung board;
* runs the tests and brings back ``--artifacts``.

If the board stops answering, the script names the test that was running (the runner prints ``>>
start TEST`` when ``$LFWT_PROGRESS`` is set), the last checked call (with ``-vv``) and the last
kernel lines. With ``BISECT=1`` (the default) it then:

#. waits up to ``WAIT_BOARD`` seconds (default 900) for the board to come back, after a
   power cycle or a watchdog reboot;
#. loads ``powervr`` (``MODPROBE_ARGS``, default ``exp_hw_support=1``);
#. runs the same command again with ``-vv --no-kmsg`` and ``$LFWT_ONLY`` set to the hung
   test, so only that test runs and every checked call is printed before it runs.

If it hangs again, the last printed call is the one that hung (``bisect.txt``,
``bisect-dmesg.txt``). If it does not, the hang needs the tests that ran before it.

``tools/kcov.sh`` does the same and adds the driver's line coverage.
