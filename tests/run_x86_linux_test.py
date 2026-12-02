#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""x86 Linux gate (HV-054): two SMP Linux VMs, console focus, IPI wake, guest reset."""
import argparse
import os
import re
import sys
import time

sys.dont_write_bytecode = True          # no __pycache__ in the tree from this import
from run_linux_xvm_test import Qemu    # noqa: E402

# Images staged by QEMU's loader at each VM's ram_pa + the builder's GPAs
# (board.h, x86_boot.h): bzImage at 64 MB, initramfs at 128 MB.
STAGE = {0: (0x44000000, 0x48000000), 1: (0x84000000, 0x88000000)}
FORBIDDEN = r"FW_BUG|APIC ID mismatch|failed to report alive|unchecked MSR"
# Linux skips the IPI when CPU1 is awake already (49 of 50 seen), so 90%.
IPI_RUNS, IPI_MIN, IPI_SECS = 50, 45, 10


def res_counts(text):
    """CPU0 and CPU1 rescheduling-interrupt counts, before and after."""
    rows = re.findall(r"^\s*RES:\s+(\d+)\s+(\d+)\s+Rescheduling interrupts\s*$", text, re.M)
    if len(rows) != 2:
        raise AssertionError(f"want two RES rows: {text!r}")
    return [tuple(map(int, r)) for r in rows]


def self_test():
    rows = res_counts(" RES:  14  15   Rescheduling interrupts\n"
                      "[hv] x\n RES:  18  67   Rescheduling interrupts\nsecs=1\n")
    assert rows == [(14, 15), (18, 67)]
    for bad in ("", " RES:  14  15   Rescheduling interrupts\n", "RES: 1 Rescheduling interrupts\n"):
        try:
            res_counts(bad)
        except AssertionError:
            pass
        else:
            raise AssertionError("accepted invalid RES rows")
    print("x86 parser self-test PASS")


def qemu_argv():
    argv = ["qemu-system-x86_64", "-accel", "tcg", "-cpu", "qemu64,+svm,+npt,-hypervisor,+xsave",
            "-m", "3G", "-smp", "6", "-nodefaults", "-no-reboot", "-display", "none",
            "-serial", "stdio"]
    for vm, (bz, rd) in STAGE.items():
        for f, addr in ((os.environ["X86_LINUX_IMAGE"], bz), (os.environ["X86_LINUX_INITRD"], rd)):
            argv += ["-device", f"loader,file={f},addr={addr:#x},force-raw=on"]
    return argv + ["-kernel", os.environ["X86_HV_ELF"]]


def topology(q, vm1):
    """vm_list: VM0 on pCPU0-1, VM1 on 2-3, post-launched VM2 on 4-5 (board.h)."""
    q.enter_shell()
    q.send("vm_list\n")
    q.wait(r"^\s*0\s+0-1\s+on(?:\s+\*)?\n")
    q.wait(r"^\s*1\s+2-3\s+" + vm1 + r"(?:\s+\*)?\n")
    q.wait(r"^\s*2\s+4-5\s+halted(?:\s+\*)?\n")
    q.wait(r"hv> ")


def cmd(q, command, timeout=20):
    # A hypervisor printk, or a whole line of the VM without focus
    # ("[vmN] ..."), can land between the command's lines.
    out = q.command(command, timeout)
    return "\n".join(l for l in out.splitlines() if not re.match(r"\[(hv|vm\d+)\] ", l))


