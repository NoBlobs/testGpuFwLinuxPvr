.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

==============
Writing a test
==============

A test is a function and a line of the table ``tests[]`` in ``src/lfwt.c``: name, group, function, flags and one line that
says what it does.

.. code-block:: c

   enum result t_name(struct dev *d, const struct opts *o, struct report *r)
   {
           uint32_t vm;

           SETUP(vm_create(d->fd, &vm));
           EXPECT_ERR(r, vm_map(d->fd, vm, 0, 1, 0, 4096), EINVAL);
           EXPECT_OK(r, vm_destroy(d->fd, vm));
           return R_PASS;          /* a check that failed makes it FAIL */
   }

.. list-table::
   :header-rows: 1
   :widths: 32 68

   * - Macro
     - Meaning
   * - ``EXPECT_OK(r, call)``
     - the call must return 0
   * - ``EXPECT_ERR(r, call, err)``
     - it must fail with this error
   * - ``EXPECT_FAIL(r, call)``
     - it must fail with any error
   * - ``EXPECT(r, cond, ...)``
     - the condition must hold; the rest is the message
   * - ``SETUP(call)``
     - a failure here ends the test with ``ERROR``

Rules:

* Take the expected results from the UAPI or from the source of the kernel driver, never from what a firmware does.
* If the UAPI does not say what must happen, record the result instead of checking it.
* A test that can hang, reset or reload the GPU gets ``T_NOT_ALL``. One that needs a recording gets ``T_NEEDS_REC``.
* After a disruptive test, call ``dev_health()``: contexts must still work, and a clean replay must still match.
* Return ``R_SKIP`` with the reason in ``r->detail`` if the driver has no such feature. Probe for it, don't compare versions.
* ``-n`` and ``-t`` scale the loops. The default takes seconds.

Clean-room rule
===============

Write tests only from public sources. This program is written from the public UAPI header
(``third_party/pvr_drm.h``, ``GPL-2.0-only WITH Linux-syscall-note OR MIT``) and the mainline
kernel driver's source (``drivers/gpu/drm/imagination``, GPL), which is read to diagnose
failures and to write the kernel bug reports and the test-only kernel patch. That patch builds
the ``fwcmd`` commands from the driver's firmware interface headers (``pvr_rogue_fwif*.h``,
``GPL-2.0-only OR MIT``); testGpuFwLinuxPvr itself contains no firmware structure. None of this
comes from the proprietary firmware.
