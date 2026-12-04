#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""x86 Linux gate (HV-054): two SMP Linux VMs, console focus, IPI wake, guest reset."""
import argparse
import os
import re
import sys
import time

sys.dont_write_bytecode = True          # no __pycache__ in the tree from this import
from run_linux_xvm_test import Qemu, hex_records, trace_format  # noqa: E402

# Images staged by QEMU's loader at each VM's ram_pa + the builder's GPAs
# (board.h, x86_boot.h): bzImage at 64 MB, initramfs at 128 MB.
STAGE = {0: (0x44000000, 0x48000000), 1: (0x84000000, 0x88000000)}
FORBIDDEN = r"FW_BUG|APIC ID mismatch|failed to report alive|unchecked MSR|ACPI (BIOS )?Error"
# Linux skips the IPI when CPU1 is awake already (49 of 50 seen), so 90%.
IPI_RUNS, IPI_MIN, IPI_SECS = 50, 45, 10
PCPUS = 6                   # board.mk: one trace and one log buffer each (HSM-011)
SHM = "/dev/shm/hyper-shm"  # DM-016: the Service VM side of VM2's ivshmem
IVSHMEM = "/sys/bus/pci/devices/0000:00:04.0"   # after the three virtio-pci slots
RNG = "/sys/bus/pci/devices/0000:00:03.0"       # DM-019: virtio-rng, INTA on GSI 19
VIRTIO_PCI_NOTIFY = 0x3000  # virtio_pci.h: the doorbells' offset in BAR4
# The x86 probes (trace.h): SVM's exit dispatch, the physical interrupt
# dispatch (x86_irq, as arm64's) and the common hypercall entry.
TRACE_EVENTS = {0x10, 0x10001, 0x10012}
SVM_EXIT_INTR, SVM_EXIT_NPF = 0x60, 0x400


