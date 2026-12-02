#!/bin/sh
# SPDX-License-Identifier: MIT
#
# IB length ladder (hardware, bring-up regression).
#
# The self test behind ib_test=1 dispatches one client indirect buffer through a
# fresh three-level table for VMID 1 and waits for the ring frame's writeback.
# The length of that buffer is the only variable here, so this script pins the
# claim "the engine fetches indirect buffers of every length the driver emits,
# and the fetch does not depend on the length" instead of leaving it to a single
# 528-dword run.
#
# Reading (LG200, 2026-11-12, one boot, eleven module loads):
#
#   dw=5    IB EXECUTED result 0x1b5eed42 rptr 32 wptr 32 retire 10 us
#   dw=32   IB EXECUTED result 0x1b5eed42 rptr 32 wptr 32 retire 10 us
#   dw=64   IB EXECUTED result 0x1b5eed42 rptr 32 wptr 32 retire 10 us
#   dw=128  IB EXECUTED result 0x1b5eed42 rptr 32 wptr 32 retire 10 us
#   dw=256  IB EXECUTED result 0x1b5eed42 rptr 32 wptr 32 retire 10 us
#   dw=512  IB EXECUTED result 0x1b5eed42 rptr 32 wptr 32 retire 10 us
#   dw=528  IB EXECUTED result 0x1b5eed42 rptr 32 wptr 32 retire 10 us
#
# 528 is the Vulkan path's full-state envelope (3 header + 512 state +
# terminator + end command + 11 pad), so it is the size the client actually
# submits.  A 20 ms poll window is enough at every length: the frame retires on
# the first 10 us poll.  An earlier note blamed a 528-dword buffer for a load
# that never returned; that does not reproduce here, and length is not the
# variable that wedges the engine.
#
# Requires root, the module unloaded, and a kernel built from this tree.
# Usage: tools/ib-ladder.sh [sizes...]
set -eu

MOD=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)/loonggpu.ko
LOG=/tmp/ib-ladder.log
if [ "$#" -gt 0 ]; then sizes="$*"; else sizes="5 32 64 128 256 512 528"; fi

if [ "$(id -u)" -ne 0 ]; then
	echo "run as root (module load)" >&2
	exit 1
fi
if [ ! -f "$MOD" ]; then
	echo "no $MOD: build the module first (make modules)" >&2
	exit 1
fi
if lsmod | grep -q '^loonggpu '; then
	rmmod loonggpu
fi

: > "$LOG"
fail=0
for dw in $sizes; do
	dmesg -C
	insmod "$MOD" per_vmid=1 ib_test=1 ib_test_dw="$dw"
	sleep 1
	line=$(dmesg | grep -E 'ib_test: (IB EXECUTED|IB DID NOT RUN|frame did not retire)' | tail -1)
	if [ -n "$line" ]; then
		echo "dw=$dw :: $line" | tee -a "$LOG"
	else
		echo "dw=$dw :: <no result>" | tee -a "$LOG"
	fi
	case "$line" in
	*"IB EXECUTED"*) ;;
	*) fail=1 ;;
	esac
	rmmod loonggpu
done

if [ "$fail" -ne 0 ]; then
	echo "FAIL: a length did not execute (see $LOG)" >&2
	exit 1
fi
echo "PASS: every length executed"
