#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Integration test: drive the EL2 shell (hypervisor/dm/hv_shell.c) over the
# physical console and check every command's output.
#
# Called by: make test-qemu-shell (after make all svm, HV_GUEST=svm_dual)
# Requires: SVM_BIN, SVM_BIN2, SVM_BIN_OFF, HYPERVISOR_ELF set by Makefile,
#           qemu-system-aarch64 in PATH.
#
# Why the SVM dual profile and not Linux: this needs NR_VMS=2 so vm_list has
# two rows and vm_console 1 has somewhere to go, but it does NOT need a real
# guest OS -- the shell runs entirely in EL2. The SVM guests reach their
# steady state in ~2s versus ~25s for a Linux boot, and print a fixed number
# of lines, which keeps this test both fast and deterministic.
#
# A second, short run has VM1 power itself off, for vm_console's refusal of
# a halted VM.
#
# Unlike the other scenarios (which run </dev/null), this one WRITES to the
# QEMU serial stdin. run-qemu.sh uses -serial mon:stdio, so bytes on our
# stdout reach the guest UART and land in el2_irq_handler's PL011 RX drain.
set -eu

: "${SVM_BIN:?must be set by make test-qemu-shell}"
: "${SVM_BIN2:?must be set by make test-qemu-shell}"
: "${HYPERVISOR_ELF:?must be set by make test-qemu-shell}"
: "${SVM_BIN_OFF:?must be set by make test-qemu-shell}"

# Ctrl-T, the shell toggle (HV_SHELL_ESCAPE_KEY in hypervisor/include/hv_shell.h).
ESC=$(printf '\024')
BS=$(printf '\010')
TIMEOUT=25

# Input must not start until the guests are up, otherwise the bytes are sent
# before EL2 has enabled PL011 RX and are simply lost. BOOT_WAIT is generous
# next to the ~2s the SVM guests actually take.
BOOT_WAIT=6
# Between commands: the shell processes a line inside the RX IRQ handler, so
# this only needs to cover QEMU scheduling, not any real work.
STEP=1

drive_shell() {
    sleep "${BOOT_WAIT}"
    printf '%s' "${ESC}"          # enter the shell
    sleep "${STEP}"
    printf 'vm_list\r'            # the table, focus on VM0
    sleep "${STEP}"
    printf 'help\r'               # every command listed
    sleep "${STEP}"
    printf 'stats\r'              # per-vCPU exit/IRQ counters
    sleep "${STEP}"
    printf 'pools\r'              # second-stage table pool use
    sleep "${STEP}"
    printf 'sched\r'              # run queues, quanta, vCPU states
    sleep "${STEP}"
    printf 'bogus\r'              # unknown command
    sleep "${STEP}"
    printf 'vm_console 9\r'       # out-of-range id names the valid range
    sleep "${STEP}"
    printf '   \r'                # blank line is a no-op, just reprompts
    sleep "${STEP}"
    printf 'vm_console\r'         # missing argument is rejected, not parsed as 0
    sleep "${STEP}"
    # Backspace editing: type "vm_consoXX", erase both X's, finish the line.
    # Proves the line buffer, not just the echo, drops the erased bytes.
    printf 'vm_consoXX%s%sle 1\r' "${BS}" "${BS}"
    sleep "${STEP}"
    # A successful attach must leave the HV shell immediately. This probe is
    # therefore routed to VM1's vuart and must not be echoed/interpreted by
    # the HV shell (the bare-metal VM deliberately does not consume it).
    printf 'post_attach_probe\r'
    sleep "${STEP}"
    # VM1 never reads its input. 4140 more bytes overflow its
    # 4095-byte ring (18 + 4140 - 4095 = 63 dropped) and the Ctrl-T behind them
    # must still reach the shell -- the old drain stopped reading and froze.
    printf '%04140d' 0
    sleep "${STEP}"
    printf '%s' "${ESC}"          # re-enter the shell from VM1
    sleep "${STEP}"
    printf 'vm_list\r'            # focus moved to VM1
    sleep "${STEP}"
}

OUTPUT=$(drive_shell | SVM_BIN="${SVM_BIN}" SVM_BIN2="${SVM_BIN2}" \
         HYPERVISOR_ELF="${HYPERVISOR_ELF}" \
         timeout "${TIMEOUT}" ./scripts/run-qemu.sh 2>&1 || true)

