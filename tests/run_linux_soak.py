#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""长时间并发压力 gate：三台 Linux VM 带负载运行 N 秒，VM2 的设备 I/O 全部经 DM 走 io_req。

镜像与 hypervisor 与 make test-linux 相同（run-qemu.sh 环境变量）；负载只用镜像里
已有的 busybox，由串口驱动。设计：docs/superpowers/specs/2026-12-03-xl015-soak-design.md。
"""
import argparse
from pathlib import Path
import re
import sys
import time
import traceback

from run_linux_xvm_test import Qemu, timer_counts

INTERVAL = 60           # seconds between health rounds
REPLY_TIMEOUT = 30      # a loaded VM must answer a health command within this
VMS = (0, 1, 2)

# One console line that proves a broken guest or hypervisor. Our own typed
# commands never contain these words.
BAD = re.compile(r"Kernel panic|Internal error:|Oops|BUG:|rcu: INFO:|self-detected stall|"
                 r"detected stalls on CPUs|soft lockup|hard LOCKUP|!VEC|"
                 r"\[hv\].*(?:[Pp]anic|SError|vCPU parked)")
VIRTIO_ROW = re.compile(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+\d+\s+Edge\s+(virtio\d+)\s*$", re.M)

# Busy loops on both vCPUs at the lowest priority: the vCPUs never idle, the
# shell still answers.
HOGS = "for c in 0 1; do taskset -c $c nice -n 19 sh -c 'while :; do :; done' >/dev/null 2>&1 & done"
URANDOM = "(while :; do dd if=/dev/urandom bs=4k count=256 2>/dev/null | md5sum >/dev/null; done) >/dev/null 2>&1 &"
# VM2: every access below is an io_req round trip through VM0's DM. The disk
# round trip drops the page cache so the read-back really reaches virtio-blk.
VM2_DEVICES = ("insmod /virtio.ko && insmod /virtio_ring.ko && insmod /virtio_mmio.ko && "
               "insmod /virtio_blk.ko && insmod /ext2.ko && insmod /rng-core.ko && "
               "insmod /virtio-rng.ko && mkdir -p /mnt && mount -t ext2 /dev/vda /mnt && "
               "cat /sys/class/misc/hw_random/rng_current")
BLK = ("echo 4 > /proc/sys/vm/drop_caches; "      # 4: no log line per drop
       "(while :; do dd if=/dev/urandom of=/tmp/s bs=4k count=64 2>/dev/null && "
       "cp /tmp/s /mnt/soak && fsync /mnt/soak && echo 3 > /proc/sys/vm/drop_caches && "
       "cmp -s /tmp/s /mnt/soak || echo blk round failed >> /tmp/soak.err; done) >/dev/null 2>&1 &")
RNG = ("(while :; do [ $(head -c 4096 /dev/hwrng | wc -c) -eq 4096 ] || "
       "echo hwrng short read >> /tmp/soak.err; done) >/dev/null 2>&1 &")


def scan(text):
    """The first line of text that shows a failure, or None."""
    for line in text.splitlines():
        if BAD.search(line):
            return line
    return None


def counters(text):
    """The guest's timer interrupts (both CPUs) and each virtio line's count."""
    c = {"timer": sum(timer_counts(text))}
    for m in VIRTIO_ROW.finditer(text):
        c[m.group(3)] = int(m.group(1)) + int(m.group(2))
    return c


def stalled(before, after):
    """The counters that did not increase (one that vanished counts)."""
    return sorted(k for k in before if after.get(k, -1) <= before[k])


def self_test():
    clean = ("[    0.000000] rcu: Hierarchical RCU implementation.\n"
             "[hv] EC=0x18 unhandled sysreg cpu1 S2_0_C1_C0_4 wr\n"
             "vm2:~ # printf '\\n%s_BEGIN\\n' GATE_9; dmesg -c; "
             "grep -E 'arch_timer|virtio' /proc/interrupts; cat /tmp/soak.err\n"
             " 11:      12345      23456     GICv3  27 Level     arch_timer\n")
    assert scan(clean) is None
    for bad in ("[  101.2] Kernel panic - not syncing: sysrq triggered crash",
                "[  812.3] rcu: INFO: rcu_sched self-detected stall on CPU",
                "[  812.4] rcu: INFO: rcu_preempt detected stalls on CPUs/tasks:",
                "[  900.1] watchdog: BUG: soft lockup - CPU#1 stuck for 22s! [sh:91]",
                "[   33.0] Internal error: Oops: 0000000096000004 [#1] SMP",
                "[hv] BUG: vm[1] boot image not mappable",
                "[hv] lower-EL exception: vm=1 vcpu=0 pcpu=0 ec=0x2f esr=0xbe000000 "
                "elr=0x0 serror=1: vCPU parked",
                "!VEC ESR=0x96000000 ELR=0x40081234"):
        assert scan(clean + bad + "\n" + clean + bad + "x\n") == bad, bad
    rows = (" 11:         10         20     GICv3  27 Level     arch_timer\n"
            " 13:          1          2     GICv3  98 Edge      virtio1\n"
            " 14:          3          4     GICv3 100 Edge      virtio3\n")
    c = counters("[ 1.0] arch_timer: cp15 timer(s) running at 62.50MHz (virt).\n" + rows)
    assert c == {"timer": 30, "virtio1": 3, "virtio3": 7}, c
    assert stalled(c, {"timer": 31, "virtio1": 4, "virtio3": 8}) == []
    assert stalled(c, {"timer": 31, "virtio1": 3, "virtio3": 8}) == ["virtio1"]
    assert stalled(c, {"timer": 30, "virtio1": 4}) == ["timer", "virtio3"]
    print("soak self-test PASS")


def watch(q, mark, until):
    """Read the console until `until`, failing on the first bad line; the new mark."""
    while True:
        end = q.transcript.rfind("\n") + 1
        bad = scan(q.transcript[mark:end])
        assert bad is None, f"console: {bad!r}"
        mark = end
        left = until - time.monotonic()
        if left <= 0:
            return mark
        q.read(min(1.0, left))


def sample(q, vm):
    """One health round trip: the VM answers within REPLY_TIMEOUT, its kernel log
    since the last round goes through scan(), its load loops reported nothing,
    and VM0's DM is alive."""
    q.focus(vm)
    dm = "kill -0 $(cat /tmp/dm2.pid) && " if vm == 0 else ""
    return counters(q.command("dmesg -c; grep -E 'arch_timer|virtio' /proc/interrupts; "
                              f"cat /tmp/soak.err 2>/dev/null; {dm}[ ! -s /tmp/soak.err ]",
                              REPLY_TIMEOUT))


