.. SPDX-License-Identifier: GPL-3.0-or-later
.. Copyright (C) 2026 Thalles Campagnani

=================
Status and limits
=================

The results of each GPU, with the versions of everything that took part, are kept with the firmware, in the
`acceptance tests of Imagination_Rogue
<https://github.com/NoBlobs/Imagination_Rogue/blob/main/docs/acceptance-tests/testgpufwlinuxpvr.rst>`__.

Known limits
============

* Partial renders, the growth of free lists that they start, context switches between running jobs and render target
  arrays need valid command streams. Use the ``rec-*`` tests, or testGpuFwVulkan.
* ``geom-hold`` fails on a kernel without its patch, because the patch does not change the UAPI.
* A recording only replays on the core that made it.
* The copies of a job timestamp in other buffers are not recognized. ``learn`` puts them in the mask.
