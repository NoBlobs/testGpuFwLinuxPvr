/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/* The debugfs hook of the test-only kernel patches (patchs/linux), see t_fwcmd.c. */
#pragma once

#include <stddef.h>
#include <stdint.h>

/* Path of kccb_inject; -ENOENT without patch 0001 (or not root). */
int inject_path(char *out, size_t len);
/* Send one line; 0 when executed, -errno otherwise (-ETIMEDOUT: not executed in time). */
int inject(const char *path, const char *line);
/* The first four words of the scratch UFO page. */
int read_ufos(const char *path, uint32_t w[4]);
