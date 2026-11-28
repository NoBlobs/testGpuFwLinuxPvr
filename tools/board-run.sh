#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Thalles Campagnani
#
# Build linuxfwtest for the board, copy it, run it there with the kernel log
# streamed live to this machine, and bring the artifacts back.
#
#   BOARD=user@host [KH=known_hosts] [CROSS=riscv64-linux-gnu-gcc] \
#       [BISECT=1] [WAIT_BOARD=900] [MODPROBE_ARGS="exp_hw_support=1"] \
#       tools/board-run.sh [linuxfwtest arguments...]
#
# When the board stops answering, the script names the test that was running.
# With BISECT=1 (the default) it then waits up to WAIT_BOARD seconds for the
# board to come back (power-cycle it, or let a watchdog reboot it), loads
# powervr, and runs only that test again with -vv --no-kmsg: every checked
# call is printed before it runs, so after the second hang the last printed
# call is the one that hung (plan step 1.9). Its output goes to
# out/<date>/bisect.txt and bisect-dmesg.txt.
#
# Example: tools/board-run.sh -k -vv all
#
# Output on this machine, in out/<date>/:
#   run.txt      linuxfwtest stdout + stderr
#   dmesg.txt    the board's kernel log from the start of the run (dmesg -w),
#                which keeps the last lines even when the board hangs
#   artifacts/   kernel log and firmware trace of every failed test
#
# A run on the proprietary firmware lands in out/<date>-proprietary/, without
# firmware traces: test-tooling data only, never committed (out/ is ignored)
# nor passed to the clean-room team.
set -u

BOARD=${BOARD:?set BOARD=user@host}
CROSS=${CROSS:-riscv64-linux-gnu-gcc}
REMOTE_DIR=${REMOTE_DIR:-linuxfwtest}
HERE=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$HERE/out/$(date +%Y%m%d-%H%M%S)}
SSH_OPTS=(-o ConnectTimeout=10 -o ServerAliveInterval=5 -o ServerAliveCountMax=3)
[ -n "${KH:-}" ] && SSH_OPTS+=(-o "UserKnownHostsFile=$KH")

mkdir -p "$OUT"
make -C "$HERE" -s CC="$CROSS" BUILD=build-board || exit 4
ssh "${SSH_OPTS[@]}" "$BOARD" "mkdir -p $REMOTE_DIR" || exit 4
copy_binaries() {
	scp -q "${SSH_OPTS[@]}" "$HERE/build-board/linuxfwtest" "$HERE/build-board/liblfwt-rec.so" \
		"$BOARD:$REMOTE_DIR/" &&
		# on disk before the run: a hang would otherwise bring back the old binaries
		ssh "${SSH_OPTS[@]}" "$BOARD" sync
}
copy_binaries || exit 4

# the kernel log, live: survives a hang of the board
ssh "${SSH_OPTS[@]}" "$BOARD" 'sudo dmesg -w --since now 2>/dev/null || sudo dmesg -w' \
	> "$OUT/dmesg.txt" 2>&1 &
DMESG_PID=$!
sleep 1

quoted=$(printf ' %q' "$@")
ssh "${SSH_OPTS[@]}" "$BOARD" \
	"cd $REMOTE_DIR && rm -rf artifacts && sudo LFWT_PROGRESS=1 ./linuxfwtest --artifacts artifacts$quoted" \
	2>&1 | tee "$OUT/run.txt"
rc=${PIPESTATUS[0]}

if [ "$rc" = 255 ] && ! ping -c1 -W3 "${BOARD#*@}" >/dev/null 2>&1; then
	hung=$(grep -o '>> start [^ ]*' "$OUT/run.txt" | tail -1 | cut -d' ' -f3)
	echo "== the board stopped answering during the run, in test: ${hung:-unknown}"
	echo "== last checked call (only printed with -vv):"
	grep '  > ' "$OUT/run.txt" | tail -3
	echo "== last kernel lines:"
	tail -20 "$OUT/dmesg.txt"
	kill "$DMESG_PID" 2>/dev/null
	if [ "${BISECT:-1}" = 1 ] && [ -n "$hung" ]; then
		echo "== waiting up to ${WAIT_BOARD:-900} s for the board (power-cycle it)..."
		up=
		for _ in $(seq 1 $(( ${WAIT_BOARD:-900} / 10 ))); do
			if ssh "${SSH_OPTS[@]}" -o ConnectTimeout=5 "$BOARD" true 2>/dev/null; then up=1; break; fi
			sleep 10
		done
		if [ -z "$up" ]; then
			echo "== the board did not come back; output in $OUT"
			exit 255
		fi
		copy_binaries || { echo "== cannot copy the binaries again"; exit 255; }
		ssh "${SSH_OPTS[@]}" "$BOARD" \
			"lsmod | grep -q '^powervr' || sudo modprobe powervr ${MODPROBE_ARGS-exp_hw_support=1}; sleep 2"
		ssh "${SSH_OPTS[@]}" "$BOARD" 'sudo dmesg -w --since now 2>/dev/null || sudo dmesg -w' \
			> "$OUT/bisect-dmesg.txt" 2>&1 &
		BD_PID=$!
		sleep 1
		# the same arguments, only the hung test, every checked call printed
		quoted=$(printf ' %q' "$@" -vv --no-kmsg)
		echo "== rerunning $hung with -vv"
		ssh "${SSH_OPTS[@]}" "$BOARD" "cd $REMOTE_DIR && sudo LFWT_ONLY=$hung ./linuxfwtest$quoted" 2>&1 | tee "$OUT/bisect.txt"
		brc=${PIPESTATUS[0]}
		kill "$BD_PID" 2>/dev/null
		if [ "$brc" = 255 ] && ! ping -c1 -W3 "${BOARD#*@}" >/dev/null 2>&1; then
			echo "== hung again; the call it hung in:"
			grep '  > ' "$OUT/bisect.txt" | tail -1
			echo "== last kernel lines:"
			tail -20 "$OUT/bisect-dmesg.txt"
		else
			echo "== $hung did not hang alone (exit $brc): the hang needs the tests before it"
		fi
	fi
	echo "== output in $OUT"
	exit 255
fi
sleep 1
kill "$DMESG_PID" 2>/dev/null
ssh "${SSH_OPTS[@]}" "$BOARD" "cd $REMOTE_DIR && sudo chown -R \$(id -u) artifacts 2>/dev/null" &&
	scp -qr "${SSH_OPTS[@]}" "$BOARD:$REMOTE_DIR/artifacts" "$OUT/" 2>/dev/null
# proprietary-firmware runs are test-tooling data only: mark the folder
if grep -q "PROPRIETARY FIRMWARE" "$OUT/run.txt"; then
	mv "$OUT" "$OUT-proprietary" && OUT="$OUT-proprietary"
	echo "== PROPRIETARY firmware run: never commit, document or pass to the clean-room team"
fi
echo "== exit $rc, output in $OUT"
exit "$rc"
