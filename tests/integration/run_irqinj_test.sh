#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# the Service VM injects a virtual SPI into VM1; VM1 counts it.
# The two guests share one console, so VM0 waits for a byte from the runner
# before injecting and delays its own markers: VM1's output lands between them.
set -eu
: "${HYPERVISOR_ELF:?}" "${SVM_BIN:?}" "${SVM_BIN2:?}"
export HYPERVISOR_ELF SVM_BIN SVM_BIN2

tmp=$(mktemp -d /tmp/irqinj-run-XXXXXX)
log=${IRQINJ_LOG:-$tmp/qemu.log}
echo "IRQINJ log: $log"
qemu_pid=
cleanup() {
    if [ -n "$qemu_pid" ]; then
        kill "$qemu_pid" 2>/dev/null || :
        wait "$qemu_pid" 2>/dev/null || :
    fi
    exec 3>&-
    rm -rf "$tmp"
}
trap cleanup EXIT
trap 'exit 1' INT TERM

mkfifo "$tmp/input"
exec 3<>"$tmp/input"
LINUX_IMAGE= timeout -k 2 120 ./scripts/run-qemu.sh <"$tmp/input" >"$log" 2>&1 &
qemu_pid=$!
fail() { echo "IRQINJ FAIL: $*" >&2; cat "$log" >&2; exit 1; }
wait_marker() {
    wanted=$1
    i=0
    while [ "$i" -lt 600 ]; do
        if grep -q 'IRQINJ .* FAIL' "$log"; then fail 'guest failure'; fi
        kill -0 "$qemu_pid" 2>/dev/null || fail 'QEMU exited early'
        # a VM without the console's focus prints "[vmN] " lines.
        if tr -d '\r' <"$log" | sed -E 's/^\[vm[0-9]+\] //' | grep -qxF "$wanted"; then return; fi
        i=$((i + 1)); sleep 0.05
    done
    fail "missing marker: $wanted"
}

wait_marker 'IRQINJ VM1 masked'
printf 'i' >&3                       # inject while the guest has it disabled
wait_marker 'IRQINJ VM0 inject ok'
printf '\024' >&3                   # Ctrl-T: focus the other guest
wait_marker 'hv> '
printf 'vm_console 1\r' >&3
wait_marker '[hv] console: VM1'
printf 'e' >&3                       # enable now; the held SPI must arrive
wait_marker 'IRQINJ VM1 irq 40/41/42 count=3 sgi1=1'
wait_marker 'IRQINJ VM1 cpu1 irq 43/44 mask=3'
wait_marker 'IRQINJ VM0 retired call rejected'
wait_marker 'IRQINJ VM0 sgi rejected'
wait_marker 'IRQINJ VM0 console line rejected'
wait_marker 'IRQINJ VM0 owner 33 el2'
wait_marker 'IRQINJ VM0 owner 40 free'
wait_marker 'IRQINJ VM0 owner range rejected'
# back to VM0's console, then let it drive the passthrough SPI.
# (This 'hv> ' wait matches the earlier prompt line at once; the real sync
# is '[hv] console: VM0' plus the shell reading its bytes in order.)
printf '\024' >&3
wait_marker 'hv> '
printf 'vm_console 0\r' >&3
wait_marker '[hv] console: VM0'
printf 'p' >&3
wait_marker 'IRQINJ VM0 pt assigned'
wait_marker 'IRQINJ VM1 pt cpu1 n=1'
wait_marker 'IRQINJ VM1 pt cpu1 n=2'
wait_marker 'IRQINJ VM1 pt cpu0 n=3'
wait_marker 'IRQINJ VM1 pt cpu0 n=4'     # VM1's GICD_ISPENDR resend
wait_marker 'IRQINJ VM1 pt cpu0 n=5'     # after a discarded copy (ICPENDR)
wait_marker 'IRQINJ VM0 pt rerouted'
wait_marker 'IRQINJ VM0 pt released'
wait_marker 'IRQINJ VM0 pt reassigned'
wait_marker 'IRQINJ VM1 pt cpu0 n=6'
wait_marker 'IRQINJ VM1 pt DIR listed the queued SGI'
wait_marker 'IRQINJ VM0 pt released again'
# n=6 must be the pend after the rebind, not the one left on the released
# line: that would land in the 300 ms before 'pt reassigned'.
if [ "$(grep -n 'IRQINJ VM1 pt cpu. n=6' "$log" | head -1 | cut -d: -f1)" -lt \
     "$(grep -n 'IRQINJ VM0 pt reassigned' "$log" | head -1 | cut -d: -f1)" ]; then
    # (both markers were waited for above, so neither grep is empty)
    fail 'a stale pending reached the next binding'