def run(log, seconds):
    q = Qemu(log)
    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 20)
        for vm in (0, 1):
            q.focus(vm)
            assert f"hv.vm={vm}" in q.reach_shell().split(), "wrong console focus"
        q.focus(0)
        q.command("/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz "
                  "--bootargs 'earlycon=pl011,0x9000000 console=ttyAMA0 nokaslr hv.vm=2' "
                  "--vblk /vm2/disk.img --vrnd > /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
        q.wait(r"vm2 interactive shell", 90)
        q.focus(2)
        assert "hv.vm=2" in q.reach_shell().split(), "wrong console focus"
        # Kernel messages stay off the console (they would garble replies);
        # panics still print, everything else reaches scan() via dmesg -c.
        quiet = "echo 1 > /proc/sys/kernel/printk && dmesg -c >/dev/null"
        rng = q.command(f"{quiet} && {VM2_DEVICES}", timeout=60).split()
        assert re.fullmatch(r"virtio_rng\.\d+", rng[-1]), rng
        q.command(f"{BLK} {RNG} {HOGS}")
        for vm in (1, 0):
            q.focus(vm)
            q.command(f"{quiet}; {URANDOM} {HOGS}")
        first = prev = {vm: sample(q, vm) for vm in VMS}
        assert len(prev[2]) == 3, f"vm2 needs the disk and the hwrng lines: {prev[2]}"
        mark = samples = 0
        t0 = time.monotonic()
        while True:
            mark = watch(q, mark, min(t0 + seconds, t0 + INTERVAL * (samples + 1)))
            cur = {vm: sample(q, vm) for vm in VMS}
            for vm in VMS:
                bad = stalled(prev[vm], cur[vm])
                assert not bad, f"vm{vm} {bad} stopped: {prev[vm]} -> {cur[vm]}"
            prev = cur
            samples += 1
            elapsed = time.monotonic() - t0
            print(f"soak t={elapsed:.0f}s " + " ".join(f"vm{vm}={cur[vm]}" for vm in VMS),
                  flush=True)
            if elapsed >= seconds:
                break
        mark = watch(q, mark, 0)
        # The end: VM2 powers off, the DM tears it down and exits 0; every
        # request was answered -- the HSM's total is the DM's io_reqs plus
        # the doorbells (the rng's and the disk's) the HSM completed itself
        # through ioeventfd.
        q.focus(2)
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 60)
        q.focus(0)
        q.command("wait $(cat /tmp/dm2.pid)", timeout=60)
        dm2 = "\n".join(l for l in q.command("cat /tmp/dm2.log").splitlines() if l.startswith("dm: "))
        st = re.search(r"^dm: vm2 stopped, io_req (\d+) unhandled 0 hsm (\d+)$", dm2, re.M)
        vda = re.search(r"^dm: vm2 vda reads (\d+) writes (\d+) flushes (\d+) errors 0$", dm2, re.M)
        rnd = re.search(r"^dm: vm2 rng bytes (\d+) refused 0$", dm2, re.M)
        efd = re.search(r"^dm: vm2 rng notify io_req \d+ ioeventfd (\d+) irqfd \d+$", dm2, re.M)
        bfd = re.search(r"^dm: vm2 blk notify io_req \d+ ioeventfd (\d+) irqfd \d+$", dm2, re.M)
        assert st and vda and rnd and efd and bfd and \
            int(st.group(1)) + int(efd.group(1)) + int(bfd.group(1)) == int(st.group(2)) and \
            min(int(vda.group(1)), int(vda.group(2)), int(rnd.group(1))) > 0, dm2
        watch(q, mark, 0)
        print(dm2, flush=True)
        delta = {vm: prev[vm]["timer"] - first[vm]["timer"] for vm in VMS}
        return (f"SOAK PASS seconds={elapsed:.0f} samples={samples} vm0={delta[0]} "
                f"vm1={delta[1]} vm2={delta[2]} io={st.group(1)}")
    finally:
        q.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--seconds", type=int, default=1800)
    parser.add_argument("--log", default="build/soak/console.log")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        sys.exit(0)
    try:
        result = run(args.log, args.seconds)
    except Exception as e:      # the evidence line goes into the summary too
        traceback.print_exc()
        result = f"SOAK FAIL {type(e).__name__}: {e}"
    print(result, flush=True)
    Path(args.log).with_name("summary.txt").write_text(result + "\n")
    sys.exit(0 if result.startswith("SOAK PASS") else 1)
