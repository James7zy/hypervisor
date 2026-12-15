#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""AMD-DM exit gate: the x86 Service VM's DM boots VM2 to a shell.

VM0's hyper-dm creates VM2 through the HSM, loads the bzImage, gives it a
virtio-pci console and an ext2 disk, and handles its reboot and power-off.
The checks: two CPUs, /proc/iomem against the DM's x86 layout, lspci,
INTx counts growing on IO-APIC pins 16-19, ext2 data surviving a reboot,
the DM's reset-and-reload, its destroy on power-off, and console focus
moving between VM0 and VM2. It reports VM2's boot time under TCG.

--vmx: the VMX backend under KVM (nested VMX), the same checks;
on q35 with intel-iommu instead of AMD-Vi.
"""
import argparse
import os
import re
import sys
import time

sys.dont_write_bytecode = True
from run_x86_linux_test import Qemu, qemu_argv, cmd, dm_launch, prompt, wdt_bound, wdt_expire, FORBIDDEN  # noqa: E402
from run_linux_xvm_test import MSIX_CMD, MSIX_OK, msix_check, msix_rows_ok  # noqa: E402

DM = ("hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
      "--vcon --vblk /tmp/vda.img > /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
# RAM to 128 MB in two e820 ranges, the PCI hole up to the
# vIOAPIC, the console's BAR first in it, the disk's next (one 16 KB BAR4 each).
IOMEM = [r"^\s*00001000-0009fbff : System RAM$", r"^0009fc00-000fffff : Reserved$",
         r"^\s*00100000-07ffffff : System RAM$",
         r"^c0000000-febfffff : PCI Bus 0000:00$", r"^\s+c0000000-c0003fff : 0000:00:01\.0$",
         r"^\s+c0004000-c0007fff : 0000:00:02\.0$", r"^fec00000-fec003ff : IOAPIC 0$",
         r"^\s+febff000-febff00f : 0000:00:1e\.0$"]     # the hypervisor's
LSPCI = ["00:00.0 Class 0600: 1275:1275", "00:01.0 Class 0780: 1af4:1043 virtio-pci",
         "00:02.0 Class 0180: 1af4:1042 virtio-pci", "00:1e.0 Class 0880: 8086:25ab i6300ESB timer"]
# a real-time VM2 given the host's edu (0:6.0, PT_MACHINE): no
# PCI bus of the DM's; the hypervisor's two functions on its PCI0.
RT_DM = ("hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
         "--cpu_affinity 3,2 --rtvm --pt 0x30 > /tmp/dm4.log 2>&1 & echo $! > /tmp/dm4.pid")
RT_LSPCI = ["00:06.0 Class 00ff: 1234:11e8", "00:1e.0 Class 0880: 8086:25ab i6300ESB timer"]
# MSI-X: another real-time VM2, given the e1000e (0:7.0).
RT_DM_MSIX = RT_DM.replace("--pt 0x30", "--pt 0x38").replace("dm4", "dm5")
EDU = "/sys/bus/pci/devices/0000:00:06.0"
# pt DMA and INTx: VM2's edu copies through its own RAM and is refused the
# Service VM's kernel (BOARD_LINUX_IMAGE_PA), each of its 4 transfers
# raising INTA -- host GSI 22 (q35, slot 6), VM2's GSI 18 (its _PRT).
EDU_DMA = "busybox insmod /lib/edu_dma.ko outside=0x41000000; busybox dmesg | busybox grep edu_dma:; " \
          "busybox grep edu_dma /proc/interrupts"
EDU_DMA_OK = ["edu_dma: 0000:00:06.0 irq {}", "edu_dma: own RAM copy ok",
              "edu_dma: outside 0x41000000 blocked", "edu_dma: 4 interrupts"]
# the same driver again once the DM has exited, on edu's MSI: the
# hypervisor emulates the capability and remaps the message, with no DM
# (AMD-Vi: through edu's interrupt table; VT-d: an IRTE checked against
# edu's BDF).
EDU_MSI = "busybox rmmod edu_dma; busybox dmesg -c > /dev/null; " \
          "busybox insmod /lib/edu_dma.ko outside=0x41000000 msi=1; " \
          "busybox dmesg | busybox grep edu_dma:; busybox grep edu_dma /proc/interrupts"


def edu_lines(text):
    return [l for l in re.findall(r"(edu_dma: .*\S)\s*$", text, re.M) if "taints kernel" not in l]


def edu_msi(text):
    """(edu_dma's lines, total of its PCI-MSI /proc/interrupts row or None)."""
    row = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+PCI-MSI\S*\s+\S+-edge\s+edu_dma$", text, re.M)
    return edu_lines(text), (int(row.group(1)) + int(row.group(2)) if row else None)


def edu_dma(text):
    """(edu_dma's lines, IO-APIC pin and total of its /proc/interrupts row)."""
    lines = edu_lines(text)
    row = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+(\d+)-fasteoi\s+edu_dma$", text, re.M)
    return lines, (int(row.group(3)), int(row.group(1)) + int(row.group(2))) if row else None


def irq_counts(text):
    """{(pin, device): total} for the virtio rows of /proc/interrupts (2 CPUs)."""
    rows = re.findall(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+(1[6-9])-fasteoi\s+(virtio\d)$",
                      text, re.M)
    return {(int(p), d): int(a) + int(b) for a, b, p, d in rows}


def iomem_ok(text):
    """Every expected range present; no RAM past 128 MB."""
    ram = re.findall(r"^\s*([0-9a-f]+)-([0-9a-f]+) : System RAM$", text, re.M)
    return all(re.search(p, text, re.M) for p in IOMEM) and \
        all(int(end, 16) < 0x08000000 for _, end in ram)


def self_test():
    ints = (" 25:          1          0   IO-APIC  17-fasteoi   virtio0\n"
            " 26:          0          5   IO-APIC  18-fasteoi   virtio1\n"
            " 24:          3          1   IO-APIC  23-edge      hsm-upcall\n")
    assert irq_counts(ints) == {(17, "virtio0"): 1, (18, "virtio1"): 5}
    good = ("00000000-00000fff : Reserved\n00001000-0009fbff : System RAM\n"
            "0009fc00-000fffff : Reserved\n"
            "00100000-07ffffff : System RAM\n  01000000-01ffffff : Kernel code\n"
            "c0000000-febfffff : PCI Bus 0000:00\n  c0000000-c0003fff : 0000:00:01.0\n"
            "    c0000000-c0003fff : virtio-pci-modern\n  c0004000-c0007fff : 0000:00:02.0\n"
            "  febff000-febff00f : 0000:00:1e.0\n    febff000-febff00f : i6300ESB timer\n"
            "fec00000-fec003ff : IOAPIC 0\n")
    assert iomem_ok(good)
    assert not iomem_ok(good + "08000000-0fffffff : System RAM\n")
    assert not iomem_ok(good.replace("PCI Bus 0000:00", "PCI Bus 0000:01"))
    assert not iomem_ok(good.replace("0009fc00-000fffff : Reserved", "0009fc00-000fffff : System RAM"))
    assert not iomem_ok(good.replace("  c0004000-c0007fff : 0000:00:02.0\n", ""))
    assert irq_counts(" 25: 1 0 IO-APIC 20-fasteoi virtio0\n 26: 1 0 0 IO-APIC 17-fasteoi virtio1\n") == {}
    dma = ("[    9.0] edu_dma: loading out-of-tree module taints kernel.\n"
           "[    9.1] edu_dma: 0000:00:06.0 irq 26\n[    9.3] edu_dma: own RAM copy ok\n"
           "[    9.5] edu_dma: outside 0x41000000 blocked\n[    9.5] edu_dma: 4 interrupts\n"
           " 11:          3          1   IO-APIC  18-fasteoi   edu_dma\n")
    assert edu_dma(dma) == ([l.format(26) for l in EDU_DMA_OK], (18, 4))
    assert edu_dma(dma.replace("18-fasteoi", "18-edge"))[1] is None
    msi = ("[    9.1] edu_dma: 0000:00:06.0 irq 27\n[    9.3] edu_dma: own RAM copy ok\n"
           "[    9.5] edu_dma: outside 0x41000000 blocked\n[    9.5] edu_dma: 4 interrupts\n"
           " 27:          0          4  PCI-MSI-0000:00:06.0    0-edge      edu_dma\n")
    assert edu_msi(msi) == (["edu_dma: 0000:00:06.0 irq 27"] + EDU_DMA_OK[1:], 4)
    assert edu_msi(msi.replace("PCI-MSI-0000:00:06.0", "IO-APIC  18"))[1] is None
    print("x86 DM parser self-test PASS")


def edu_rw(q, val):
    """VM2 reads 0:6.0's ID through configuration space, then its BAR0: the
    identification register and the liveness one (it answers ~val)."""
    out = cmd(q, f"busybox od -An -tx4 -N4 {EDU}/config; /resource_peek {EDU}/resource0 4 0; "
                 f"/resource_peek {EDU}/resource0 4 4 {val:#x}; /resource_peek {EDU}/resource0 4 4").split()
    assert out == ["11e81234", "0x10000ed", f"{~val & 0xffffffff:#x}"], out
    return out


def vm2_shell(q, t0, prefix):
    """Wait for VM2's /init, take the focus, quiet its printk; seconds to /init.

    `prefix` is "[vm2] " unless VM2 already has the focus (its reboot)."""
    q.wait(re.escape(prefix) + r"x86 guest up: 2 cpu", 180)
    secs = time.monotonic() - t0
    q.focus(2)
    prompt(q)
    cmd(q, "busybox dmesg -n 1")
    # The focus is VM2's; the DM gave it its own id and kept PCI on.
    cl = cmd(q, "cat /proc/cmdline").split()
    assert "hv.vm=2" in cl and "pci=off" not in cl, cl
    return secs


def vm0_now(q):
    q.focus(0)
    now = int(cmd(q, "busybox date -u +%s").split()[-1])
    q.focus(2)
    return now


def vm2_rtc(q):
    """VM2's CMOS RTC, the DM's: rtc_cmos binds PNP0B00 as rtc0 with no
    alarm IRQ, and rtc0, its date and VM2's own clock (set from it at boot)
    read the Service VM's time; a time VM2 writes moves only VM2's RTC."""
    log = cmd(q, "busybox dmesg | busybox grep -iE 'rtc|real time clock'")
    assert re.search(r"^.*rtc_cmos 00:\d+: registered as rtc0$", log, re.M) and \
        "Unable to read current time from RTC" not in log, log
    assert cmd(q, "cat /sys/class/rtc/rtc0/name").split()[0] == "rtc_cmos"
    t0 = vm0_now(q)
    got = cmd(q, "cat /sys/class/rtc/rtc0/since_epoch /sys/class/rtc/rtc0/date; "
                 "busybox date -u +%s").split()
    t1 = vm0_now(q)
    since, own = int(got[0]), int(got[2])
    assert t0 - 2 <= since <= t1 + 2 and t0 - 5 <= own <= t1 + 5, (t0, got, t1)
    assert got[1] == time.strftime("%Y-%m-%d", time.gmtime(since)) and \
        not got[1].startswith("1970-"), got
    # hwclock -w writes it (SET, the fields, SET off): VM2's RTC a million
    # seconds on, the Service VM's clock where it was.
    ahead = t1 + 1_000_000
    cmd(q, f"busybox date -u -s @{ahead} > /dev/null && busybox hwclock -u -w")
    moved = int(cmd(q, "cat /sys/class/rtc/rtc0/since_epoch").strip())
    t2 = vm0_now(q)
    assert ahead <= moved <= ahead + (t2 - t1) + 2 and t2 - t1 < 120, (ahead, moved, t1, t2)
    return f"rtc0 rtc_cmos {got[1]} ({since}) within Service VM [{t0}, {t1}], hwclock -w {moved}"


def run(log, vmx=False):
    name = "VMX" if vmx else "SVM"
    q = Qemu(log, qemu_argv(pt=True, vmx=vmx), dict(os.environ))
    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 30)
        q.focus(0)
        prompt(q)
        cmd(q, "busybox dmesg -n 1")
        cmd(q, "busybox insmod /lib/hsm.ko")
        # A 4 MB ext2 disk in VM0's RAM, made by busybox.
        out = cmd(q, "busybox dd if=/dev/zero of=/tmp/vda.img bs=1024 count=4096 2>/dev/null && "
                     "busybox mke2fs -F /tmp/vda.img >/dev/null 2>&1; echo rc=$?")
        assert out.strip() == "rc=0", out
        # VM0 has no RTC, so its clock starts at 1970: give it this PC's,
        # the time the DM's RTC hands VM2.
        cmd(q, f"busybox date -u -s @{int(time.time())} > /dev/null")
        t0 = time.monotonic()
        dm_launch(q, name, DM)
        boot1 = vm2_shell(q, t0, "[vm2] ")
        # Two CPUs; the DM's x86 layout; the bus as the DM built it.
        assert cmd(q, "cat /sys/devices/system/cpu/online").strip() == "0-1"
        iomem = cmd(q, "cat /proc/iomem")
        assert iomem_ok(iomem), iomem
        lspci = sorted(cmd(q, "busybox lspci -k").strip().splitlines())   # sysfs order
        assert lspci == LSPCI, lspci
        bad = cmd(q, f"busybox dmesg | busybox grep -E '{FORBIDDEN}'; true").strip()
        assert bad == "", bad
        rtc = vm2_rtc(q)
        init = re.search(r"\[\s*([\d.]+)\] Run /init", cmd(q, "busybox dmesg | busybox grep 'Run /init'"))
        assert init, "no 'Run /init' in VM2's dmesg"
        # INTx at run time (the deferred check): the console's and
        # the disk's lines count up while they work.
        before = irq_counts(cmd(q, "cat /proc/interrupts"))
        assert set(before) == {(17, "virtio0"), (18, "virtio1")}, before
        # wait: reap children before the end marker (run_linux_xvm_test.py).
        hvc = cmd(q, "{ busybox stty raw -echo; (busybox sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                     "busybox timeout 10 busybox head -n1; wait $!; } < /dev/hvc0").strip()
        assert hvc == "hvc-echo-ok", hvc
        # ext2 on the disk: write busybox, remount, compare.
        blk = cmd(q, "busybox mkdir -p /mnt && busybox mount -t ext2 /dev/vda /mnt && "
                     "busybox cp /bin/busybox /mnt/copy && busybox fsync /mnt/copy && busybox sync && "
                     "busybox umount /mnt && busybox mount -t ext2 /dev/vda /mnt && "
                     "busybox md5sum /mnt/copy /bin/busybox && busybox umount /mnt", 60).split()
        assert len(blk) == 4 and blk[0] == blk[2] and blk[1] == "/mnt/copy", blk
        after = irq_counts(cmd(q, "cat /proc/interrupts"))
        assert all(after[k] > before[k] for k in before), (before, after)
        # Focus moves back to VM0, whose shell still answers, and to VM2 again.
        q.focus(0)
        prompt(q)
        assert "hv.vm=0" in cmd(q, "cat /proc/cmdline").split()
        q.focus(2)
        prompt(q)
        # VM2's watchdog is the hypervisor's -- its configuration
        # space and BAR never reach the DM -- and its reset the guest's own:
        # the DM resets VM2, loads it again and starts it.
        wdt_bound(q)
        t2 = time.monotonic()
        took = wdt_expire(q, 2)
        boot_wd = vm2_shell(q, t2, "")
        # reboot: the hypervisor stops VM2 at CF9, the DM resets it, loads it
        # again and starts it; the file is still on the disk.
        t1 = time.monotonic()
        q.send("busybox reboot -f\n")
        q.wait(rf"\[hv\] {name}: VM2 reset \(port 0xcf9\) - stopping all vCPUs\n", 30)
        boot2 = vm2_shell(q, t1, "")
        md5 = cmd(q, "busybox mkdir -p /mnt && busybox mount -t ext2 /dev/vda /mnt && "
                     "busybox md5sum /mnt/copy && busybox umount /mnt", 60).split()
        assert md5 == [blk[0], "/mnt/copy"], md5
        hvc = cmd(q, "{ busybox stty raw -echo; (busybox sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                     "busybox timeout 10 busybox head -n1; wait $!; } < /dev/hvc0").strip()
        assert hvc == "hvc-echo-ok", hvc
        ints = irq_counts(cmd(q, "cat /proc/interrupts"))
        assert ints.get((17, "virtio0"), 0) > 0 and ints.get((18, "virtio1"), 0) > 0, ints
        # poweroff: the DM destroys VM2 and exits 0.
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        prompt(q)
        dm = cmd(q, "p=$(cat /tmp/dm2.pid); wait $p; echo rc=$?; cat /tmp/dm2.log", 30)
        lines = [l for l in dm.splitlines() if l.startswith("dm: ") or l.startswith("rc=")]
        started = [l for l in lines if l.startswith("dm: vm2 started, kernel ")]
        assert lines[0] == "rc=0" and len(started) == 3 and len(set(started)) == 1, dm
        order = [l for l in lines if l in ("dm: vm2 reset by the guest", "dm: vm2 powered off",
                                           "dm: vm2 destroyed")]
        assert order == ["dm: vm2 reset by the guest"] * 2 + ["dm: vm2 powered off",
                                                              "dm: vm2 destroyed"], dm
        con = re.search(r"^dm: vm2 hvc0 tx (\d+) rx (\d+)$", dm, re.M)
        assert con and con.group(1) == con.group(2) == str(2 * len("hvc-echo-ok\n")), dm
        vda = re.search(r"^dm: vm2 vda reads (\d+) writes (\d+) flushes (\d+) errors 0$", dm, re.M)
        assert vda and int(vda.group(2)) > 0 and int(vda.group(3)) > 0, dm
        # each probe of the disk and the console (three boots) negotiated
        # both ring features over virtio-pci.
        assert set(re.findall(r"^.* ring features .*$", dm, re.M)) == \
            {"virtio-blk: ring features indirect_desc 1 event_idx 1",
             "virtio-console: ring features indirect_desc 1 event_idx 1"}, dm
        io = re.search(r"^dm: vm2 stopped, io_req (\d+) unhandled 0 hsm (\d+)$", dm, re.M)
        assert io and io.group(1) == io.group(2), dm
        print(f"VM2: /init {boot1:.0f} s after the DM's start ({'KVM' if vmx else 'TCG'}), at "
              f"{float(init.group(1)):.1f} s on its clock; 2 CPUs; /proc/iomem as the DM's layout; "
              f"lspci host bridge + virtio console, disk; {rtc}", flush=True)
        print(f"VM2: INTx pins 17/18 {before[(17, 'virtio0')]}/{before[(18, 'virtio1')]} -> "
              f"{after[(17, 'virtio0')]}/{after[(18, 'virtio1')]}; hvc0 echo; ext2 copy intact "
              f"after remount and reboot; {vda.group(0)[4:]}", flush=True)
        print(f"VM2: 'i6300ESB timer' bound to the hypervisor's 00:1e.0 (BAR febff000), "
              f"/dev/watchdog0; kicked 8 s against 4 s, no reset; kicks stopped -> hypervisor "
              f"reset in {took:.1f} s, DM reset and reloaded it, /init again in {boot_wd:.0f} s",
              flush=True)
        print(f"VM2: reboot -> DM reset, reloaded, /init again in {boot2:.0f} s; poweroff -> "
              f"destroyed, DM exit 0; {io.group(0)[4:]}", flush=True)
        # the DM assigns 0:6.0 before the start and exits; the
        # hypervisor keeps answering the function's configuration space (no
        # CF8 of a real-time VM is forwarded) and its BAR stays mapped.
        # no TEE on x86: --tee refused, EINVAL, at the affinity; VM2 destroyed.
        tee = cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --cpu_affinity 3,2 --tee; echo rc=$?", 30)
        assert "dm: vm2 affinity 3,2: Invalid argument" in tee.splitlines() and \
            tee.splitlines()[-1] == "rc=1", tee
        t3 = time.monotonic()
        cmd(q, RT_DM)
        boot_rt = vm2_shell(q, t3, "[vm2] ")
        # The hypervisor's log of the assignment (pci_pt_log).
        bar = re.findall(r"x86: PCI 0:6\.0 1234:11e8 -> VM2\nx86:   BAR0 mem (0x[0-9a-f]+) \+0x100000\n",
                         q.transcript)
        assert len(bar) == 1, "no assignment logged"
        bar = bar[0]
        lspci = sorted(cmd(q, "busybox lspci -k").strip().splitlines())
        assert lspci == RT_LSPCI, lspci
        res = cmd(q, f"busybox head -n1 {EDU}/resource").split()
        assert int(res[0], 16) == int(bar, 16), (res, bar)     # GPA = HPA
        edu_rw(q, 0x12345678)
        lines, row = edu_dma(cmd(q, EDU_DMA, 30))
        # (Linux numbers the IRQ its own way; the row has the IO-APIC pin.)
        assert row == (18, 4) and len(lines) == 4 and lines[1:] == EDU_DMA_OK[1:] and \
            re.fullmatch(EDU_DMA_OK[0].format(r"\d+"), lines[0]), (lines, row)
        # VT-d records the fault; QEMU's AMD-Vi blocks a walk that meets an
        # empty entry without logging it (ADR-0043), so there only the zeros.
        assert not vmx or re.search(r"\[hv\] IOMMU: DMA blocked: dev 0x30 \(VM2\) read 0x41000000 ",
                                    q.transcript), "outside read not reported"
        # Assignment is the Service VM's call alone: VM2's own is refused.
        own = cmd(q, "busybox insmod /lib/hsm.ko; /hsm_test 2 dev assign 2 0x30").strip()
        assert own.splitlines()[-1] == "HSM: vm2 assign 2 0x30 rc -1", own
        q.focus(0)
        prompt(q)
        dm4 = cmd(q, "p=$(cat /tmp/dm4.pid); kill $p; wait $p; echo rc=$?; cat /tmp/dm4.log", 30)
        dm4 = [l for l in dm4.splitlines() if l.startswith("dm: ") or l.startswith("rc=")]
        assert dm4[0] == "rc=0" and dm4[1].startswith("dm: vm2 created") and \
            dm4[2:5] == ["dm: vm2 affinity 3,2, real-time", "dm: vm2 device 0x30 assigned",
                         "dm: vm2 device 0x30 INTx 22 -> line 18: bound"] and \
            dm4[-1] == "dm: vm2 real-time, left running", dm4
        q.focus(2)
        prompt(q)
        edu_rw(q, 0xa5a55a5a)
        msi_lines, msi_n = edu_msi(cmd(q, EDU_MSI, 30))
        assert msi_n == 4 and msi_lines[1:] == EDU_DMA_OK[1:] and \
            re.fullmatch(r"edu_dma: 0000:00:06\.0 irq \d+", msi_lines[0]), (msi_lines, msi_n)
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        prompt(q)
        # The destroy hands 0:6.0 back: a new VM2 is given it again (one
        # owner: the second call is refused), and gives it back.
        gone = [l for l in cmd(q, "/hsm_test 0 vmop pause 2; busybox sleep 1; /hsm_test 0 vmop destroy 2; "
                                  "/hsm_test 0 vmop create 2; /hsm_test 0 dev assign 2 0x30; "
                                  "/hsm_test 0 dev assign 2 0x30; /hsm_test 0 dev deassign 2 0x30; "
                                  "/hsm_test 0 vmop destroy 2").splitlines() if l.startswith("HSM: ")]
        assert gone == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0", "HSM: vm0 create rc 0",
                        "HSM: vm0 assign 2 0x30 rc 0", "HSM: vm0 assign 2 0x30 rc -16",
                        "HSM: vm0 deassign 2 0x30 rc 0", "HSM: vm0 destroy rc 0"], gone
        assert re.search(rf"\[hv\] {name}: VM2: PCI 0:6\.0 quiesced\n", q.transcript), "not quiesced"
        # MSI-X: e1000e_msix.ko once the DM has exited -- 5 vectors,
        # each on its own (AMD-Vi: 5 entries of the e1000e's interrupt table;
        # VT-d: 5 IRTEs checked against 0:7.0), vector 2 masked (pending in
        # the device's PBA) and unmasked.
        t4 = time.monotonic()
        cmd(q, RT_DM_MSIX)
        boot_mx = vm2_shell(q, t4, "[vm2] ")
        assert re.search(r"x86: PCI 0:7\.0 8086:10d3 -> VM2\n", q.transcript), "no e1000e assignment logged"
        q.focus(0)
        prompt(q)
        dm5 = cmd(q, "p=$(cat /tmp/dm5.pid); kill $p; wait $p; echo rc=$?; cat /tmp/dm5.log", 30)
        assert "rc=0" in dm5.splitlines() and "dm: vm2 real-time, left running" in dm5, dm5
        q.focus(2)
        prompt(q)
        mlines, mrows, mchips = msix_check(cmd(q, MSIX_CMD.format(bb="busybox ", ko="/lib/e1000e_msix.ko"), 30))
        assert mlines == [l.format("0000:00:07.0") for l in MSIX_OK] and msix_rows_ok(mrows) and \
            mchips == ["PCI-MSIX-0000:00:07.0"], (mlines, mrows, mchips)
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        prompt(q)
        gone = [l for l in cmd(q, "/hsm_test 0 vmop pause 2; busybox sleep 1; /hsm_test 0 vmop destroy 2")
                .splitlines() if l.startswith("HSM: ")]
        assert gone == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], gone
        assert not re.search(r"Kernel panic|\[hv\] BUG|parked|EXCEPTION", q.transcript), \
            "failure in log"
        print(f"real-time VM2 --pt 0x30: lspci {', '.join(l[:7] for l in RT_LSPCI)} only; "
              f"0:6.0 config 1234:11e8, BAR0 {bar} (GPA = HPA) ID 0x10000ed and ~x, /init in "
              f"{boot_rt:.0f} s; edu DMA through its RAM ok, 0x41000000 blocked{' (VT-d fault)' if vmx else ''}, 4 INTx "
              f"on host GSI 22 -> GSI 18; its own assign refused (EPERM); DM exit: {dm4[-1][4:]}, config and "
              f"BAR still answer; destroyed, then assigned again 0 / EBUSY / deassigned 0", flush=True)
        via = "a VT-d IRTE checked against 0:6.0" if vmx else "edu's AMD-Vi interrupt table"
        print(f"after the DM's exit, edu_dma msi=1 in VM2: 4 MSIs on its PCI-MSI row "
              f"(remapped through {via}), DMA as before", flush=True)
        print(f"MSI-X: real-time VM2 --pt 0x38 (e1000e), /init in {boot_mx:.0f} s, DM exited: 5 MSI-X "
              f"vectors each on its own ({mchips[0]}, rows {mrows}, remapped through "
              f"{'5 VT-d IRTEs' if vmx else 'its AMD-Vi interrupt table'}); vector 2 masked: not delivered, "
              f"PBA 0x4; unmasked: delivered once, PBA 0x0", flush=True)
        print("x86 DM PASS", flush=True)
    finally:
        q.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--vmx", action="store_true")
    parser.add_argument("--log", default="build/x86-dm-gate.log")
    args = parser.parse_args()
    if args.self_test:
        self_test()
    else:
        run(args.log, args.vmx)
