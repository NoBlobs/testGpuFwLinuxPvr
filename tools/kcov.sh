#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Thalles Campagnani
#
# Line coverage of the powervr driver for one linuxfwtest run (gcov).
#
# Needs a kernel with CONFIG_DEBUG_FS and CONFIG_GCOV_KERNEL, and powervr.ko
# built with `GCOV_PROFILE := y` in drivers/gpu/drm/imagination/Makefile
# (see docs/coverage.md). KBUILD is the kernel build directory that holds the
# .gcno files of that module build.
#
#   BOARD=user@host KBUILD=../linux [KH=known_hosts] tools/kcov.sh [linuxfwtest arguments...]
#
# Writes out/kcov-<date>/: the .gcda files, one .gcov per source file, and
# summary.txt (lines executed per file, then the functions never entered).
set -u

BOARD=${BOARD:?set BOARD=user@host}
KBUILD=$(cd "${KBUILD:?set KBUILD=kernel build dir}" && pwd)
HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$HERE/out/kcov-$(date +%Y%m%d-%H%M%S)}
SSH_OPTS=(-o ConnectTimeout=10)
[ -n "${KH:-}" ] && SSH_OPTS+=(-o "UserKnownHostsFile=$KH")
DRV=drivers/gpu/drm/imagination
mkdir -p "$OUT"

ssh "${SSH_OPTS[@]}" "$BOARD" 'sudo sh -c "echo 1 > /sys/kernel/debug/gcov/reset"' || {
	echo "no /sys/kernel/debug/gcov: CONFIG_GCOV_KERNEL?"; exit 4; }

OUT="$OUT/run" "$HERE/tools/board-run.sh" "$@"
rc=$?

# the .gcda files of the module, wherever the gcov tree put its build path
ssh "${SSH_OPTS[@]}" "$BOARD" \
	"sudo sh -c 'cd /sys/kernel/debug/gcov && find . -path \"*/$DRV/*.gcda\" | tar -cf - -T - 2>/dev/null'" \
	> "$OUT/gcda.tar" || exit 4
mkdir -p "$OUT/gcda"
tar -xf "$OUT/gcda.tar" -C "$OUT/gcda"
n=$(find "$OUT/gcda" -name '*.gcda' | wc -l)
[ "$n" -gt 0 ] || { echo "no .gcda for $DRV: was powervr.ko built with GCOV_PROFILE?"; exit 4; }

# next to the .gcno files of the build, then gcov per object
for f in $(find "$OUT/gcda" -name '*.gcda'); do
	cp "$f" "$KBUILD/$DRV/$(basename "$f")"
done
cd "$OUT"
for gcno in "$KBUILD/$DRV"/*.gcno; do
	obj=${gcno%.gcno}.o
	gcov -b -f -o "$KBUILD/$DRV" "$obj" > "$(basename "${gcno%.gcno}").gcov-log" 2>&1
done
{
	echo "# powervr line coverage, exit $rc, $(date)"
	grep -h -A1 "^File '.*$DRV/" ./*.gcov-log | grep -v '^--' | paste - - |
		sed -E "s|File '.*/($DRV/[^']*)'.*Lines executed:([0-9.]+)% of ([0-9]+)|\1 \2% of \3|" | sort -u
	echo
	echo "# functions never entered"
	awk "/^Function '/ { f = \$0; sub(/^Function '/, \"\", f); sub(/'.*/, \"\", f); next }
	     f && /^Lines executed:0.00%/ { print f } { f = \"\" }" ./*.gcov-log | sort -u
} > summary.txt
echo "== $OUT/summary.txt"
exit "$rc"
