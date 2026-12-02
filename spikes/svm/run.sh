#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# HV-048: run the SVM/NPT spike once on QEMU's TCG and report the wall time.
# A pass is QEMU exit 33 (isa-debug-exit: (0x10 << 1) | 1) AND the
# "SPIKE: PASS" line: QEMU's own errors exit 1, a failed check exits 3.
set -u
img=${1:?usage: run.sh <elf32 image>}
start=$(date +%s%N)
out=$(timeout 120 qemu-system-x86_64 -accel tcg -cpu qemu64,+svm,+npt -m 64 -nodefaults \
    -no-reboot -display none -serial stdio -device isa-debug-exit,iobase=0xf4,iosize=0x04 \
    -kernel "$img" 2>&1)
rc=$?
end=$(date +%s%N)
printf '%s\n' "$out"
echo "SPIKE: QEMU exit $rc, wall $(( (end - start) / 1000000 )) ms"
test "$rc" -eq 33 && printf '%s\n' "$out" | grep -qx 'SPIKE: PASS'

