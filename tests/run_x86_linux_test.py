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
FORBIDDEN = r"FW_BUG|APIC ID mismatch|failed to report alive|unchecked MSR|ACPI (BIOS )?Error"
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
    assert upcall_count(" 24:          2          1   IO-APIC  23-edge      hsm-upcall".strip()) == 3
    for bad in ("24: 0 0 IO-APIC 4-edge hsm-upcall", "24: 0 0 IO-APIC 23-fasteoi hsm-upcall"):
        try:
            upcall_count(bad)
        except AssertionError:
            pass
        else:
            raise AssertionError("accepted invalid hsm-upcall row")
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


def prompt(q):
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


def check_vm(q, vm, ver=None):
    q.focus(vm)
    prompt(q)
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


def upcall_count(row):
    """The hsm-upcall row of /proc/interrupts (2 CPUs): its total count."""
    assert re.fullmatch(r"\d+:\s+\d+\s+\d+\s+IO-APIC\s+23-edge\s+hsm-upcall", row), row
    return sum(int(n) for n in row.split()[1:3])


def upcall_line(q):
    """VM0's hsm-upcall row: (total count, the row)."""
    row = cmd(q, "busybox grep hsm-upcall /proc/interrupts").strip()
    return upcall_count(row), row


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
        # HSM-007/AMD: the Service VM's HSM loads (HC_VERSION's major
        # matches), finds its upcall line in the DSDT (the event fd needs
        # it) and queries through VMMCALL.
        q.focus(0)
        cmd(q, "busybox insmod /lib/hsm.ko")
        assert re.search(r"^hsm ", cmd(q, "cat /proc/modules"), re.M), "hsm not loaded"
        ev = cmd(q, "/hsm_test 0 evfd").strip()
        assert ev == "HSM: vm0 evfd range -22 none -22 set 0 again -16 other -1 drop 0", ev
        # DM-004/AMD: the HSM's default checks (as on arm64) end by starting
        # the io_req consumer on VM1's io_req page, which the Service VM
        # now reaches at BOARD_IO_REQ_IPA; VM1 is static, so none of its
        # ports is forwarded (DM-012/AMD forwards a DM-launched VM's).
        out = cmd(q, "/hsm_test 0").strip()
        assert out == ("HSM: vm0 version 1.3\nHSM: vm0 query self ok\n"
                       "HSM: vm0 query peer ok\nHSM: vm0 pause/resume ok\n"
                       "HSM: vm0 negative ok\nHSM: vm0 io_req start"), out
        assert cmd(q, "/hsm_test 0 stop").strip() == "HSM: vm0 io_req handled 0"
        up0, _ = upcall_line(q)
        # Linux's reboot writes the FADT's RESET_REG (port 0xCF9): VM1
        # stops, VM0 keeps running. HV-047: the hypervisor puts VM1's
        # staged images back and reboots it to a shell of its own.
        q.focus(1)
        t0 = time.monotonic()
        q.send("busybox reboot -f\n")
        q.wait(r"\[hv\] SVM: VM1 reset \(port 0xcf9\) - stopping all vCPUs\n", 30)
        q.wait(r"\[hv\] VM1 rebooted from its boot image \(0\)\n", 30)
        prompt(q)
        cmd(q, "busybox dmesg -n 1")     # as check_vm: no kernel lines in replies
        assert "hv.vm=1" in cmd(q, "cat /proc/cmdline").split()
        bad = cmd(q, f"busybox dmesg | busybox grep -E '{FORBIDDEN}'; true").strip()
        assert bad == "", bad            # the second boot is as clean as the first
        print(f"HV-047: VM1 reboot -> reloaded by the hypervisor, shell back in "
              f"{time.monotonic() - t0:.1f} s", flush=True)
        topology(q, "on")
        q.focus(0)
        assert "hv.vm=0" in cmd(q, "cat /proc/cmdline").split()
        # VM1's reset posted a lifeline event: an edge on VM0's GSI 23.
        up1, row = upcall_line(q)
        assert up1 > up0, (up0, row)
        print(f"VM0: hsm loaded; upcalls {up0} -> {up1} on VM1's reset", flush=True)
        up2, _ = upcall_line(q)
        # DM-002/AMD: VM0's DM boots Linux in the post-launched VM2 -- the
        # same bzImage and the image's initramfs without /guest, laid out
        # by x86_boot_build in the DM's 128 MB -- at the kernel's 16 MB, and
        # VM2's /init runs on both CPUs (its shell and checks: HV-056).
        # DM-006/AMD: with a virtio-pci console (slot 1) and a 64-sector
        # disk (slot 2) whose first sector starts HYPRDISK.
        cmd(q, "{ printf HYPRDISK; busybox head -c 32760 /dev/zero; } > /tmp/vda.img")
        cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
               "--vcon --vblk /tmp/vda.img > /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
        q.wait(r"SVM: launching VMID=3 entry=0x1000000\n", 30)    # no ^: after a prompt
        q.wait(r"\[vm2\] x86 guest up: 2 cpu", 120)
        assert re.search(r"\[vm2\] .*Linux version", q.transcript), "no kernel log from VM2"
        # DM-014/AMD: VM2's tables (PCI0, _S5, the sleep registers) parse.
        vm2 = "\n".join(re.findall(r"^\[vm2\] .*$", q.transcript, re.M))
        assert not re.search(FORBIDDEN, vm2), "VM2's kernel log"
        assert re.search(r"root bus resource \[mem 0xc0000000-0xfebfffff window\]", vm2), \
            "VM2's PCI0 window"
        # DM-012/AMD: VM2's ports the hypervisor does not claim reach the DM
        # as io_reqs (each an upcall edge on VM0's GSI 23): Linux finds
        # configuration mechanism #1 at CF8 / CFC and the DM's host bridge.
        assert "PCI: Using configuration type 1 for base access" in vm2, "VM2's CF8 probe"
        assert re.search(r"pci 0000:00:00\.0: \[1275:1275\] type 00 class 0x060000", vm2), \
            "VM2's host bridge"
        # DM-006/AMD: the DM's devices at slots 1 and 2, modern virtio-pci
        # (device 0x1040 + ID) whose BAR is forwarded MMIO in the PCI hole,
        # INTA routed by PCI0's _PRT: slot 1 -> GSI 17, slot 2 -> GSI 18.
        assert re.search(r"pci 0000:00:01\.0: \[1af4:1043\] type 00 class 0x078000", vm2), \
            "VM2's virtio console"
        assert re.search(r"pci 0000:00:02\.0: \[1af4:1042\] type 00 class 0x018000", vm2), \
            "VM2's virtio disk"
        assert re.search(r"virtio_blk virtio1: \[vda\] 64 512-byte logical blocks", vm2), \
            "VM2's vda"
        q.focus(2)
        prompt(q)
        # The focused VM's printk is unprefixed and can land mid-line in a
        # command's output: keep it off VM2's console (dmesg still has it).
        cmd(q, "busybox dmesg -n 1")
        hvc = cmd(q, "{ busybox stty raw -echo; (busybox sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                     "busybox timeout 10 busybox head -n1; } < /dev/hvc0").strip()
        assert hvc == "hvc-echo-ok", hvc
        disk = cmd(q, "busybox head -c 8 /dev/vda; echo; printf WRITEOK | "
                      "busybox dd of=/dev/vda bs=512 seek=1 conv=fsync 2>/dev/null; echo rc=$?")
        assert disk.split() == ["HYPRDISK", "rc=0"], disk
        ints = cmd(q, "busybox grep virtio /proc/interrupts")
        for gsi, dev in ((17, "virtio0"), (18, "virtio1")):
            # Linux's IRQ number is its own; "17-fasteoi" is the IO-APIC pin.
            row = re.search(rf"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+{gsi}-fasteoi\s+{dev}$",
                            ints, re.M)
            assert row and int(row.group(1)) + int(row.group(2)) > 0, ints
        q.focus(0)
        up3, row = upcall_line(q)
        assert up3 > up2, (up2, row)
        # Its power-off writes SLP_TYP 5 to SLEEP_CONTROL_REG: the hypervisor
        # stops it, the DM sees GUEST_OFF, destroys it and exits 0 -- the
        # shell that started the DM waits for it.
        q.focus(2)
        prompt(q)
        q.send("busybox poweroff -f\n")
        q.wait(r"\[hv\] SVM: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        dm = cmd(q, "p=$(cat /tmp/dm2.pid); wait $p; echo rc=$?; cat /tmp/dm2.log", 30)
        assert re.search(r"^dm: vm2 started, kernel \d+ bytes \(\d+ in memory\), "
                         r"ramdisk \d+ bytes$", dm, re.M), dm
        assert "dm: vm2 powered off" in dm and "dm: vm2 destroyed" in dm, dm
        assert dm.startswith("rc=0\n"), dm
        # The echo went out and came back; the disk saw reads and the write.
        con = re.search(r"^dm: vm2 hvc0 tx (\d+) rx (\d+)$", dm, re.M)
        assert con and int(con.group(1)) >= 12 and con.group(2) == con.group(1), dm
        blk = re.search(r"^dm: vm2 vda reads (\d+) writes (\d+) flushes \d+ errors 0$", dm, re.M)
        assert blk and int(blk.group(1)) > 0 and int(blk.group(2)) > 0, dm
        assert cmd(q, "busybox dd if=/tmp/vda.img bs=1 skip=512 count=7 2>/dev/null; echo").strip() == "WRITEOK"
        # Only CF8-CFF and the PCI hole are forwarded, and the DM claims all of it.
        io = re.search(r"^dm: vm2 stopped, io_req (\d+) unhandled 0 hsm (\d+)$", dm, re.M)
        assert io and int(io.group(1)) > 0 and io.group(2) == io.group(1), dm
        # The DM's own stop: a second VM2 in the slot, SIGINT while it runs.
        cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
               "> /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
        q.wait(r"\[vm2\] [^\n]*Linux version", 60)     # started: past the loading
        dm = cmd(q, "p=$(cat /tmp/dm2.pid); kill -INT $p; wait $p; echo rc=$?; cat /tmp/dm2.log", 30)
        assert dm.startswith("rc=0\n") and "dm: vm2 started" in dm and "dm: vm2 destroyed" in dm, dm
        topology(q, "on")                # VM1 rebooted above; "destroyed" is VM2's real check
        print(f"VM0: the DM booted VM2 to its /init (PCI host bridge over CF8/CFC; "
              f"virtio-pci hvc0 echo and vda read/write, INTx on GSI 17/18; "
              f"io_req {io.group(1)}, upcalls {up2} -> {up3}); "
              "its power-off ended it; a second one stopped on SIGINT", flush=True)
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
