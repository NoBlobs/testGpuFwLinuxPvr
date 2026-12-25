# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Thalles Campagnani
#
# testGpuFwLinuxPvr: GNU C23, built with GCC. No dependencies besides libc and the
# kernel's DRM headers (<drm/drm.h>). Cross-compile with
#   make CC=riscv64-linux-gnu-gcc BUILD=build-riscv64

ifeq ($(origin CC),default)
CC         := gcc
endif
BUILD      ?= build

CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu23 -Wall -Wextra -Werror -Wshadow -Wformat=2 -D_GNU_SOURCE -Isrc
LDFLAGS ?=

HDRS     := $(wildcard src/*.h) src/third_party/pvr_drm.h
APP_SRCS := $(filter-out src/rec_preload.c,$(wildcard src/*.c))
APP_OBJS := $(APP_SRCS:src/%.c=$(BUILD)/%.o)

all: $(BUILD)/testGpuFwLinuxPvr $(BUILD)/liblfwt-rec.so

$(BUILD)/testGpuFwLinuxPvr: $(APP_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread

# The recorder is preloaded into the program under test.
$(BUILD)/liblfwt-rec.so: src/rec_preload.c $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -fPIC -shared $(LDFLAGS) -o $@ $< -ldl -lpthread

$(BUILD)/%.o: src/%.c $(HDRS) | $(BUILD)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)

.PHONY: all clean
