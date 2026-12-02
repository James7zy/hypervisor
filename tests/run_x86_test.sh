#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Run the x86 hypervisor once on QEMU's TCG (SVM + NPT exposed) and check its
# console: every line of the expect file must appear (fixed strings), every
# line starting with "!" must not, and there must be no "EXCEPTION" report.
# The hypervisor does not exit by itself, so QEMU runs until the timeout; -no-reboot turns a triple fault into an early exit.
set -u
img=${1:?usage: run_x86_test.sh <elf32 image> <expect file>}
expect=${2:?usage: run_x86_test.sh <elf32 image> <expect file>}
secs=${X86_TEST_SECS:-10}
[ -f "$img" ] || { echo "x86 test: no image: $img"; exit 1; }
[ -s "$expect" ] || { echo "x86 test: no expectations: $expect"; exit 1; }
out=$(timeout "$secs" qemu-system-x86_64 -accel tcg -cpu qemu64,+svm,+npt -m 2G -smp 4 \
    -nodefaults -no-reboot -display none -serial stdio -kernel "$img" 2>&1)
printf '%s\n' "$out"
fail=0
while IFS= read -r want; do
    [ -n "$want" ] || continue
    case $want in
    '!'*)
        bad=${want#!}
        printf '%s\n' "$out" | grep -qF -- "$bad" && { echo "x86 test: present: $bad"; fail=1; } ;;
    *)
        printf '%s\n' "$out" | grep -qF -- "$want" || { echo "x86 test: missing: $want"; fail=1; } ;;
    esac
done < "$expect"
if printf '%s\n' "$out" | grep -q 'EXCEPTION'; then
    echo "x86 test: unexpected exception"; fail=1
fi
[ "$fail" -eq 0 ] && echo "x86 test: PASS $(basename "$expect")" || echo "x86 test: FAIL $(basename "$expect")"
exit "$fail"