# A second, short run: VM1 powers itself off at once (the "sysoff" case;
# VM0 stays on, so the platform does too). vm_console must refuse the
# halted VM and leave the focus on VM0. The case was written as VM0, so
# its own line says "VM0 powering off"; "[hv] PSCI: VM1" is the real one.
# 10 s of input, with room to spare.
HALTED_TIMEOUT=15
drive_halted() {
    sleep "${BOOT_WAIT}"
    printf '%s' "${ESC}"
    sleep "${STEP}"
    printf 'vm_list\r'
    sleep "${STEP}"
    printf 'vm_console 1\r'
    sleep "${STEP}"
    printf 'vm_list\r'
    sleep "${STEP}"
}
HALTED=$(drive_halted | SVM_BIN="${SVM_BIN}" SVM_BIN2="${SVM_BIN_OFF}" \
         HYPERVISOR_ELF="${HYPERVISOR_ELF}" \
         timeout "${HALTED_TIMEOUT}" ./scripts/run-qemu.sh 2>&1 || true)

FAILURES=0
check() {
    if echo "${OUTPUT}" | grep -qF "$1"; then
        printf "PASS: '%s'\n" "$1"
    else
        printf "FAIL: '%s' not found in output\n" "$1"
        FAILURES=$((FAILURES + 1))
    fi
}

# Absence checks matter as much as presence here: a shell that echoed the
# escape key or leaked bytes to a guest would still pass the greps above.
check_absent() {
    if echo "${OUTPUT}" | grep -qF "$1"; then
        printf "FAIL: '%s' should NOT appear in output\n" "$1"
        FAILURES=$((FAILURES + 1))
    else
        printf "PASS: absent as expected: '%s'\n" "$1"
    fi
}

# Both guests still reached their steady state -- the shell must not have
# disturbed them.
check "Hello from EL2"
check "SVM: hello from VM1"

# Ctrl-T printed a prompt.
check "hv> "

# vm_list: header plus one row per VM, with the pCPU split from vm_config.
check "ID  pCPUs  STATE   CONSOLE"
check "   0    0-1  on      *"
check "   1    2-3  on"

# help lists every command.
check "help	list commands"
check "vm_list	list VMs, their pCPUs, state and console focus"
check "vm_console	vm_console <n> - attach console input to VM n"
check "stats	per-vCPU exit/IRQ counters"
check "pools	second-stage table pages in use"
check "sched	per-pCPU run queue and quantum, per-vCPU state"
check "second-stage tables: "

# the stats table header is fixed; the values vary with the run.
check "VM VCPU WFX HVC SMC SYS DABT IABT OTHER SERR MMIO IRQH IRQS LINE MAINT KICK"

# sched: a row per pCPU (the shell runs on pCPU0, inside VM0's time) and
# per vCPU, on the pCPUs vm_list shows.
check "pCPU 0 cur 0."
check "vCPU 0.0 pCPU 0 "
check "vCPU 1.0 pCPU 2 "

# Error paths.
check "Error: Invalid command."
check "Error: invalid VM id (valid: 0-1)."

# Backspace left the buffer holding exactly "vm_console 1", so focus moved
# and the command immediately handed the physical console to VM1.
check "[hv] console: VM1"
check_absent "post_attach_probe"
# Ctrl-T re-entered the shell, and the second vm_list shows VM1 focused.
check "   1    2-3  on      *"
# past a full ring, VM1's input was dropped and counted, not stalled.
check "  VM1 console input dropped: 63"
# VM1 printed while VM0 had the focus: whole lines, "[vm1] " first.
check "[vm1] SVM: hello from VM1"

# The escape key is consumed by the drain loop, never echoed and never
# delivered to a guest (hv_shell.h's contract).
check_absent "hv> hv> hv>"

# The second run: VM1 halted, vm_console 1 refused, VM0 keeps the focus.
FIRST="${OUTPUT}"
OUTPUT="${HALTED}"
check "   1    2-3  halted"
check "Error: VM1 is halted."
check_absent "[hv] console: VM1"
# Both vm_lists show VM0 focused: the second runs only if the refusal
# left us in the shell with the focus unchanged.
if [ "$(echo "${OUTPUT}" | grep -cF "   0    0-1  on      *")" -eq 2 ]; then
    printf "PASS: VM0 still focused after the refusal\n"
else
    printf "FAIL: VM0 not focused in both vm_lists\n"
    FAILURES=$((FAILURES + 1))
fi

if [ "${FAILURES}" -gt 0 ]; then
    printf "\n--- QEMU output ---\n%s\n--- halted run ---\n%s\n---\n" "${FIRST}" "${HALTED}"
    exit 1
fi

printf "ALL PASS\n"
