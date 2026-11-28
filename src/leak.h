/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/* Leak accounting (plan step 7.4); see leak.c. A field is -1 when it cannot be read. */
#pragma once

#include "lfwt.h"

struct leak_snap {
	long fds, maps, clients, dmabufs;
	long shmem_kb, sunreclaim_kb;
};

/* Wait for the kernel's deferred cleanup and for the GPU to go idle. */
void leak_settle(const struct dev *d);
void leak_snapshot(struct leak_snap *s);
/*
 * Checks: the counters may not grow, the kernel memory may grow by slack_kb.
 * `det` gets the differences, for the test detail.
 */
void leak_compare(struct report *r, const char *what, const struct leak_snap *a,
		  const struct leak_snap *b, long slack_kb, char *det, size_t len);