def trace_pairs(text):
    """{(event, e)} from the awk below: one "event:e" (hex) per line."""
    pairs = re.findall(r"^([0-9a-f]{12}):([0-9a-f]{16})$", text, re.M)
    assert pairs, text
    return {(int(ev, 16), int(e, 16)) for ev, e in pairs}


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
    assert trace_pairs("000000000010:0000000000000060\n[hv] x\n000000010012:0000000000000000\n") \
        == {(0x10, 0x60), (0x10012, 0)}
    for bad in ("", "10:60\n", "grep x\n"):
        try:
            trace_pairs(bad)
        except AssertionError:
            pass
        else:
            raise AssertionError("accepted invalid trace pairs")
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
        # HSM-011 on x86: the HSM registered a trace and a log buffer on
        # each of the hypervisor's pCPUs (VM0 has two vCPUs; it probes).
        bufs = cmd(q, f"busybox dmesg | busybox grep -c 'hsm: trace/log buffers on {PCPUS} pCPUs'; "
                      "busybox ls /dev | busybox grep -E '^acrn_(trace|hvlog)_' | busybox sort").split()
        assert bufs == ["1"] + [f"acrn_hvlog_{c}" for c in range(PCPUS)] + \
            [f"acrn_trace_{c}" for c in range(PCPUS)], bufs
        ev = cmd(q, "/hsm_test 0 evfd").strip()
        assert ev == "HSM: vm0 evfd range -22 none -22 set 0 again -16 other -1 drop 0", ev
        # HSM-010 on x86, as on arm64: the ioeventfd / irqfd refusals on VM 3
        # (none here either); the tool exits holding seven ioeventfds and a
        # LEVEL irqfd, and the close drops them.
        iofd = [l for l in cmd(q, "/hsm_test 0 iofd").splitlines() if l.startswith("HSM: ")]
        assert iofd == [
            "HSM: vm0 ioeventfd range -22 len -22 align -22 wide -22 pio -22 notfd -22 set 0 "
            "dup -17 any -17 fill 7 full -28 other -2 otherfd -2 otherlen -2 drop 0 again -2",
            "HSM: vm0 irqfd range -22 badfd -9 flags -22 set 0 dup -16 drop 0 again -2",
        ], iofd
        gone = cmd(q, "busybox dmesg | busybox grep -cE 'hsm: vm3 ioeventfd 0xb000050/4 data 0x[0-7] "
                      "signalled 0$'; busybox dmesg | busybox grep -c 'hsm: vm3 irqfd line 100 injected 0$'")
        assert gone.split()[-2:] == ["8", "2"], gone     # dropped by hand or by the close
        print("HSM-010/AMD: " + "; ".join(l[len("HSM: vm0 "):] for l in iofd) +
              "; the close dropped 7 ioeventfds and the irqfd", flush=True)
        # DM-004/AMD: the HSM's default checks (as on arm64) end by starting
        # the io_req consumer on VM1's io_req page, which the Service VM
        # now reaches at BOARD_IO_REQ_IPA; VM1 is static, so none of its
        # ports is forwarded (DM-012/AMD forwards a DM-launched VM's).
        out = cmd(q, "/hsm_test 0").strip()
        assert out == ("HSM: vm0 version 1.6\nHSM: vm0 query self ok\n"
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
        # HSM-011: the log collector runs through VM2's life (checked after
        # its power-off). DM-016: VM2's ivshmem memory is this VM's 1 MiB
        # /dev/shm/hyper-shm, there before the DM opens it, starting HYPERSHM.
        cmd(q, "busybox mkdir -p /tmp/hvlog && "
               "(hyper-trace 0 /tmp/hvlog /dev/acrn_hvlog_* > /tmp/hvlog.err 2>&1 &)")
        shm = cmd(q, "busybox mkdir -p /dev/shm && busybox mount -t tmpfs shm /dev/shm && "
                     f"busybox dd if=/dev/zero of={SHM} bs=4096 count=256 2>/dev/null && "
                     f"printf HYPERSHM | busybox dd of={SHM} conv=notrunc 2>/dev/null && echo shm-ok")
        assert shm.strip() == "shm-ok", shm
        cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
               "--vcon --vblk /tmp/vda.img --vrnd --ivshmem hyper-shm,0x100000 "
               "> /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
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
        # DM-019 / DM-016 on x86: virtio-rng at slot 3 (QEMU's class
        # 0xff0000) and ivshmem-plain after it, at slot 4.
        assert re.search(r"pci 0000:00:03\.0: \[1af4:1044\] type 00 class 0xff0000", vm2), \
            "VM2's virtio rng"
        assert re.search(r"pci 0000:00:04\.0: \[1af4:1110\] type 00 class 0x050000", vm2), \
            "VM2's ivshmem"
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
        # DM-019 on x86: VM2's hwrng (built in) is the DM's virtio-rng, fed
        # from the Service VM's /dev/urandom. Two 4 KiB reads: full length,
        # different, and most of the 256 byte values (a fill has one).
        rng = cmd(q, "cat /sys/class/misc/hw_random/rng_current && "
                     "busybox head -c 4096 /dev/hwrng > /tmp/r1 && busybox head -c 4096 /dev/hwrng > /tmp/r2 && "
                     "busybox wc -c < /tmp/r1 && { busybox cmp -s /tmp/r1 /tmp/r2 && echo same || echo differ; } && "
                     "busybox od -An -tx1 -v /tmp/r1 | busybox tr -s ' ' '\\n' | busybox sort -u | "
                     "busybox grep -c .", 30).split()
        assert len(rng) == 4 and re.fullmatch(r"virtio_rng\.\d+", rng[0]) and \
            rng[1:3] == ["4096", "differ"] and int(rng[3]) >= 200, rng
        # HSM-010/AMD: where VM2 has the rng's BAR4 -- its doorbells.
        bar4 = cmd(q, f"busybox sed -n 5p {RNG}/resource").split()
        assert len(bar4) == 3 and int(bar4[0], 16) > 0, bar4
        doorbell = int(bar4[0], 16) + VIRTIO_PCI_NOTIFY
        # DM-016 on x86: ivshmem-plain -- 1af4:1110, class 0500, BAR0 the
        # 256-byte registers, BAR2 the 1 MiB 64-bit memory -- reached from
        # user space through sysfs; both BARs are trapped to the DM and
        # resource_peek does one MOV, a form the MMIO decoder emulates.
        dev = IVSHMEM
        ids = cmd(q, f"echo 1 > {dev}/enable && cat {dev}/vendor {dev}/device {dev}/class && "
                     f"busybox head -3 {dev}/resource").split()
        bars = [int(v, 16) for v in ids[3:]]
        assert ids[:3] == ["0x1af4", "0x1110", "0x050000"] and bars[1] - bars[0] + 1 == 0x100 and \
            bars[3:6] == [0, 0, 0] and bars[7] - bars[6] + 1 == 0x100000 and \
            bars[8] & 0x00100000, ids                   # IORESOURCE_MEM_64
        regs = cmd(q, f"for o in 0 4 8 12; do /resource_peek {dev}/resource0 4 $o; done").split()
        assert regs == ["0x0", "0x0", "0x0", "0xffffffff"], regs
        r2 = f"/resource_peek {dev}/resource2"
        seen = cmd(q, f"{r2} 4 0 && {r2} 4 4 && {r2} 8 0").split()
        assert seen == ["0x45505948", "0x4d485352", "0x4d48535245505948"], seen    # "HYPERSHM"
        q.focus(0)
        cmd(q, f"printf LIVE | busybox dd of={SHM} bs=1 seek=524288 conv=notrunc 2>/dev/null")
        q.focus(2)
        live = cmd(q, f"{r2} 4 0x80000 && {r2} 4 0xffffc 0xc0ffee02 && "
                      f"{r2} 8 0x100 0x1122334455667788").split()
        assert live == ["0x4556494c"], live                                      # "LIVE"
        q.focus(0)
        reply = cmd(q, f"busybox od -An -tx4 -j1048572 -N4 {SHM} && "
                       f"busybox od -An -tx8 -j256 -N8 {SHM}").split()
        assert reply == ["c0ffee02", "1122334455667788"], reply
        q.focus(2)
        ints = cmd(q, "busybox grep virtio /proc/interrupts")
        for gsi, dev in ((17, "virtio0"), (18, "virtio1"), (19, "virtio2")):
            # Linux's IRQ number is its own; "17-fasteoi" is the IO-APIC pin.
            row = re.search(rf"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+{gsi}-fasteoi\s+{dev}$",
                            ints, re.M)
            assert row and int(row.group(1)) + int(row.group(2)) > 0, ints
        q.focus(0)
        up3, row = upcall_line(q)
        assert up3 > up2, (up2, row)
        # HSM-011 on x86: the collector reads every pCPU's trace buffer for
        # 2 s, one reader each, while VM1 and VM2 sit at their shells. The
        # first and last 64 records of each file go through the formatting
        # script's parser (known events, the file's pCPU, timestamps never
        # going back); the whole file's distinct (event, e) pairs hold all three
        # x86 events, the physical-interrupt exit among the exit codes.
        tr = cmd(q, "busybox mkdir -p /tmp/trace && hyper-trace 2 /tmp/trace /dev/acrn_trace_* 2>&1", 60)
        took = sorted(re.findall(r"^hyper-trace: acrn_trace_(\d+): (\d+) entries, found full \d+ times$",
                                 tr, re.M), key=lambda t: int(t[0]))
        assert [int(c) for c, _ in took] == list(range(PCPUS)) and \
            all(int(n) > 0 for _, n in took), tr
        pairs = set()
        for c in range(PCPUS):
            f = f"/tmp/trace/acrn_trace_{c}"
            size = int(cmd(q, f"busybox wc -c < {f}").split()[-1])
            head = trace_format.parse(hex_records(cmd(q, f"busybox od -An -tx1 -v -N 2048 {f}")), c)
            tail = trace_format.parse(hex_records(cmd(q, f"busybox tail -c 2048 {f} | busybox od -An -tx1 -v")), c)
            assert size % 32 == 0 and len(head) == len(tail) == 64 and \
                (size < 4096 or head[-1][0] <= tail[0][0]), (c, size)
            # od -tx8: two lines per record, (tsc, header) then (e, f).
            pairs |= trace_pairs(cmd(q, f"busybox od -An -tx8 -v {f} | busybox awk "
                                        "'NR%2==1{h=$2} NR%2==0{print substr(h,5) \":\" $1}' | busybox sort -u"))
        events = {ev for ev, _ in pairs}
        codes = {e for ev, e in pairs if ev == 0x10}
        assert events == TRACE_EVENTS and SVM_EXIT_INTR in codes and max(codes) <= SVM_EXIT_NPF and \
            all(e < 3 for ev, e in pairs if ev == 0x10012), sorted(pairs)
        print("HSM-011/AMD: trace " + ", ".join(f"pCPU{c} {n}" for c, n in took) +
              f" entries in 2 s; first/last 64 per pCPU well-formed, monotonic; events "
              f"{' '.join(hex(e) for e in sorted(events))}, exit codes "
              f"{' '.join(hex(e) for e in sorted(codes))}", flush=True)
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
        # HSM-011 on x86: VM2's power-off message reached a log buffer with
        # ACRN's prefix, and every reader stopped cleanly on SIGTERM.
        err = cmd(q, "busybox killall -TERM hyper-trace; busybox sleep 2; cat /tmp/hvlog.err")
        logs = re.findall(r"^hyper-trace: acrn_hvlog_(\d+): (\d+) entries, found full \d+ times$",
                          err, re.M)
        assert sorted(int(c) for c, _ in logs) == list(range(PCPUS)), err
        off = re.search(r"^\[(\d+)us\]\[cpu=(\d+)\]\[sev=5\]\[seq=(\d+)\]:"
                        r"\[hv\] SVM: VM2 power-off \(S5\) - stopping all vCPUs$",
                        cmd(q, "busybox grep -h 'VM2 power-off' /tmp/hvlog/acrn_hvlog_*"), re.M)
        assert off is not None and int(off.group(2)) in (4, 5), err    # VM2's pCPUs
        print(f"HSM-011/AMD: log {off.group(0)}", flush=True)
        # DM-019: at least the two reads; DM-016: BAR2 reads 4+4+8 (two
        # halves)+4, writes 4+8 (two halves), and the DM saw BAR2 where
        # VM2's sysfs has it.
        rnd = re.search(r"^dm: vm2 rng bytes (\d+) refused 0$", dm, re.M)
        assert rnd and int(rnd.group(1)) >= 2 * 4096, dm
        assert re.search(r"^dm: vm2 ivshmem reads 5 writes 3 refused 0$", dm, re.M), dm
        moved = re.findall(r"^dm: ivshmem-pci-4 BAR2 at .*$", dm, re.M)
        assert moved and moved[-1] == f"dm: ivshmem-pci-4 BAR2 at 0x{bars[6]:x}", (moved, bars)
        print(f"DM-019/AMD: VM2 hwrng {rng[0]} (virtio-pci 00:03.0, GSI 19), two 4 KiB reads "
              f"differ, {rng[3]} distinct byte values; {rnd.group(0)[4:]}", flush=True)
        print(f"DM-016/AMD: VM2 ivshmem 00:04.0 1af4:1110 class 0500, BAR0 256 B, BAR2 1 MiB "
              f"64-bit at 0x{bars[6]:x}; registers 0/0/0, doorbell all ones; read HYPERSHM "
              f"(4 and 8 bytes) and a live LIVE; its 4- and 8-byte replies read back in {SHM}; "
              "vm2 ivshmem reads 5 writes 3 refused 0", flush=True)
        # The echo went out and came back; the disk saw reads and the write.
        con = re.search(r"^dm: vm2 hvc0 tx (\d+) rx (\d+)$", dm, re.M)
        assert con and int(con.group(1)) >= 12 and con.group(2) == con.group(1), dm
        blk = re.search(r"^dm: vm2 vda reads (\d+) writes (\d+) flushes \d+ errors 0$", dm, re.M)
        assert blk and int(blk.group(1)) > 0 and int(blk.group(2)) > 0, dm
        assert cmd(q, "busybox dd if=/tmp/vda.img bs=1 skip=512 count=7 2>/dev/null; echo").strip() == "WRITEOK"
        # HSM-010/AMD: every rng doorbell (2 bytes of queue 0 at BAR4 +
        # 0x3000) was completed in the HSM -- none reached the DM as an
        # io_req -- and every used buffer raised GSI 19 through the LEVEL
        # irqfd. The HSM logs each registration it drops: one per memory
        # decoding toggle of VM2's PCI probe (the doorbells follow the BAR),
        # the last at VM2's destroy; all at the BAR VM2's sysfs has.
        kick = re.search(r"^dm: vm2 rng notify io_req 0 ioeventfd (\d+) irqfd (\d+)$", dm, re.M)
        k2 = cmd(q, "busybox dmesg | busybox grep -E 'hsm: vm2 (ioeventfd|irqfd) '")
        iofds = re.findall(r"hsm: vm2 ioeventfd (.+) signalled (\d+)$", k2, re.M)
        sig = sum(int(n) for _, n in iofds)
        inj = re.findall(r"hsm: vm2 irqfd line 19 injected (\d+)$", k2, re.M)
        assert kick and iofds and all(w == f"{doorbell:#x}/2 data 0x0" for w, _ in iofds) and \
            len(inj) == 1 and 0 < int(kick.group(1)) <= sig and \
            0 < int(inj[0]) <= int(kick.group(2)), (dm, k2)
        # Only CF8-CFF and the PCI hole are forwarded, and the DM claims all
        # of it; the HSM's count also has the doorbells it completed itself.
        io = re.search(r"^dm: vm2 stopped, io_req (\d+) unhandled 0 hsm (\d+)$", dm, re.M)
        assert io and int(io.group(1)) > 0 and int(io.group(2)) == int(io.group(1)) + sig, dm
        print(f"HSM-010/AMD: VM2's rng doorbells ({doorbell:#x}) all through the ioeventfd, "
              f"GSI 19 through the LEVEL irqfd -- {kick.group(0)[4:]}; HSM signalled {sig} "
              f"({len(iofds)} registrations), injected {inj[0]}; {io.group(0)[4:]} "
              f"(hsm = io_req + {sig} kernel-handled)", flush=True)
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
