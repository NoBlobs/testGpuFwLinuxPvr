#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Thalles Campagnani
#
# Record every vkfwtest test into its own file (plan step 9.1). Runs on the
# board, next to linuxfwtest and liblfwt-rec.so:
#
#   tools/record-suite.sh DIR [TEST...]
#
#   DIR       output directory, outside any git repository (recordings hold
#             Mesa's command streams and the GPU output; on the proprietary
#             firmware they are test-tooling data only and are never committed)
#   TEST...   vkfwtest tests to record (default: every test `vkfwtest list` names)
#
# Environment:
#   VKFWTEST   vkfwtest binary (default ~/vkfwtest-clean/build/vkfwtest)
#   LFWT       linuxfwtest binary (default: next to this script's ../build, else ./linuxfwtest)
#   LEARN=N    afterwards, `suite --learn N DIR` writes every mask (run it on the
#              firmware the recordings were made on)
#   SKIP_HWR=1 leave out the hwr group (those tests fault or hang the GPU on purpose)
#   VK_ICD_FILENAMES, PVR_I_WANT_A_BROKEN_VULKAN_DRIVER: passed to vkfwtest
#
# Each recording carries a note with the firmware it was made on (`recinfo`
# shows it). DIR/index.txt gets one line per test: name, vkfwtest exit code,
# recording size.
set -u

DIR=${1:?usage: record-suite.sh DIR [TEST...]}
shift
VKFWTEST=${VKFWTEST:-$HOME/vkfwtest-clean/build/vkfwtest}
HERE=$(cd "$(dirname "$0")" && pwd)
if [ -z "${LFWT:-}" ]; then
	if [ -x ./linuxfwtest ]; then LFWT=./linuxfwtest; else LFWT=$HERE/../build/linuxfwtest; fi
fi

[ -x "$VKFWTEST" ] || { echo "no vkfwtest at $VKFWTEST (set VKFWTEST)" >&2; exit 4; }
[ -x "$LFWT" ] || { echo "no linuxfwtest at $LFWT (set LFWT)" >&2; exit 4; }
mkdir -p "$DIR" || exit 4
if git -C "$DIR" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
	echo "refusing: $DIR is inside a git repository (recordings must stay out of every repository)" >&2
	exit 4
fi

if [ $# -gt 0 ]; then
	TESTS=("$@")
else
	mapfile -t TESTS < <("$VKFWTEST" list | awk 'NF { if (ENVIRON["SKIP_HWR"] == "1" && $0 ~ / hwr /) next; print $1 }')
fi

: > "$DIR/index.txt"
for t in "${TESTS[@]}"; do
	out=$DIR/$t.lfwt
	echo "== $t"
	sudo env VK_ICD_FILENAMES="${VK_ICD_FILENAMES:-}" \
		PVR_I_WANT_A_BROKEN_VULKAN_DRIVER="${PVR_I_WANT_A_BROKEN_VULKAN_DRIVER:-1}" \
		"$LFWT" record -o "$out" -- "$VKFWTEST" "$t"
	rc=$?
	size=$(stat -c %s "$out" 2>/dev/null || echo 0)
	echo "$t $rc $size" >> "$DIR/index.txt"
	sudo chown "$(id -u):$(id -g)" "$out" 2>/dev/null
done

if [ -n "${LEARN:-}" ]; then
	sudo "$LFWT" suite --learn "$LEARN" "$DIR"
fi
echo "== ${#TESTS[@]} recordings in $DIR (index.txt)"