def check_vm(q, vm, ver=None):
    q.focus(vm)
    # Bytes typed before the shell reads the console are lost, and half a
    # command can leave it waiting for a quote: type nothing but newlines
    # until a prompt answers one.
    end = time.monotonic() + 120
    while True:
        q.send("\n")
        try:
            q.wait(r"^[^\n]*# $", 2)
            break
        except TimeoutError:
            if time.monotonic() >= end:
                raise
    # Kernel messages would land inside command replies: the checks read
    # them with dmesg instead.
    cmd(q, "busybox dmesg -n 1")
    cmdline = cmd(q, "cat /proc/cmdline")
    assert f"hv.vm={vm}" in cmdline.split(), f"wrong console focus: {cmdline!r}"
    assert cmd(q, "cat /sys/devices/system/cpu/online").strip() == "0-1"
    assert cmd(q, "busybox dmesg | busybox grep -c 'smp: Brought up 1 node, 2 CPUs'").strip() == "1"
    # Boot time on the VM's own clock (VM1 waits for VM0's checks first).
    init = re.search(r"\[\s*([\d.]+)\] Run /init",
                     cmd(q, "busybox dmesg | busybox grep 'Run /init'"))
    assert init, "no 'Run /init' in dmesg"
    up = float(init.group(1))
    # XL-020: a kernel-mode VMMCALL; only the Service VM may query VM2.
    cmd(q, "busybox insmod /lib/hcver.ko")
    hcv = re.search(r"hcver: version rc=(-?\d+) ver=(0x[0-9a-f]+) "
                    r"query\(vm2\) rc=(-?\d+) state=(0x[0-9a-f]+)",
                    cmd(q, "busybox dmesg | busybox grep hcver:"))
    assert hcv and hcv.group(1) == "0" and ver in (None, hcv.group(2)), hcv
    # VM0 sees VM2 as id 2, EMPTY, nothing online (hc_vm_query); VM1 may not ask.
    assert (hcv.group(3), hcv.group(4)) == (("0", "0x2") if vm == 0 else ("-2", "0x0")), hcv.group(0)
    bad = cmd(q, f"busybox dmesg | busybox grep -E '{FORBIDDEN}'; true").strip()
    assert bad == "", bad
    # A lost IPI wake would still finish (the AP's own timer wakes it), only
    # slowly: count the rescheduling IPIs and bound the time.
    out = cmd(q, "busybox grep RES /proc/interrupts; t0=$(busybox date +%s); i=0; "
                 f"while [ $i -lt {IPI_RUNS} ]; do busybox taskset -c 1 busybox true; i=$((i+1)); done; "
                 "t1=$(busybox date +%s); busybox grep RES /proc/interrupts; echo secs=$((t1-t0))",
              timeout=IPI_SECS + 30)
    before, after = res_counts(out)
    secs = int(re.search(r"^secs=(\d+)$", out, re.M).group(1))
    assert after[1] - before[1] >= IPI_MIN and secs <= IPI_SECS, (before, after, secs)
    print(f"VM{vm}: /init at {up:.1f} s; CPU1 RES {before[1]} -> {after[1]} "
          f"in {secs} s; hcver {hcv.group(2)} query(vm2) rc={hcv.group(3)}", flush=True)
    return hcv.group(2)


def run(log):
    q = Qemu(log, qemu_argv(), dict(os.environ))
    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 30)
        topology(q, "on")
        ver = check_vm(q, 0)
        check_vm(q, 1, ver)              # the same ABI version word in both
        for vm in (0, 1):
            # No ^: a hypervisor line can land inside a guest's line.
            assert re.search(rf"\[hv\] SVM: VM{vm} SIPI vCPU1 at 0x", q.transcript), vm
        # Linux's reboot writes the FADT's RESET_REG (port 0xCF9): VM1
        # stops, VM0 keeps running.
        q.focus(1)
        q.send("busybox reboot -f\n")
        q.wait(r"\[hv\] SVM: VM1 reset \(port 0xcf9\) - stopping all vCPUs\n", 30)
        topology(q, "halted")
        q.focus(0)
        assert "hv.vm=0" in cmd(q, "cat /proc/cmdline").split()
        assert not re.search(r"Kernel panic|\[hv\] BUG|parked|EXCEPTION", q.transcript), \
            "failure in log"
        print("x86 Linux PASS", flush=True)
    finally:
        q.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--log", default="build/x86-linux-gate.log")
    args = parser.parse_args()
    if args.self_test:
        self_test()
    else:
        run(args.log)
