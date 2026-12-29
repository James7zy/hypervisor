#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Run the x86 hypervisor once on QEMU's TCG (SVM + NPT exposed) and check its
# console against one or more expect files: every line must appear (fixed
# strings; ">=N " before one: in N lines or more), every line starting with
# "!" must not, and there must be no "EXCEPTION" report. X86_GUEST_LOADERS="file@addr ..." loads raw guest
# images (QEMU's loader device). The hypervisor does not exit by itself, so
# QEMU runs until the timeout; -no-reboot turns a triple fault into an early
# exit. X86_TEST_EXPECT_EXIT=1 instead requires QEMU to exit by
# itself, rc 0, before the timeout: the platform's ACPI S5 power-off. The CPU model drops the hypervisor bit and adds XSAVE, so the
# guest can tell the hypervisor's CPUID edits from QEMU's defaults, and
# SMEP / SMAP, which the hypervisor turns on for itself.
# X86_TEST_ACCEL and X86_TEST_CPU replace TCG and that CPU model
# (kvm and host,-hypervisor for the VMX backend on nested KVM).
# X86_TEST_MEM overrides the 2G of RAM; X86_TEST_MACHINE the machine (pc) and
# X86_TEST_DEVICES adds -device options (q35 with AMD-Vi and edu). X86_TEST_INPUT, if set, is typed on the serial console once a second from
# 1 s on: a byte that arrives before the hypervisor's UART init is cleared by
# it, so a slow host still gets a later copy.
set -u
usage="usage: run_x86_test.sh <elf32 image> <expect file>..."
img=${1:?$usage}
shift
[ $# -ge 1 ] || { echo "$usage"; exit 1; }
secs=${X86_TEST_SECS:-10}
[ -f "$img" ] || { echo "x86 test: no image: $img"; exit 1; }
for expect in "$@"; do
    [ -s "$expect" ] || { echo "x86 test: no expectations: $expect"; exit 1; }
done
loaders=
for l in ${X86_GUEST_LOADERS:-}; do
    [ -f "${l%@*}" ] || { echo "x86 test: no guest image: ${l%@*}"; exit 1; }
    loaders="$loaders -device loader,file=${l%@*},addr=${l#*@},force-raw=on"
done
run() {
    timeout "$secs" qemu-system-x86_64 -accel ${X86_TEST_ACCEL:-tcg} -M ${X86_TEST_MACHINE:-pc} \
        -cpu ${X86_TEST_CPU:-qemu64,+svm,+npt,-hypervisor,+xsave,+smep,+smap} -m ${X86_TEST_MEM:-2G} -smp 4 \
        -nodefaults -no-reboot -display none -serial stdio ${X86_TEST_DEVICES:-} $loaders -kernel "$img" 2>&1
}
if [ -n "${X86_TEST_INPUT:-}" ]; then
    # The writer ends on its first failed write after QEMU's exit (SIGPIPE
    # or, if a parent ignores it, EPIPE).
    out=$({ sleep 1; while printf '%s' "$X86_TEST_INPUT"; do sleep 1; done; } 2>/dev/null | run)
else
    out=$(run)
fi
qrc=$?
printf '%s\n' "$out"
rc=0
if printf '%s\n' "$out" | grep -q 'EXCEPTION'; then
    echo "x86 test: unexpected exception"; rc=1
fi
for expect in "$@"; do
    fail=0
    while IFS= read -r want; do
        [ -n "$want" ] || continue
        case $want in
        '!'*)
            bad=${want#!}
            printf '%s\n' "$out" | grep -qF -- "$bad" && { echo "x86 test: present: $bad"; fail=1; } ;;
        '>='*)
            n=${want#>=}; n=${n%% *}; text=${want#* }
            c=$(printf '%s\n' "$out" | grep -cF -- "$text")
            [ "$c" -ge "$n" ] || { echo "x86 test: only $c lines, not $n: $text"; fail=1; } ;;
        *)
            printf '%s\n' "$out" | grep -qF -- "$want" || { echo "x86 test: missing: $want"; fail=1; } ;;
        esac
    done < "$expect"
    [ "$fail" -eq 0 ] && echo "x86 test: PASS $(basename "$expect")" || { echo "x86 test: FAIL $(basename "$expect")"; rc=1; }
done
if [ "${X86_TEST_EXPECT_EXIT:-0}" = 1 ]; then
    if [ "$qrc" -eq 124 ]; then
        echo "x86 test: FAIL QEMU still running after ${secs}s (no power-off)"; rc=1
    elif [ "$qrc" -ne 0 ]; then
        echo "x86 test: FAIL QEMU exited with rc=$qrc, not a power-off"; rc=1
    else
        echo "x86 test: QEMU exited by itself (rc 0)"
    fi
fi
exit "$rc"