fi
wait_marker 'IRQINJ VM0 pt ppi rejected'
# a DM level line is resampled at each guest EOI.
wait_marker 'IRQINJ VM0 level driven'
wait_marker 'IRQINJ VM1 level resampled'
wait_marker 'IRQINJ VM1 level quiet'
if grep -q 'IRQINJ VM1 pt cpu. n=7' "$log"; then fail 'extra passthrough delivery'; fi
# the storm: VM0 pends the passthrough SPI 2000 times as level, 2000 as
# edge, while VM1 moves its line between its vCPUs; then VM1 stops ('x'
# on its console) and counts. Every pend taken once: none lost or doubled.
printf 's' >&3
wait_marker 'IRQINJ VM0 storm level sent=2000'
wait_marker 'IRQINJ VM0 storm edge sent=2000'
wait_marker 'IRQINJ VM0 storm done'
printf '\024' >&3
wait_marker 'hv> '
printf 'vm_console 1\r' >&3
wait_marker '[hv] console: VM1'
printf 'x' >&3
i=0
until got=$(tr -d '\r' <"$log" | sed -nE 's/^(\[vm1\] )?IRQINJ VM1 storm (got=.*)$/\2/p') && [ -n "$got" ]; do
    i=$((i + 1)); [ "$i" -lt 600 ] || fail 'missing marker: IRQINJ VM1 storm got='
    sleep 0.05
done
echo "IRQINJ storm: VM0 sent 4000, VM1 $got"
case "$got" in
    'got=4000 cpu0=0 '*|'got=4000 cpu0='*' cpu1=0 '*) fail "storm stayed on one vCPU: $got" ;;
    'got=4000 '*) ;;
    *) fail "storm deliveries: $got, 4000 sent" ;;
esac

# the line changes owner under VM1's copy, once per way VM1 acts on it:
# VM1 holds it (or, for icpendr, leaves it listed), VM0 releases it, binds
# it to its own line, takes it and holds it; VM1 acts. VM0's interrupt
# must stay Active until VM0 ends it, and come once. The bytes go to VM0;
# VM1's lines say when.
printf '\024' >&3
wait_marker 'hv> '
printf 'vm_console 0\r' >&3
wait_marker '[hv] console: VM0'
for c in 0 1 2 3 4 5; do
    wait_marker "IRQINJ VM1 wd ready $c"
    printf 'w' >&3
    wait_marker "IRQINJ VM1 wd held $c"
    printf 'h' >&3
    wait_marker "IRQINJ VM1 wd acted $c"
    printf 'a' >&3
done
wait_marker 'IRQINJ VM0 wd done'
wait_marker 'IRQINJ VM1 wd done'
stray=
for name in eoir dir icactiver ispendr icpendr cpu_off; do
    r=$(tr -d '\r' <"$log" | sed -nE "s/^(\[vm0\] )?IRQINJ VM0 wd $name (active=[01] extra=[0-9]+)$/\2/p")
    echo "IRQINJ owner change, VM1 $name: VM0 $r"
    [ "$r" = 'active=1 extra=0' ] || stray="$stray $name($r)"
done
[ -z "$stray" ] || fail "the old owner's copy reached the new owner's interrupt:$stray"

kill "$qemu_pid" 2>/dev/null || :
wait "$qemu_pid" 2>/dev/null || :
qemu_pid=
if grep -qE 'IRQINJ .* FAIL|PANIC|BUG' "$log"; then fail 'error output'; fi
echo 'IRQINJ ALL PASS'
