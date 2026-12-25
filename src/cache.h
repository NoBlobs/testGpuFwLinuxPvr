/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Thalles Campagnani */
/*
 * CPU cache maintenance for buffers made with BO_CPU_CACHED: the kernel leaves
 * it to userspace, because the GPU does not see the CPU caches.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Writes back and invalidates [p, p + len): after CPU writes, and before reading GPU output. */
static inline void cache_sync(const void *p, size_t len)
{
#ifdef __riscv
	static size_t block;

	if (!block) {
		/* struct riscv_hwprobe, RISCV_HWPROBE_KEY_ZICBOM_BLOCK_SIZE */
		struct { int64_t key; uint64_t value; } q = { .key = 12 };

		block = syscall(258 /* riscv_hwprobe */, &q, 1ul, 0ul, nullptr, 0u) == 0 && q.key == 12 && q.value
				? (size_t)q.value : 64;
	}
	__asm__ volatile("fence rw, rw" ::: "memory");
	for (uintptr_t a = (uintptr_t)p & ~(uintptr_t)(block - 1); a < (uintptr_t)p + len; a += block)
		__asm__ volatile(".insn i 0x0f, 2, x0, %0, 2" :: "r"(a) : "memory");   /* cbo.flush */
	__asm__ volatile("fence rw, rw" ::: "memory");
#else
	(void)p;
	(void)len;
#endif
}
