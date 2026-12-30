#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""双 Linux 共享 pCPU 的 SYSTEM_OFF 回归；输入镜像沿用 run-qemu.sh 环境变量。"""
import argparse
import codecs
import hashlib
import os
from pathlib import Path
import re
import select
import struct
import subprocess
import sys
import time

# md5 of the seed file in the VM2 disk image (rebuild devlog).
VBLK_SEED_MD5 = "f6f70c574735f6a83eba4818a303bc97"
# The top-level nodes of a VM's device tree, one per line.
DT_NODES = "for d in /proc/device-tree/*/; do basename $d; done"
SHM = "/dev/shm/hyper-shm"     # the Service VM side of VM2's ivshmem
# what the input device looks like in sysfs, in the Service VM and VM2.
INPUT_SYSFS = ("cat {i}/name {i}/id/bustype {i}/id/vendor {i}/id/product {i}/id/version "
               "{i}/properties {i}/capabilities/ev {i}/capabilities/key {i}/capabilities/rel "
               "{i}/capabilities/abs {i}/capabilities/led")
XFERS = "cat /sys/module/i2c_regchip/parameters/xfers"  # messages its chips got
REGCHIP_DELAY = "/sys/module/i2c_regchip/parameters/delay_ms"  # each message held that long
MOCK = "/sys/kernel/debug/gpio-mockup/gpiochip0"   # VM0's lines, one file each

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "misc/debug_tools/hyper_trace"))
sys.dont_write_bytecode = True  # no __pycache__ in the source tree
import trace_format  # noqa: E402  (the collector's formatting script)
from run_pause_confirm import Qmp  # noqa: E402  (QEMU's monitor: keys typed on its USB keyboard)

# one trace and one log buffer per pCPU (the board's 4).
PCPUS = 4
# an IPA no VM's Stage-2 maps and nothing emulates, below the 39-bit IPA
# limit: 128 GB, past every window on QEMU virt and the RK3588 alike.
SEA_IPA = 0x2000000000
# The hypercall ABI the hypervisor, and so the HSM and the DM, report
# (ADR-0035); the x86 gate imports it.
ABI = "1.10"
# a trace file's sched-next records (event 0x20), counted by pCPU,
# vmid and vCPU word -- od's two lines per record: the header's low word
# (event id) and high word (pCPU in its top byte), then e and f.
# {bb}: "busybox " where the applets are not linked (x86).
# picks=: od's status (a missing count is a failed od, not no picks).
SCHED_PICKS = ("{bb}od -An -tx4 -v {f} > /tmp/picks.od && {bb}awk 'NR%2==1{{id=$3;cpu=$4}} "
               "NR%2==0&&id==\"00000020\"{{print substr(cpu,1,2),$1,$3}}' /tmp/picks.od | {bb}sort | "
               "{bb}uniq -c; echo picks=$?; {bb}rm -f /tmp/picks.od")
SCHED_PREEMPTED = 0x100     # hypervisor/include/trace.h TRACE_SCHED_PREEMPTED
VM2_ARGS = "earlycon=pl011,0x9000000 console=ttyAMA0 nokaslr hv.vm=2"     # the DM's --bootargs
# The Service VM's USB disk (QEMU's usb-storage, 46f4:0001, serial
# hyper-usb-one at every plug, so the same disk on any port): its backing
# file, which the Makefile fills with `seq -w 0 999999` cut to 4 MiB
# before QEMU starts, and what VM2 writes over it at 1 MiB.
USBDISK_SIZE = 4 << 20
USBDISK_SEQ = b"".join(b"%06d\n" % i for i in range(USBDISK_SIZE // 7 + 1))[:USBDISK_SIZE]
USBDISK_NEW = (b"hyper-usb-td\n" * (256 * 1024 // 13 + 1))[:256 * 1024]
# its second USB disk (serial hyper-usb-two): `yes hyper-usb-two` cut to 1 MiB
USBDISK_TWO = (b"hyper-usb-two\n" * ((1 << 20) // 14 + 1))[:1 << 20]
# a process's state letter (T: stopped by a signal); {bb} as above.
PROC_STATE = "{bb}awk '{{print $3}}' /proc/$(cat {pid})/stat"


def timer_counts(text):
    for line in text.splitlines():
        if "arch_timer" in line:
            m = re.fullmatch(r"\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+.*arch_timer\s*", line)
            if m:
                return tuple(map(int, m.groups()))
    raise AssertionError(f"missing two-CPU arch_timer row: {text!r}")


def od_bytes(text, n):
    """`od -Ad -tx1 -v` output as its n bytes, or None if they did not all
    come through. The console carries other sources' lines too ([hv],
    [vmN], a background DM): only whole od lines count. A line the
    hypervisor cut for one of its own is written again after it (print.c):
    one offset seen twice must agree, the longer kept. Any byte lost, or a
    line broken by text inside it, leaves a gap: None."""
    rows = {}
    for line in text.splitlines():
        m = re.fullmatch(r"\s*(\d+)((?: [0-9a-f]{2})+)\s*", line)
        if not m:
            continue
        off, b = int(m.group(1)), bytes.fromhex(m.group(2))
        old = rows.setdefault(off, b)
        if not (old.startswith(b) or b.startswith(old)):
            return None
        rows[off] = max(old, b, key=len)
    data = b""
    while len(data) in rows:
        data += rows.pop(len(data))
    return data if len(data) == n and not rows else None


def od_read(q, cmd, n, tries=3):
    """od_bytes of `cmd`, read again (the file does not change) when
    another source's text broke a line of it."""
    for _ in range(tries):
        out = q.command(cmd)
        data = od_bytes(out, n)
        if data is not None:
            return data
    raise AssertionError(f"{cmd}: {n} bytes not read whole in {tries} tries: {out!r}")


def sched_picks(text):
    """SCHED_PICKS' output as {(pCPU, vmid, vCPU word): records}. Only its
    count lines and picks=0 count: any VM's printk may land in between."""
    out = {}
    lines = text.splitlines()
    for line in lines:
        m = re.fullmatch(r"\s*(\d+) ([0-9a-f]{2}) ([0-9a-f]{8}) ([0-9a-f]{8})", line)
        if m:
            out[(int(m[2], 16), int(m[3], 16), int(m[4], 16))] = int(m[1])
    if "picks=0" not in lines:
        raise AssertionError(f"no sched-next count: {text!r}")
    return out


def typed(token, command):
    """The line typed for one command. busybox ash drops a printf's output
    when a child's SIGCHLD interrupts the write (its handler has no
    SA_RESTART) and says so in the status only: repeat the markers."""
    line = (f"until printf '\\n%s_BEGIN\\n' {token}; do :; done; {command}; rc=$?; "
            f"until printf '%s_END:%d\\n' {token} $rc; do :; done\n")
    assert len(line.encode()) < 1024, line      # ash's line editor cuts it there
    return line


def reply_pattern(token):
    # Whole output lines only: never accept the command's terminal echo.
    # typed() may print BEGIN again although it arrived: not part of the reply.
    begin = token + r"_BEGIN\n"
    return re.compile(r"^" + begin + r"(?:\n" + begin + r")*(.*?)^" + token + r"_END:(\d+)\n", re.M | re.S)


# Linux says once per boot that a timer interrupt ran late (a preempted vCPU on
# a loaded host), in the middle of any command's reply. As a line of its own, or
# after a bare prompt, it is no part of the reply; transcript and log keep it.
LATE_TIMER = re.compile(r"^(?:(?:\[vm\d\] )?(?:vm\d:)?~ # )?(?:\[ *\d+\.\d+\] )?hrtimer: interrupt took \d+ ns\n", re.M)


# pt DMA and INTx: VM2's edu copies through its own RAM and is refused the
# Service VM's kernel (0x80080000, inside its Image), each of its 4 transfers
# raising INTA -- SPI 5 (INTID 37) on the host and, by the DM's
# interrupt-map, in VM2.
EDU_DMA_OK = ["edu_dma: 0000:00:02.0 irq {}", "edu_dma: own RAM copy ok",
              "edu_dma: outside 0x80080000 blocked", "edu_dma: 4 interrupts"]


def edu_dma(text):
    """(edu_dma's lines, GIC INTID and total of its /proc/interrupts row);
    the console echoes printk, so each line once."""
    lines = [l for l in re.findall(r"(edu_dma: .*\S)\s*$", text, re.M) if "taints kernel" not in l]
    lines = list(dict.fromkeys(lines))
    row = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+(\d+)\s+Level\s+edu_dma$", text, re.M)
    return lines, (int(row.group(3)), int(row.group(1)) + int(row.group(2))) if row else None


# the same function's MSI, then EventID 1 -- which nothing
# maps -- written to the ITS doorbell by the device's own DMA.
EDU_FORGE = "0x8090040"            # BOARD_GIC_ITS_BASE + GITS_TRANSLATER
EDU_MSI_OK = ["edu_dma: 0000:00:02.0 irq {}", "edu_dma: own RAM copy ok", "edu_dma: 2 interrupts",
              f"edu_dma: forged EventID 1 at {EDU_FORGE}: 2 interrupts"]


# the physical interrupts a trace file holds that are LPIs
# (event 0x10001, e >= 8192) -- od's two lines per record as SCHED_PICKS.
TRACE_LPIS = ("od -An -tx4 -v {f} | awk 'NR%2==1{{id=$3}} NR%2==0&&id==\"00010001\"&&"
              "$1>=\"00002000\"&&$1<\"00004000\"{{print $1}}' | sort | uniq -c")


def trace_lpis(text):
    """TRACE_LPIS' output as {INTID: records}."""
    out = {}
    for line in text.splitlines():
        m = re.fullmatch(r"\s*(\d+) ([0-9a-f]{8})", line)
        if m:
            out[int(m[2], 16)] = int(m[1])
        elif line.strip() and not line.startswith("[hv]"):
            raise AssertionError(f"not an LPI count: {line!r}")
    return out


def irq_cpus(text):
    """The two per-CPU counts of edu_dma's /proc/interrupts row (MSI or INTx)."""
    m = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+(?:\S*MSI\S*\s+\d+\s+Edge|GICv3\s+\d+\s+Level)\s+edu_dma$",
                  text, re.M)
    assert m is not None, text
    return int(m[1]), int(m[2])


def edu_msi(text):
    """(edu_dma's lines, chip and total of its MSI row in /proc/interrupts)."""
    lines = [l for l in re.findall(r"(edu_dma: .*\S)\s*$", text, re.M) if "taints kernel" not in l]
    row = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+(\S*MSI\S*)\s+\d+\s+Edge\s+edu_dma$", text, re.M)
    return list(dict.fromkeys(lines)), (row.group(3), int(row.group(1)) + int(row.group(2))) if row else None


# MSI-X (ADR-0044's MSI-X row): e1000e_msix.ko in a VM2 given QEMU's
# e1000e raises each of its 5 MSI-X vectors (one or two messages each: the
# device's throttling timer sends it again), then vector 2 masked (the
# device keeps it pending: PBA bit 2) and unmasked (it arrives once, the
# bit clears). Shared with the x86 DM gate; {} is the function's name.
MSIX_OK = ["e1000e_msix: {} 5 vectors", "e1000e_msix: each of 5 vectors delivered, on its own",
           "e1000e_msix: vector 2 masked: not delivered, PBA 0x4",
           "e1000e_msix: vector 2 unmasked: delivered once, PBA 0x0"]
MSIX_CMD = "{bb}insmod {ko}; {bb}dmesg | {bb}grep e1000e_msix:; {bb}grep e1000e_msix /proc/interrupts"


def msix_check(text):
    """(e1000e_msix's lines, {index: total} of its MSI-X rows, their chips).
    Its rows are right when they are indices 0-4, none at 0: msix_rows_ok."""
    lines = [l for l in re.findall(r"(e1000e_msix: .*\S)\s*$", text, re.M) if "taints kernel" not in l]
    rows = re.findall(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+(\S*MSIX\S*)\s+(\d+)(?:-edge|\s+Edge)\s+e1000e_msix$",
                      text, re.M)
    return (list(dict.fromkeys(lines)), {int(r[3]): int(r[0]) + int(r[1]) for r in rows},
            sorted({r[2] for r in rows}))


def msix_rows_ok(rows):
    return sorted(rows) == list(range(5)) and min(rows.values()) >= 1


PANIC = re.compile(r"Kernel panic|Internal error:|!VEC|\[hv\] BUG")
SEA_OOPS = "Internal error: synchronous external abort: 0000000096000010 [#1]"


def sea_only(seg):
    """seg holds the abort's oops -- on the console, and again in dmesg --
    and nothing else the panic check looks for."""
    hits = list(PANIC.finditer(seg))
    return bool(hits) and all(seg.startswith(SEA_OOPS, m.start()) for m in hits)


SEA_END = re.compile(r"^---\[ end trace [0-9a-f]+ \]---$", re.M)


def abort_rc(q, insmod, wait_end=10):
    """Run `insmod`, which must take the abort, and return its exit status
    ("" if it did not end, None if unreadable). It runs in the background
    of the one command line that also waits for it, so nothing is typed
    while its oops prints: an echo inside the oops line fails sea_only.
    The oops may share the command's reply, so the status is marked. Killed
    (139), it also waits for the oops' last line before anything else is
    typed; one cut by a hypervisor line is written out again whole (print.c)."""
    mark = len(q.transcript)
    out = q.command(f"({insmod}; echo $? > /tmp/sea.rc) >/dev/null 2>&1 & i=0; "
                    "while [ ! -s /tmp/sea.rc ] && [ $i -lt 10 ]; do sleep 1; i=$((i+1)); done; "
                    "printf 'SEA_RC=%s\\n' \"$(cat /tmp/sea.rc 2>/dev/null)\"", timeout=30)
    m = re.search(r"SEA_RC=(\d*)", out)
    rc = m[1] if m else None
    end = time.monotonic() + wait_end
    while rc == "139" and not SEA_END.search(q.transcript, mark):
        assert time.monotonic() < end, \
            f"insmod killed, but no oops end on the console: {q.transcript[mark:][-600:]!r}"
        q.read(0.2)
    return rc


class FakeConsole:
    """A guest console for the self-test. A background insmod prints its
    oops at once if the same line waits for it, else over whatever is typed
    next, one typed byte every 40 oops bytes (as on the real console).
    `late` comes after the status, inside the reply; `after` only on a read."""
    def __init__(self, oops, status="139", late="", after=""):
        self.oops, self.status, self.late, self.after = oops, status, late, after
        self.transcript, self.left, self.seq = "", "", 0

    def command(self, command, timeout=20):
        self.seq += 1
        line = typed(f"GATE_{self.seq}", command)
        if self.left:                   # typed while the oops prints
            out, rest = "", self.left
            for c in line:
                out, rest = out + rest[:40] + c, rest[40:]
            self.transcript += out + rest
            self.left = ""
        else:
            self.transcript += line
        out = ""
        if "insmod" in command and "sea.rc ]" in command:     # waited for on its own line
            out = f"{self.oops}SEA_RC={self.status}\n{self.late}"
        elif "insmod" in command:
            self.left = self.oops
        elif "sea.rc" in command:
            out = f"{self.status}\n"
        self.transcript += f"GATE_{self.seq}_BEGIN\n{out}GATE_{self.seq}_END:0\n"
        return out

    def read(self, timeout):
        self.transcript, self.after = self.transcript + self.after, ""
        time.sleep(timeout)


# VM1's igb PF (seen at 00:05.0): its BAR and VF BAR lines in a dmesg,
# console prefix or not.
PF_BARS = re.compile(r"pci 0000:00:05\.0: (?:VF )?BAR \d+ .*")


def pf_bars_same(first, again):
    """A reboot's BAR and VF BAR lines of VM1's PF are the first boot's,
    and it prints no "can't claim" the first boot had not."""
    a, b = PF_BARS.findall(first), PF_BARS.findall(again)
    assert [l for l in b if "can't claim" in l and l not in a] == [] and a == b, (a, b)


def self_test():
    # the fuzz round's grep, echoed by the console, is no panic
    assert not PANIC.search(HSM_FUZZ_BAD_ERE) and HSM_FUZZ_BAD.search("Kernel panic - not syncing")
    assert not KMSG_RC.search(KMSG_AWK) and KMSG_RC.search("kmsg: 9 records 0 gaps 1 1").group(2, 3, 4) == ("0", "1", "1")
    nmi = ("[ 5.0] pnmi_test: from cpu0, target cpu1\n[ 5.0] pnmi_test: cpu1 spinning, irqs_disabled=1\n"
           "[ 5.2] sysrq: Show backtrace of all active CPUs\n[ 5.2] NMI backtrace for cpu 1\n"
           "[ 5.2] Call trace:\n[ 5.2]  __delay_cycles+0x8/0x18\n[ 5.2]  pnmi_spin+0x40/0x80 [pnmi_test]\n"
           "[ 7.0] pnmi_test: cpu1 spin done\n")
    assert pnmi_backtrace(nmi) == (1, True)
    late = nmi.replace("[ 7.0] pnmi_test: cpu1 spin done\n", "")
    late = late.replace("[ 5.2] NMI backtrace", "[ 7.0] pnmi_test: cpu1 spin done\n[ 7.1] NMI backtrace")
    assert pnmi_backtrace(late) == (1, False)
    assert pnmi_backtrace(nmi.replace("pnmi_spin", "do_idle")) == (1, False)
    assert pnmi_backtrace("") == (None, False)
    idle = "for cpu 1 skipped: idling at default_idle_call+0x1c/0x40\n"
    assert pnmi_backtrace(nmi.replace("for cpu 1\n", idle)) == (1, False)
    sched = ("pCPU 2 cur 2.1 idle 1 queue - slice - due 0 preempt 0 next -\n"
             "vCPU 1.1 pCPU 1 BLOCKED_IO queued 0 io 2\nvCPU 2.0 pCPU 3 RUNNING queued 0 io 3\n"
             "vCPU 2.1 pCPU 2 BLOCKED_IO queued 0 io 2\nvCPU 2.2 pCPU 2 BLOCKED queued 0 io 3\n")
    assert blocked_io(sched) == ["1"] and blocked_io(sched, 1) == ["1"]
    assert blocked_io(sched.replace("2.1 pCPU 2 BLOCKED_IO", "2.1 pCPU 2 RUNNING")) == []
    assert dm_says("dm: vm2 attached, ABI 1.10\nhsm: vm2 irqfd line 98 injected 0\n"
                   "dm: vm2 destroyed\nrc=0\n") == ["dm: vm2 attached, ABI 1.10", "dm: vm2 destroyed", "rc=0"]
    cpu0 = nmi.replace("target cpu1", "target cpu0").replace("cpu 1", "cpu 0").replace("cpu1", "cpu0")
    assert pnmi_backtrace(cpu0) == (0, True)
    dma = ("[    9.0] edu_dma: loading out-of-tree module taints kernel.\n"
           "[    9.1] edu_dma: 0000:00:02.0 irq 14\n[    9.3] edu_dma: own RAM copy ok\n"
           "[    9.5] edu_dma: outside 0x80080000 blocked\n[    9.5] edu_dma: 4 interrupts\n"
           " 14:          3          1     GICv3  37 Level     edu_dma\n")
    assert edu_dma(dma) == ([l.format(14) for l in EDU_DMA_OK], (37, 4))
    assert edu_dma(dma + dma)[0] == [l.format(14) for l in EDU_DMA_OK]
    assert edu_dma(dma.replace("Level", "Edge"))[1] is None
    msi = ("[    9.1] edu_dma: 0000:00:02.0 irq 15\n[    9.3] edu_dma: own RAM copy ok\n"
           f"[    9.5] edu_dma: 2 interrupts\n[    9.7] {EDU_MSI_OK[3]}\n"
           " 15:          0          2  ITS-PCI-MSI-0000:00:02.0   0 Edge      edu_dma\n")
    assert edu_msi(msi) == ([l.format(15) for l in EDU_MSI_OK], ("ITS-PCI-MSI-0000:00:02.0", 2))
    assert edu_msi(dma)[1] is None and edu_dma(msi)[1] is None
    ok = [l.format("0000:00:04.0") for l in MSIX_OK]
    rows = {0: 2, 1: 1, 2: 3, 3: 2, 4: 2}
    mx = "".join(f"[    9.{i}] {l}\n" for i, l in enumerate(ok)) + \
        "".join(f" {20 + i}:          0          {n}  ITS-PCI-MSIX-0000:00:04.0   {i} Edge      e1000e_msix\n"
                for i, n in rows.items())
    assert msix_check(mx + ok[1] + "\n") == (ok, rows, ["ITS-PCI-MSIX-0000:00:04.0"]) and msix_rows_ok(rows)
    x86 = mx.replace("ITS-PCI-MSIX-0000:00:04.0   2 Edge", "PCI-MSIX-0000:00:04.0    2-edge")
    assert msix_check(x86)[1:] == (rows, ["ITS-PCI-MSIX-0000:00:04.0", "PCI-MSIX-0000:00:04.0"])
    assert msix_check(mx.replace("ITS-PCI-MSIX", "ITS-PCI-MSI"))[1] == {}
    assert not msix_rows_ok({**rows, 3: 0}) and not msix_rows_ok({k: rows[k] for k in range(4)})
    assert msix_check(mx.replace("PBA 0x4", "PBA 0x0"))[0] != ok
    assert trace_lpis("      3 00002000\n[hv] x\n      1 00002001\n") == {8192: 3, 8193: 1}
    assert trace_lpis("") == {} and irq_cpus(msi) == (0, 2) and irq_cpus(dma) == (3, 1)
    try:
        trace_lpis("od: /tmp/lt/acrn_trace_2: No such file or directory")
    except AssertionError:
        pass
    else:
        raise AssertionError("accepted a failed LPI count")
    p = reply_pattern("GATE_1")
    echo = "# " + typed("GATE_1", "echo alive")
    assert p.search(echo) is None
    assert p.search("GATE_0_BEGIN\nalive\nGATE_0_END:0\n") is None
    assert p.search("GATE_1_BEGIN\nalive\n") is None
    m = p.search(echo + "\nGATE_1_BEGIN\nalive\nGATE_1_END:0\n")
    assert m.groups() == ("alive\n", "0")
    assert p.search("GATE_1_BEGIN\nfailed\nGATE_1_END:127\n").group(2) == "127"
    assert p.search("GATE_1_BEGIN\n\nGATE_1_BEGIN\n0-1\nGATE_1_END:0\n").group(1) == "0-1\n"
    assert p.search("GATE_1_BEGIN\n\nrow\nGATE_1_END:0\n").group(1) == "\nrow\n"
    assert timer_counts(" 11: 123 456 GICv3 27 Level arch_timer\n") == (123, 456)
    for bad in ("", "11: 123 GICv3 27 Level arch_timer", "grep arch_timer /proc/interrupts"):
        try:
            timer_counts(bad)
        except AssertionError:
            pass
        else:
            raise AssertionError("accepted invalid timer counters")
    rec = lambda tsc, ev, cpu=1, n=2: struct.pack("<QQQQ", tsc, ev | n << 48 | cpu << 56, 0, 0x302)
    good = rec(5, 0x10) + rec(5, 0x10001) + rec(9, 0x10012) + rec(9, 0x20)
    assert [r[2] for r in trace_format.parse(good, 1)] == [0x10, 0x10001, 0x10012, 0x20]
    assert sched_picks("  12 03 00000002 00000100\n[hv] x\nhrtimer: interrupt took 9257040 ns\n"
                       "      1 02 00000002 00000001\npicks=0\n") == {(3, 2, 0x100): 12, (2, 2, 1): 1}
    assert sched_picks("picks=0\n") == {}
    for bad in ("od: /tmp/sched/acrn_trace_3: No such file or directory\npicks=1\n",
                "  12 03 00000002 00000100\n"):
        try:
            sched_picks(bad)
        except AssertionError:
            pass
        else:
            raise AssertionError(f"accepted a failed sched count: {bad!r}")
    l0 = "0000000" + " 0a" * 16
    l1 = "0000016" + " 01 02 03"
    assert od_bytes(f"{l0}\n[hv] x\n[vm1] y\n{l1}\n0000019\n", 19) == b"\n" * 16 + b"\1\2\3"
    # cut for a hypervisor line, then written again, whole or in part
    assert od_bytes(f"0000000 0a 0a\n[hv] x\n{l0}\n{l1}\n", 19) == b"\n" * 16 + b"\1\2\3"
    assert od_bytes(f"{l0}\n[hv] x\n{l0}\n{l1}\n", 19) == b"\n" * 16 + b"\1\2\3"
    # a fragment cut mid-byte before the whole line is not a row
    assert od_bytes(f"0000000 0a 0\n{l0}\n{l1}\n", 19) == b"\n" * 16 + b"\1\2\3"
    for bad in (f"{l0}\n",                                   # a line lost
                f"{l1}\n",                                   # the first lost
                f"{l0}\n0000016 01 02[vm1] y\n03\n",        # text inside a line
                f"{l0}\n{l1}\n0000016 01 09 03\n",          # two readings disagree
                f"{l0}\n{l1}\n0000032 04\n",                # more than asked
                f"{l0}\n0000020 01 02 03\n",               # a gap
                f"{l0}\n{l1}[vm1] y\n"):                   # junk after a whole line
        assert od_bytes(bad, 19) is None, bad
    assert od_bytes(f"{l0}\n{l1}\n", 18) is None          # more bytes than asked
    for bad in (good[:-1], rec(5, 0x10) + rec(4, 0x10), rec(1, 0x11), rec(1, 0x10, n=4),
                rec(1, 0x10, cpu=2)):
        try:
            trace_format.parse(bad, 1)
        except ValueError:
            pass
        else:
            raise AssertionError(f"accepted a bad trace record: {bad.hex()}")
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    raw = "up — vm1\r\n".encode()
    assert "".join(decoder.decode(bytes([b])) for b in raw).replace("\r", "") == "up — vm1\n"
    st = ("VM VCPU WFX HVC SMC SYS DABT IABT OTHER SERR MMIO IRQH IRQS LINE MAINT KICK\n"
          "0 0 100 1 0 2 3 0 0 0 0 0 0 0 0 0\n0 1 200 1 0 2 3 0 0 0 0 0 0 0 0 0\n"
          "1 0 300 0 0 2 3 0 0 0 0 0 0 0 0 0\n1 1 400 0 0 2 3 0 0 0 0 0 0 0 0 0\n"
          "2 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\nhv> ")
    a = wfx_counts(st)
    assert a == {(0, 0): 100, (0, 1): 200, (1, 0): 300, (1, 1): 400, (2, 0): 0}
    b = wfx_counts(st.replace("0 0 100 ", "0 0 130 ").replace("1 1 400 ", "1 1 60400 "))
    assert wfx_rates(a, b, 3) == {(0, 0): 10, (0, 1): 0, (1, 0): 0, (1, 1): 20000}
    assert wfx_rates(a, wfx_counts(st.replace("1 0 300 0 0 2 3 0 0 0 0 0 0 0 0 0\n", "")), 3) is None  # missing
    assert wfx_rates(a, wfx_counts(st.replace("1 0 300 ", "1 0 299 ")), 3) is None       # went down
    assert wfx_counts("[vm0] 0 0 100 1 0 2 3 0 0 0 0 0 0 0 0 0\n0 1 5 1\n"
                      "0 0 100 1 0 2 3 0 0 0 0 0 0 0 0\n") == {}                  # not stats rows
    sea = (f"/ # prin[ 9.1] {SEA_OOPS} SMP\n[ 9.1] Modules linked in: mmio_peek(+)\n"
           f"/ # dmesg | grep 'Internal error'\n[ 9.1] {SEA_OOPS} SMP\n")
    assert sea_only(sea) and not sea_only("/ # dmesg | grep 'Internal error'\n")
    assert not sea_only(sea.replace("error'", "error:'"))     # with the colon its echo would match
    for bad in ("[hv] BUG: vgic\n", "!VEC\n", "Kernel panic - not syncing: Oops\n",
                "Internal error: Oops: 0000000096000004 [#2]\n"):
        assert not sea_only(sea + bad), bad
    # A real console (test-linux on D): the next command typed while the
    # oops printed, its echo inside the oops line. sea_only rightly fails it.
    raced = ("prinvm1:~ # printf '\\n%s_BEGINInternal error: synchronous extern\\al abort: "
             "0000000096000010 [#1] SMP\nnModules linked in: mmio_peek(O+) igb i2c_algo_bit\n"
             ";---[ end trace 0000000000000000 ]---\n while [ ! -s /tmp/sea.rc ] && [ $i \n"
             f"GATE_399_BEGIN\n{SEA_OOPS} SMP\nGATE_399_END:0\n")
    assert not sea_only(raced) and sea_only(raced.replace("extern\\al", "external"))
    head = f"{SEA_OOPS} SMP\nModules linked in: mmio_peek(O+)\npc : mmio_peek_init+0x130/0x1000\n"
    tail = ("Call trace:\n mmio_peek_init+0x130/0x1000 [mmio_peek]\n"
            "---[ end trace 0000000000000000 ]---\n")
    insmod = "insmod /tmp/mmio_peek.ko"
    fc = FakeConsole(head + tail)       # the old steps: start it, then poll
    fc.command(f"({insmod}; echo $? > /tmp/sea.rc) >/dev/null 2>&1 & true")
    fc.command("i=0; while [ ! -s /tmp/sea.rc ] && [ $i -lt 10 ]; do sleep 1; i=$((i+1)); done; "
               "cat /tmp/sea.rc 2>/dev/null; true")
    assert not sea_only(fc.transcript), fc.transcript
    # one line: the oops whole; its tail after the status, or only once
    # read on, cut by a hypervisor line and written out again
    cut = tail.replace("---[ end trace",
                       "---[ end tr\n[hv] s2 fault: vm1 ipa 0x2000000000\n---[ end trace")
    for fc in (FakeConsole(head + tail), FakeConsole(head, late=tail), FakeConsole(head, after=cut)):
        assert abort_rc(fc, insmod, 1) == "139", fc.transcript
        fc.command("dmesg | grep 'Internal error'")
        assert sea_only(fc.transcript) and SEA_END.search(fc.transcript), fc.transcript
    assert abort_rc(FakeConsole("", status=""), insmod, 1) == ""          # no abort: not waited for
    try:                                                                 # no end of the oops
        abort_rc(FakeConsole(head), insmod, 0.5)
        raise SystemExit("an oops without its end went unnoticed")
    except AssertionError as e:
        assert "no oops end" in str(e), e
    boot = ("pci 0000:00:05.0: VF BAR 0 [mem 0x10344000-0x10347fff 64bit pref]\n"
            "pci 0000:00:05.0: BAR 2 [io  0x0000-0x001f]: can't claim; no compatible bridge window\n")
    pf_bars_same(boot, "[vm1] " + boot.replace("\n", "\n[vm1] "))
    for again in (boot.replace("0x10344000-0x10347fff", "0x00000000-0x00003fff"),
                  boot + "pci 0000:00:05.0: VF BAR 0 [mem 0x00000000-0x0001ffff 64bit pref]: can't claim; "
                         "no compatible bridge window\n"):
        try:
            pf_bars_same(boot, again)
            raise SystemExit("VF BARs lost at a reboot went unnoticed")
        except AssertionError:
            pass
    # a reply whose END never came: the guest UART's counts join the
    # timeout, which still stands even when the END turns up meanwhile
    q = ScriptedQemu(["\nGATE_1_BEGIN\n 25: virtio\n",
                      "\nGATE_2_BEGIN\n0: uart:PL011 rev3 mmio:0x9000000 irq:13 tx:4096 rx:77\n"
                      "GATE_1_END:0\nGATE_2_END:0\n"])
    try:
        q.command("grep virtio /proc/interrupts", timeout=0.5)
        raise SystemExit("a reply without its END passed")
    except TimeoutError as e:
        assert "guest uart: 0: uart:PL011 rev3 mmio:0x9000000 irq:13 tx:4096 rx:77" in str(e), e
    assert len(q.sent) == 2, q.sent
    late = "hrtimer: interrupt took 15761328 ns\n"       # no part of a reply, but only as a whole line
    q = ScriptedQemu([f"\nGATE_1_BEGIN\n{late}led 1 1\n[    1.313059] {late}GATE_1_END:0\n",
                      f"\nGATE_2_BEGIN\n[vm0] vm0:~ # {late}x {late}hrtimer: other\nGATE_2_END:0\n"])
    assert q.command("led") == "led 1 1\n" and late in q.transcript
    assert q.command("x") == f"x {late}hrtimer: other\n"
    q = ScriptedQemu([])                # not begun: nothing asked
    try:
        q.command("true", timeout=0.2)
        raise SystemExit("a reply that never came passed")
    except TimeoutError as e:
        assert "guest uart" not in str(e) and len(q.sent) == 1, (e, q.sent)
    print("parser self-test PASS")


def pnmi_backtrace(log):
    """pnmi_test's dmesg: (its target CPU, whether that CPU's NMI
    backtrace -- pnmi_spin in its stack -- came before its "spin done")."""
    t = re.search(r"pnmi_test: from cpu\d+, target cpu(\d+)$", log, re.M)
    if t is None:
        return None, False
    t = t.group(1)
    bt = f"NMI backtrace for cpu {t}\n"
    m = re.search(re.escape(bt) + r"(?:.*\n){0,40}?.*pnmi_spin", log)
    done = log.find(f"pnmi_test: cpu{t} spin done")
    return int(t), m is not None and 0 <= m.start() < done


# An idle vCPU blocks on WFI or HLT, a sharing sibling or not: a few exits
# a second (its timer and IPIs). Siblings that yield to each other instead
# hand the pCPU back and forth, 10k+ WFI/HLT exits a second each.
IDLE_WFX_MAX = 500
# busy for 4 s on both CPUs: the VM's two vCPUs and the other VM's on the
# same pCPUs queued behind each other, then idle together
# ({bb} as in SCHED_PICKS)
BUSY = "for c in 1 2; do ({bb}taskset $c {bb}timeout 4 sh -c 'while :; do :; done' &); done"


def wfx_counts(text):
    """{(vm, vcpu): WFX exits} from the hv shell's stats rows (VM VCPU WFX
    and 13 more columns)."""
    return {(int(a), int(b)): int(c) for a, b, c in
            re.findall(r"^(\d+) (\d+) (\d+)(?: \d+){13}$", text, re.M)}


def wfx_rates(a, b, secs, vms=(0, 1)):
    """WFX exits per second of each vCPU of `vms` (two each) between
    stats snapshots a and b, `secs` apart; None if one is missing from
    either or its count went down."""
    keys = [(vm, j) for vm in vms for j in (0, 1)]
    if any(k not in a or k not in b or b[k] < a[k] for k in keys):
        return None
    return {k: (b[k] - a[k]) / secs for k in keys}


def idle_wfx(q, bb="", secs=3):
    """VM0's and VM1's CPUs busy at once, then idle: each of their vCPUs'
    WFX (WFI or HLT) exits per second over `secs` (wfx_rates); at the hv> prompt
    after."""
    for vm in (0, 1):
        q.focus(vm)
        q.command(BUSY.format(bb=bb))
    time.sleep(6)
    q.enter_shell()
    rates = None
    # The console is not arbitrated: a printk can split a stats row, so
    # one more pair of snapshots before giving up.
    for _ in range(2):
        snaps = []
        for _ in range(2):
            if snaps:
                time.sleep(secs)
            mark = len(q.transcript)
            q.send("stats\n")
            q.wait(r"hv> ")
            snaps.append((time.monotonic(), wfx_counts(q.transcript[mark:])))
        (t0, a), (t1, b) = snaps
        rates = wfx_rates(a, b, t1 - t0)
        if rates is not None:
            break
    return rates


def vm_lines(q, vm):
    """the shared lines raised at VM vm's two vCPUs (the EL2 shell's
    stats, LINE column); the caller is at the hv> prompt."""
    q.send("stats\n")
    n = sum(int(q.wait(rf"^{vm} {j}((?: \d+){{14}})\n").group(1).split()[11]) for j in (0, 1))
    q.wait(r"hv> ")
    return n


def blocked_io(sched, vm=2):
    """the vCPUs of VM vm that a `sched` dump shows waiting on a request."""
    return re.findall(rf"^vCPU {vm}\.(\d+) pCPU \d+ BLOCKED_IO\b", sched, re.M)


def dm_says(out):
    """a device model's own lines and the echoed rc= in a command's reply:
    the HSM's printk can land in between."""
    return [l for l in out.splitlines() if l.startswith(("dm: ", "rc=", "usage: hyper-dm"))]


def hv_sched(q):
    """the EL2 shell's `sched` dump, up to its prompt."""
    q.enter_shell()
    q.send("sched\n")
    return q.wait(r"^(pCPU 0 [\s\S]*?)hv> ").group(1)


def table_pages(q):
    """second-stage table pages in use (the EL2 shell's pools); the
    caller is at the hv> prompt."""
    q.send("pools\n")
    n = int(q.wait(r"^second-stage tables: (\d+) of \d+ pages\n").group(1))
    q.wait(r"hv> ")
    return n


def vm2_shell(q):
    """Wait for VM2's shell and take the focus; its /proc/cmdline answers."""
    # Its console prints regardless of focus: wait for the shell before
    # typing into a vuart nothing reads yet.
    q.wait(r"vm2 interactive shell", 90)
    q.focus(2)
    end = time.monotonic() + 30
    while True:
        try:
            cmdline = q.command("cat /proc/cmdline", timeout=5)
            break
        except TimeoutError:
            if time.monotonic() >= end:
                raise
            q.send("\n")
    assert "hv.vm=2" in cmdline.split(), cmdline


# a kernel report in dmesg (POSIX ERE: grep -E in the guest uses it too);
# our own commands never print these words. "[ ]": the command line the
# console echoes must not match PANIC itself.
HSM_FUZZ_BAD_ERE = ("BUG:|WARNING:|KASAN|kmemleak:.*new suspected|possible .*deadlock|"
                    "inconsistent lock state|lock held when returning|sleeping function called|"
                    "Oops|Internal[ ]error:|Kernel[ ]panic|soft lockup|hung_task|blocked for more than|"
                    "hsm: .*kept|hsm: .*outstanding")
HSM_FUZZ_BAD = re.compile(HSM_FUZZ_BAD_ERE)
# The run's kernel records, streamed from /dev/kmsg (it overruns the ring:
# a line per freed irqfd/ioeventfd, read by the x86 DM gate): sequence
# gaps and both markers, so a lost record cannot pass as a clean run.
KMSG_AWK = ('/^ /{next} n++ && $2 != p + 1 {g++} {p = $2} /hsm-fuzz: run start/{s = 1} '
            '/hsm-fuzz: run end/{e = 1} END {print "kmsg:", n + 0, "records", g + 0, "gaps", s + 0, e + 0}')
KMSG_RC = re.compile(r"kmsg: (\d+) records (\d+) gaps (\d) (\d)")
HSM_FUZZ_CASES = ("stop-other", "stop-stale", "map-leak", "test-only")
HSM_FUZZ_SEED = 1
HSM_FUZZ_SECONDS = 30


PROBE_RC = re.compile(r"HSM: vm1 probe rc (-?\d+)\n")   # whole line: output arrives in pieces


def probe_served(q, vm0_command):
    """VM1 probes the DM address while VM0 runs `vm0_command`: VM0's
    output and the probe's rc ("0": answered with the test magic), None
    when unanswered 20 s after the command."""
    q.focus(1)
    mark = len(q.transcript)
    q.send("sleep 1; /hsm_test 1 probe\n")
    q.focus(0)
    out = q.command(vm0_command, timeout=60)
    end = time.monotonic() + 20
    while not (m := PROBE_RC.search(q.transcript, mark)):
        if time.monotonic() >= end:
            return out, None
        q.read(0.2)
    return out, m.group(1)


def foll_pins(q):
    """pinned pages now: FOLL_PIN acquired - released (/proc/vmstat). The
    counters are per CPU and folded about once a second: a read of
    stat_refresh folds them now."""
    out = q.command("cat /proc/sys/vm/stat_refresh > /dev/null; "
                    "grep -E '^nr_foll_pin_(acquired|released) ' /proc/vmstat")
    v = dict(l.split() for l in out.splitlines() if l.startswith("nr_foll_pin"))
    return int(v["nr_foll_pin_acquired"]) - int(v["nr_foll_pin_released"])


def kernel_reports(q):
    """the report lines among the kernel's since the last call (dmesg -c);
    filtered in the guest: the run logs a line per freed irqfd/ioeventfd."""
    out = q.command(f"dmesg -c | grep -E '{HSM_FUZZ_BAD_ERE}' | head -40; true", timeout=60)
    return [l for l in out.splitlines() if not l.startswith("[hv]") and HSM_FUZZ_BAD.search(l)]


def hsm_fuzz_round(q, seed, secs):
    """/hsm_fuzz in the Service VM (focused): a seeded run, the directed
    cases, then an unload and a reload of hsm.ko. Kernel messages stay off
    the console meanwhile. The names of the checks that failed."""
    failures = []

    def check(name, ok, detail=""):
        print(f"hsm-fuzz: {name} {'ok' if ok else 'FAIL'}{': ' + detail if detail and not ok else ''}",
              flush=True)
        if not ok:
            failures.append(name)

    level = q.command("cat /proc/sys/kernel/printk").split()[0]
    q.command("echo 1 > /proc/sys/kernel/printk; mount -t debugfs none /sys/kernel/debug 2>/dev/null; "
              "dmesg -c > /dev/null; cat /dev/kmsg > /tmp/hsm-kmsg 2>&1 & echo $! > /tmp/hsm-kmsg.pid; "
              "sleep 1; echo hsm-fuzz: run start > /dev/kmsg; true")
    leak = q.command("[ -e /sys/kernel/debug/kmemleak ] && echo scan > /sys/kernel/debug/kmemleak "
                     "&& echo clear > /sys/kernel/debug/kmemleak && echo kmemleak; true").strip()
    base = foll_pins(q)
    out = q.command(f"/hsm_fuzz -s {seed} -d {secs} -p 3 -t 4; true", timeout=secs + 300)
    print("\n".join(l for l in out.splitlines() if l.startswith("hsm_fuzz:")), flush=True)
    check("the run completes", "hsm_fuzz: run done" in out, out[-300:])
    check("VMs empty after the run", "clean: vm2 lc 0" in out and not re.search(r"clean: vm\d lc [1-9]", out),
          out[-300:])
    left = foll_pins(q) - base
    for _ in range(20):             # settles: on the debug kernel it lagged the run once
        if left == 0:
            break
        q.command("sleep 0.5")
        left = foll_pins(q) - base
    check("pinned pages back to the baseline", left == 0, f"{left} more")
    # the reader drains on its own time (slow on a debug kernel): wait, bounded, for the end marker
    st = q.command("echo hsm-fuzz: run end > /dev/kmsg; i=0; "
                   "while ! grep -q 'hsm-fuzz: run end' /tmp/hsm-kmsg && [ $i -lt 300 ]; do sleep 0.1; i=$((i+1)); done; "
                   "kill $(cat /tmp/hsm-kmsg.pid); "
                   f"awk -F'[,;]' '{KMSG_AWK}' /tmp/hsm-kmsg; awk '/hsm-fuzz: run start/{{on = 1}} on' /tmp/hsm-kmsg "
                   f"| grep -E '{HSM_FUZZ_BAD_ERE}' | head -40; rm -f /tmp/hsm-kmsg /tmp/hsm-kmsg.pid; true",
                   timeout=120)
    m = KMSG_RC.search(st)
    print(m.group(0) if m else "kmsg: no summary", flush=True)
    check("every kernel record of the run read", m and m.group(2, 3, 4) == ("0", "1", "1"), st[-300:])
    bad = [l for l in st.splitlines() if not l.startswith("[hv]") and HSM_FUZZ_BAD.search(l)] + kernel_reports(q)
    check("dmesg clean after the run", not bad, "\n".join(bad[:20]))
    if leak:
        rep = q.command("echo scan > /sys/kernel/debug/kmemleak; sleep 5; "
                        "echo scan > /sys/kernel/debug/kmemleak; cat /sys/kernel/debug/kmemleak | head -c 3000",
                        timeout=900)
        check("kmemleak: nothing new", "unreferenced object" not in rep, rep[:1500])
    for case in HSM_FUZZ_CASES:
        out = q.command(f"/hsm_fuzz case {case}; true", timeout=60)
        print(out.strip(), flush=True)
        check(f"case {case}", f"case {case} PASS" in out, out.strip()[-200:])
    rm = q.command("rmmod hsm 2>&1; lsmod | grep -c '^hsm ' ; true", timeout=60)
    check("hsm.ko unloads", rm.strip().endswith("0"), rm)
    bad = kernel_reports(q)
    check("unload without kept pages or io_req", not bad, "\n".join(bad[:20]))
    q.command(f"insmod /hsm.ko && dmesg -c > /dev/null && echo {level} > /proc/sys/kernel/printk")
    return failures


class Qemu:
    ask_over = 5        # seconds: a reply timeout longer than this asks uart_counts

    def __init__(self, log, argv=None, env=None):
        self.log = open(log, "w")
        self.pending = ""
        self.transcript = ""
        self.decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self.seq = 0
        self.shell = False
        self.asking = False             # uart_counts: never from within itself
        if argv is None:                # the arm64 gate; run_x86_linux_test.py passes its own
            argv = [str(ROOT / "scripts/run-qemu.sh")]
            env = dict(os.environ, HV_NR_CPUS="4", SVM_BIN="", SVM_BIN2="")
        self.proc = subprocess.Popen(argv, cwd=ROOT,
                                     env=env, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def read(self, timeout):
        ready, _, _ = select.select([self.proc.stdout], [], [], timeout)
        if ready:
            raw = os.read(self.proc.stdout.fileno(), 65536)
            if not raw:
                raise AssertionError(f"QEMU exited: {self.proc.wait(timeout=3)}")
            data = self.decoder.decode(raw).replace("\r", "")
            self.log.write(data)
            self.log.flush()
            self.pending += data
            self.transcript += data

    def wait(self, pattern, timeout=20):
        regex = re.compile(pattern, re.M) if isinstance(pattern, str) else pattern
        end = time.monotonic() + timeout
        while True:
            self.pending = LATE_TIMER.sub("", self.pending)
            m = regex.search(self.pending)
            if m:
                self.pending = self.pending[m.end():]
                return m
            if time.monotonic() >= end:
                raise TimeoutError(f"timeout: {regex.pattern!r}; tail={self.pending[-300:]!r}")
            self.read(max(0, min(0.2, end - time.monotonic())))

    def send(self, text):
        # Match the existing vSPI transport: stay below the 16-byte guest FIFO.
        data = text.encode()
        # One drain can queue all of it for the VM before the VM reads any
        # (x86 polls late under load): stay within its vUART ring (vuart.c).
        assert len(data) < 4096, len(data)
        for start in range(0, len(data), 4):
            self.proc.stdin.write(data[start:start + 4])
            self.proc.stdin.flush()
            time.sleep(0.003)

    def enter_shell(self):
        if not self.shell:
            self.send("\x14")
            self.wait(r"hv> ")
            self.shell = True

    def topology(self, stopped=False):
        self.enter_shell()
        self.send("vm_list\n")
        self.wait(r"^\s*0\s+0-1\s+on(?:\s+\*)?\n")
        self.wait(r"^\s*1\s+0-1\s+" + ("halted" if stopped else "on") + r"(?:\s+\*)?\n")
        # ADR-0038: VM2 and VM3 are post-launched -- EMPTY, every vCPU OFF.
        self.wait(r"^\s*2\s+2-3\s+halted(?:\s+\*)?\n")
        self.wait(r"^\s*3\s+2-3\s+halted(?:\s+\*)?\n")
        self.wait(r"hv> ")

    def focus(self, vm):
        self.enter_shell()
        self.send(f"vm_console {vm}\n")
        self.wait(r"^\[hv\] console: VM" + str(vm) + r"\n")
        self.shell = False

    def command(self, command, timeout=20):
        assert not self.shell
        self.seq += 1
        token = f"GATE_{self.seq}"
        self.send(typed(token, command))
        try:
            m = self.wait(reply_pattern(token), timeout)
        except TimeoutError as e:
            # a short wait is one of a retry loop's: no time for the question
            raise TimeoutError(f"{e}{self.uart_counts(token) if timeout > self.ask_over else ''}") from None
        assert m.group(2) == "0", f"guest command failed: {command!r}: {m.group(1)!r}"
        return m.group(1)

    def uart_counts(self, token):
        """A reply that began but never ended: the guest UART's tx/rx counts,
        asked once, tell a line lost in the guest from one lost after it.
        Only ever text for the error; the timeout stands either way."""
        if f"\n{token}_BEGIN\n" not in self.pending or self.asking:
            return ""
        self.asking = True
        try:
            out = self.command("busybox cat /proc/tty/driver/serial /proc/tty/driver/ttyAMA "
                               "2>/dev/null; true", timeout=5)
            return "; guest uart: " + " | ".join(l.strip() for l in out.splitlines() if "tx:" in l)
        except (TimeoutError, AssertionError) as e:
            return f"; guest uart counts not read: {str(e)[:120]}"
        finally:
            self.asking = False

    def reach_shell(self):
        # Guest TX is byte-interleaved: even two healthy boot banners
        # can garble one another. A focused command reply proves boot.
        end = time.monotonic() + 60
        while True:
            try:
                return self.command("cat /proc/cmdline", timeout=5)
            except TimeoutError:
                if time.monotonic() >= end:
                    raise
                self.send("\n")

    def close(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.log.close()


class ScriptedQemu(Qemu):
    """Qemu's command over scripted console output, for the self-test:
    chunk i is the console's answer to the i-th line sent."""
    ask_over = 0

    def __init__(self, chunks):         # no QEMU: the state command() needs
        self.pending = self.transcript = ""
        self.seq, self.shell, self.asking, self.sent, self.chunks = 0, False, False, [], chunks
        self.seen = 0

    def send(self, text):
        self.sent.append(text)

    def read(self, timeout):
        if self.chunks and len(self.sent) > self.seen:
            data, self.seen = self.chunks.pop(0), self.seen + 1
            self.pending += data
            self.transcript += data
        else:
            time.sleep(timeout)


def run(log):
    q = Qemu(log)
    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 20)
        q.topology()
        for vm in (0, 1):
            q.focus(vm)
            cmdline = q.reach_shell()
            assert f"hv.vm={vm}" in cmdline.split(), "wrong console focus"
            assert q.command("cat /sys/devices/system/cpu/online").strip() == "0-1"
            # the initramfs loads the module at boot; the ioctl is
            # exercised under focus (boot-time output would interleave).
            assert re.search(r"^hsm\s", q.command("cat /proc/modules"), re.M), \
                f"hsm module not loaded in vm{vm}"
            # PSCI_FEATURES advertises SMCCC_VERSION, so Linux takes
            # the 1.1 HVC conduit the HSM now requires before it loads.
            assert "SMC Calling Convention v1.1" in q.command("dmesg | grep 'SMC Calling'"), \
                f"vm{vm} did not detect SMCCC 1.1"
            # one security state: Linux programs priorities unshifted,
            # in the same view as PMR (what its pseudo-NMI masking needs)
            assert "GICD_CTRL.DS=1" in q.command("dmesg | grep GICD_CTRL; true"), \
                f"vm{vm} saw a secure-aware distributor"
            # pseudo-NMI (the gate boots VM0 and VM1 with it): a backtrace
            # request reaches the other CPU while it spins with interrupts
            # masked by the priority mask -- only an NMI's priority gets in.
            assert "Pseudo-NMIs enabled" in q.command("dmesg | grep 'Pseudo-NMIs'; true"), \
                f"vm{vm} without pseudo-NMI"
            # its Image loaded 2 MB aligned (booting.rst, text_offset 0):
            # no firmware-bug warning; the first boot line proves the log
            # still reaches back that far.
            early = q.command("dmesg | grep -E 'Booting Linux|Kernel image misaligned'; true")
            assert "Booting Linux" in early and "Kernel image misaligned" not in early, \
                f"vm{vm} Image not 2 MB aligned: {early.strip()}"
            print(f"vm{vm}: Image 2 MB aligned, no misaligned warning", flush=True)
            q.command("insmod /pnmi_test.ko; sleep 4; true", timeout=40)
            log = q.command("dmesg | sed -n '/pnmi_test: from/,$p'", timeout=30)
            # a hypervisor printk can land between the dump's lines
            log = "".join(l for l in log.splitlines(True) if not l.startswith("[hv]"))
            cpu, inside = pnmi_backtrace(log)
            assert inside, log
            print(f"vm{vm}: NMI backtrace of cpu{cpu} inside its masked spin", flush=True)
            if vm == 0:
                expected = (f"HSM: vm0 version {ABI}\n"
                            "HSM: vm0 query self ok\n"
                            "HSM: vm0 query peer ok\n"
                            "HSM: vm0 pause/resume ok\n"
                            "HSM: vm0 negative ok\n"
                            "HSM: vm0 io_req start")
            else:
                expected = (f"HSM: vm1 version {ABI}\n"
                            "HSM: vm1 query self ok\n"
                            "HSM: vm1 pause denied\n"
                            "HSM: vm1 negative ok\n"
                            "HSM: vm1 io_req read ok\n"
                            "HSM: vm1 io_req write ok")
            out = q.command(f"/hsm_test {vm}")
            # A hypervisor printk can land between the command's lines.
            out = "\n".join(l for l in out.splitlines()
                            if not l.startswith("[hv]"))
            assert out.strip() == expected, out
            if vm == 1:
                # only the Service VM places a VM.
                out = q.command("/hsm_test 1 affinity 2 3,2").strip()
                assert out == "HSM: vm1 affinity 3,2=-1", out
            # the HSM registered a trace and a log buffer per pCPU
            # in the Service VM; VM1 is refused (EPERM) and has no devices.
            sb = q.command("dmesg | grep -E 'hsm: (trace/log|no hypervisor)'; "
                           "ls /dev | grep -E '^acrn_(trace|hvlog)_' | sort")
            sb = [l for l in sb.splitlines() if not l.startswith("[hv]")]
            want = ([f"hsm: trace/log buffers on {PCPUS} pCPUs"] +
                    [f"acrn_hvlog_{c}" for c in range(PCPUS)] +
                    [f"acrn_trace_{c}" for c in range(PCPUS)]) if vm == 0 else \
                ["hsm: no hypervisor trace/log buffers (-1)"]
            assert len(sb) == len(want) and sb[0].endswith(want[0]) and \
                sb[1:] == want[1:], sb
        rates = idle_wfx(q)
        shown = ", ".join(f"VM{k[0]} vCPU{k[1]} {r:.0f}" for k, r in sorted(rates.items())) if rates else rates
        assert rates is not None and all(r < IDLE_WFX_MAX for r in rates.values()), \
            f"idle WFI exits per second, not all below {IDLE_WFX_MAX}: {shown}"
        print(f"VM0 and VM1 idle on pCPUs 0-1 after 4 s busy on both: WFI exits per second {shown}",
              flush=True)
        # dynamic Stage-2. VM0 maps its page into VM1 at the
        # scratch IPA; VM1 reads it; VM0 then swaps in a second pattern — the
        # second read through the same IPA is the TLB-invalidation proof.
        q.focus(0)
        assert q.command("/hsm_test 0 mem-setup").strip() == "HSM: vm0 mem-setup ok"
        gpa = q.command("/hsm_test 0 gpa2hpa").strip()
        m = re.fullmatch(r"HSM: vm0 gpa2hpa 0x([0-9a-f]+)", gpa)
        assert m is not None and int(m.group(1), 16) != 0, gpa
        q.focus(1)
        # its igb PF's BAR lines at the first boot, early in its log: its
        # reboots must show the same (the PF reset puts them back)
        pf_bars = q.command("dmesg | grep 'pci 0000:00:05.0: .*BAR'")
        assert PF_BARS.findall(pf_bars), pf_bars
        assert q.command("/hsm_test 1 mem-check 0x11111111").strip() == \
            "HSM: vm1 mem-check 11111111 ok"
        q.focus(0)
        assert q.command("/hsm_test 0 mem-swap").strip() == "HSM: vm0 mem-swap ok"
        q.focus(1)
        assert q.command("/hsm_test 1 mem-check 0x22222222").strip() == \
            "HSM: vm1 mem-check 22222222 ok"
        # The module's page stays the one VM1 maps: an UNMAP of another
        # page (a device-model one next to it) and a second MAP while it is
        # mapped are refused and leave it alone. After each, VM0 churns
        # through memory, so a freed page would show VM0's pattern to VM1.
        def hsm(vm, sub):
            q.focus(vm)
            out = q.command(f"/hsm_test {vm} {sub} || true")
            return "\n".join(l for l in out.splitlines() if not l.startswith("[hv]")).strip()
        steps = [hsm(0, "mem-other"), hsm(0, "mem-churn"), hsm(1, "mem-check 0x22222222"),
                 hsm(0, "mem-remap"), hsm(0, "mem-churn"), hsm(1, "mem-check 0x22222222")]
        assert steps == ["HSM: vm0 mem-other set=0 unmap=-22 unset=0", "HSM: vm0 mem-churn ok",
                         "HSM: vm1 mem-check 22222222 ok",
                         "HSM: vm0 mem-remap failed: Device or resource busy",
                         "HSM: vm0 mem-churn ok", "HSM: vm1 mem-check 22222222 ok"], steps
        # MEM_CHECK reads that page and no other (the Service VM's turn
        # comes with the fuzz round at the end)
        q.focus(1)
        only = q.command("/hsm_fuzz case test-only; true")
        assert "case test-only PASS" in only, only
        q.focus(0)
        assert q.command("/hsm_test 0 mem-teardown").strip() == \
            "HSM: vm0 mem-teardown ok"
        # the arch-neutral interrupt-line ioctl and the owner query.
        assert q.command("/hsm_test 0 irqline").strip() == "HSM: vm0 irqline ok"
        # passthrough interrupt configuration through the HSM.
        assert q.command("/hsm_test 0 ptdev").strip() == "HSM: vm0 ptdev ok"

        # The consumer runs in VM0 while VM1 probes; stop it and check the
        # handled count, then return focus to VM1 for the poweroff below.
        q.focus(0)
        stop = q.command("/hsm_test 0 stop")
        assert stop.strip() == "HSM: vm0 io_req handled 2", stop
        # the same requests through a userspace device model.
        # VM0 runs it in the background (16 requests = 8 probes x read+write);
        # VM1 probes and reports the mean round trip (QEMU TCG reference).
        q.command("(/hsm_test 0 dm 16 > /tmp/dm.out 2>&1 &)")
        q.focus(1)
        rtt = q.command("/hsm_test 1 rtt 8").strip()
        assert re.fullmatch(r"HSM: vm1 io_req rtt \d+ us", rtt), rtt
        print(rtt, flush=True)
        q.focus(0)
        dm = q.command("sleep 2; cat /tmp/dm.out").strip()   # STOP retry <= ~1 s
        assert re.fullmatch(r"HSM: vm0 dm handled 16 slots 0x[0-9a-f]+", dm), dm
        # the end-to-end case of ABI v1. Both of VM1's vCPUs (one
        # io_req slot each) issue MMIO at once: trap -> io_req -> upcall ->
        # HSM -> userspace DM -> COMPLETE -> DONE -> the vCPU resumes with the
        # DM's read value (rtt fails otherwise). The DM must answer all 32
        # requests and see both slots.
        q.command("(/hsm_test 0 dm 32 > /tmp/e2e.out 2>&1 &)")
        q.focus(1)
        e2e = q.command("(taskset -c 1 /hsm_test 1 rtt 8 > /tmp/r1 2>&1 &); "
                        "taskset -c 0 /hsm_test 1 rtt 8; "
                        "i=0; while [ ! -s /tmp/r1 ] && [ $i -lt 20 ]; "
                        "do sleep 1; i=$((i+1)); done; cat /tmp/r1")
        assert re.fullmatch(r"HSM: vm1 io_req rtt \d+ us\s+"
                            r"HSM: vm1 io_req rtt \d+ us", e2e.strip()), e2e
        q.focus(0)
        dm = q.command("sleep 2; cat /tmp/e2e.out").strip()
        assert dm == "HSM: vm0 dm handled 32 slots 0x3", dm
        print("I/O request e2e: " + dm, flush=True)
        # the real device model process attaches VM1 and serves its
        # io_reqs. Nothing is registered at the probe address yet, so the
        # read sees an empty bus and VM1's probe reports -EIO -- after it
        # resumed. SIGTERM interrupts the DM's wait; it stops the consumer
        # and reports what it served.
        q.command("(/hyper-dm --vmid 1 > /tmp/hdm.out 2>&1 &)")
        q.focus(1)
        probe = q.command("sleep 1; /hsm_test 1 probe").strip()
        assert probe == "HSM: vm1 probe rc -5", probe
        q.focus(0)
        hdm = q.command("killall -TERM hyper-dm; while pidof hyper-dm > /dev/null; do sleep 1; done; cat /tmp/hdm.out")
        assert hdm.strip().splitlines() == [
            f"dm: vm1 attached, ABI {ABI}",
            "dm: vm1 unhandled read 0x9010000 size 4",
            "dm: vm1 unhandled write 0x9010000 size 4",
            "dm: vm1 stopped, io_req 2 unhandled 2 hsm 2",
        ], hdm
        print(hdm.strip().splitlines()[-1], flush=True)
        # with the test device registered at the probe address the
        # request is dispatched to it: VM1 reads the magic and nothing misses.
        q.command("(/hyper-dm --vmid 1 --test-dev > /tmp/hdm.out 2>&1 &)")
        q.focus(1)
        probe = q.command("sleep 1; /hsm_test 1 probe").strip()
        assert probe == "HSM: vm1 probe rc 0", probe
        q.focus(0)
        hdm = q.command("killall -TERM hyper-dm; while pidof hyper-dm > /dev/null; do sleep 1; done; cat /tmp/hdm.out")
        assert hdm.strip().splitlines() == [
            f"dm: vm1 attached, ABI {ABI}",
            "dm: vm1 guest RAM mapped, fdt ok",
            "dm: vm1 stopped, io_req 2 unhandled 0 hsm 2",
        ], hdm
        print(hdm.strip().splitlines()[-1], flush=True)
        # a DM that dies holding a request. The first DM takes VM1's
        # probe and never answers (VM1's vCPU stays blocked); another fd may
        # not complete that slot; kill -9 the DM, and the HSM puts the request
        # back: a new DM of the same VM attaches, serves it, VM1 resumes.
        q.command("(/hyper-dm --vmid 1 --test-dev --hold > /tmp/hdm.out 2>&1 &)")
        q.focus(1)
        mark = len(q.transcript)        # the MMIO probe above printed the same answer
        q.send("sleep 1; /hsm_test 1 probe\n")         # answered only after the restart
        q.focus(0)
        held = q.command("sleep 3; cat /tmp/hdm.out").strip().splitlines()
        assert held[0] == f"dm: vm1 attached, ABI {ABI}" and len(held) == 3, held
        m = re.fullmatch(r"dm: vm1 holding slot (\d+)", held[2])
        assert m, held
        steal = q.command(f"/hsm_test 0 steal {m.group(1)}").strip()
        assert steal == "HSM: vm0 steal rc -1", steal  # -EPERM: not this fd's
        q.command("killall -KILL hyper-dm; sleep 1")
        q.command("(/hyper-dm --vmid 1 --test-dev > /tmp/hdm.out 2>&1 &)")
        end = time.monotonic() + 20
        answer = re.compile(r"HSM: vm1 probe rc (-?\d+)\n")   # whole line: output arrives in pieces
        while not answer.search(q.transcript, mark):
            assert time.monotonic() < end, "VM1 probe not answered after the DM restart"
            q.read(0.2)
        rc = answer.search(q.transcript, mark).group(1)
        assert rc == "0", q.transcript[mark:][-300:]
        hdm = q.command("killall -TERM hyper-dm; while pidof hyper-dm > /dev/null; do sleep 1; done; cat /tmp/hdm.out")
        assert hdm.strip().splitlines() == [
            f"dm: vm1 attached, ABI {ABI}",
            "dm: vm1 guest RAM mapped, fdt ok",
            "dm: vm1 stopped, io_req 2 unhandled 0 hsm 2",
        ], hdm
        print(f"held slot {m.group(1)}, steal EPERM, "
              "restarted DM served it: " + hdm.strip().splitlines()[-1], flush=True)
        # a DM that comes late. The probe address is the DM's in VM1's
        # tree: with no DM attached VM1 waits there (BLOCKED_IO), as for
        # a DM device it must, and the DM that starts then answers it.
        q.focus(1)
        mark = len(q.transcript)
        q.send("/hsm_test 1 probe\n")
        end = time.monotonic() + 15
        while not (waiting := blocked_io(hv_sched(q), 1)):
            assert time.monotonic() < end, "VM1's probe did not wait for a DM"
            time.sleep(1)
        q.focus(0)
        q.command("(/hyper-dm --vmid 1 --test-dev > /tmp/hdm.out 2>&1 &)")
        end = time.monotonic() + 20
        while not answer.search(q.transcript, mark):
            assert time.monotonic() < end, "VM1 probe not answered by a late DM"
            q.read(0.2)
        rc = answer.search(q.transcript, mark).group(1)
        assert rc == "0", q.transcript[mark:][-300:]
        hdm = q.command("killall -TERM hyper-dm; while pidof hyper-dm > /dev/null; do sleep 1; done; cat /tmp/hdm.out")
        assert hdm.strip().splitlines() == [
            f"dm: vm1 attached, ABI {ABI}",
            "dm: vm1 guest RAM mapped, fdt ok",
            "dm: vm1 stopped, io_req 2 unhandled 0 hsm 2",
        ], hdm
        print(f"late DM: vCPU 1.{waiting[0]} BLOCKED_IO on the probe with no DM, "
              "the DM started then served it", flush=True)
        # a WAIT that cannot copy the request out gives it back: the same
        # fd's next WAIT gets it, and VM1's probe is answered.
        fault, rc = probe_served(q, "/hsm_fuzz case wait-fault; true")
        assert "case wait-fault PASS" in fault and rc == "0", (fault, rc)
        print("WAIT into a read-only buffer: EFAULT, the request back to ready, "
              "served by the next WAIT", flush=True)
        # VM1's two virtio-mmio devices are the DM's
        # test device (id 0xffff, no driver claims it) and its console (id 3).
        # The virtio modules load in VM1 once the DM is attached; Linux resets
        # and acknowledges the test device. virtio_console then binds the
        # console and /dev/hvc0 appears: a line written to it comes back (the
        # DM's port echoes), through rings in VM1's RAM and the interrupt line.
        q.command("(/hyper-dm --vmid 1 --test-dev --vcon > /tmp/hdm.out 2>&1 &)")
        q.focus(1)
        vio = q.command("sleep 1; insmod /virtio.ko && insmod /virtio_ring.ko && "
                        "insmod /virtio_mmio.ko && for d in /sys/bus/virtio/devices/*; "
                        "do cat $d/device $d/status; done").split()
        assert sorted(zip(vio[0::2], vio[1::2])) == [("0x0003", "0x00000001"),
                                                     ("0xffff", "0x00000001")], vio
        # One fd stays open on hvc0 for the whole exchange: the hvc tty
        # resets its termios on last close (TTY_DRIVER_RESET_TERMIOS), and
        # with tty echo left on the DM's echo port would loop forever.
        # wait: the shell is PID 1 and takes SIGCHLD without SA_RESTART, so a
        # child exiting during its end-marker printf loses that line (EINTR).
        # Reap children first: docs/debug/2026-12-04-guest-shell-sigchld-eintr.md.
        hvc = q.command("insmod /virtio_console.ko && sleep 1 && "
                        "{ stty raw -echo; (sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                        "timeout 10 head -n1; wait $!; } < /dev/hvc0").strip()
        assert hvc == "hvc-echo-ok", hvc
        q.focus(0)
        hdm = q.command("killall -TERM hyper-dm; while pidof hyper-dm > /dev/null; do sleep 1; done; cat /tmp/hdm.out")
        out = hdm.strip().splitlines()
        # The console negotiated both ring features (its one probe).
        ring1 = [l for l in out if " ring features " in l]
        assert ring1 == ["virtio-console: ring features indirect_desc 1 event_idx 1"], hdm
        lines = [l for l in out if " ring features " not in l]
        con = re.fullmatch(r"dm: vm1 hvc0 tx (\d+) rx (\d+)", lines[2]) \
            if len(lines) == 4 else None
        m = re.fullmatch(r"dm: vm1 stopped, io_req (\d+) unhandled 0 hsm (\d+)",
                         lines[3]) if len(lines) == 4 else None
        # The console's notify and interrupt counts follow the guest's buffer
        # timing, so the totals are no longer fixed: DM and HSM must agree.
        assert lines[:2] == [f"dm: vm1 attached, ABI {ABI}",
                             "dm: vm1 guest RAM mapped, fdt ok"] and m and con and \
            m.group(1) == m.group(2) and con.group(1) == con.group(2) and \
            int(con.group(1)) == len("hvc-echo-ok\n"), hdm
        print("hvc0 echo ok; " + lines[2] + "; " + lines[3],
              flush=True)
        # only the Service VM sees a peer RAM window (VM1's RAM at
        # its guest base, 256 MB); VM1 asking for one is refused.
        vr = q.command("/hsm_test 0 vmram").strip()
        assert vr == "HSM: vm0 vmram gpa 0x40000000 size 0x10000000", vr
        q.focus(1)
        vr1 = q.command("/hsm_test 1 vmram").strip()
        assert vr1 == "HSM: vm1 vmram rc -19", vr1
        q.focus(0)
        print(vr + "; " + vr1, flush=True)
        # ADR-0040: the event-fd registration refuses an out-of-range
        # VM, dropping nothing, a second registration and another file's drop.
        ev = q.command("/hsm_test 0 evfd").strip()
        assert ev == "HSM: vm0 evfd range -22 none -22 set 0 again -16 other -1 drop 0", ev
        # the ioeventfd / irqfd checks refuse what they must (EINVAL
        # -22, EEXIST -17, ENOSPC -28, ENOENT -2, EBADF -9, EBUSY -16), on
        # VM 3, which is EMPTY here; the tool exits holding seven
        # ioeventfds and an irqfd, and the close drops them (the kernel
        # logs each, also on this console: keep the tool's lines).
        iofd = [l for l in q.command("/hsm_test 0 iofd").splitlines() if l.startswith("HSM: ")]
        assert iofd == [
            "HSM: vm0 ioeventfd range -22 len -22 align -22 wide -22 pio -22 notfd -22 set 0 "
            "dup -17 any -17 fill 7 full -28 other -2 otherfd -2 otherlen -2 drop 0 again -2",
            "HSM: vm0 irqfd range -22 badfd -9 flags -22 set 0 dup -16 drop 0 again -2",
        ], iofd
        gone = q.command("dmesg | grep -cE 'hsm: vm3 ioeventfd 0xb000050/4 data 0x[0-7] "
                         "signalled 0$'; dmesg | grep -c 'hsm: vm3 irqfd line 100 injected 0$'")
        assert gone.split()[-2:] == ["8", "2"], gone     # dropped by hand or by the close
        print("ioeventfd: " + "; ".join(l[len("HSM: vm0 "):] for l in iofd) +
              "; the close dropped 7 ioeventfds and the irqfd", flush=True)
        # the DM boots Linux in the post-launched VM2 -- the
        # same Image, a busybox initrd, the device tree the DM builds -- and
        # VM2 reaches its shell with the DM's 128 MB and two CPUs. Its own
        # power-off ends it (checked below); the launch test below then reuses
        # the slot after a real guest's destroy.
        # the DM also gives VM2 its console on a line from its
        # table (97, slot 0); the device tree it builds carries the node, and
        # VM2's Linux binds it and takes its interrupts.
        # the DM's NIC for VM2 sits on tap0, which the DM creates;
        # the Service VM brings it up with its own address.
        q.command("insmod /tun.ko")
        # the Service VM's kernel carries vhost-net and vhost-vsock: their
        # modules load and their devices open (the DM may hand a NIC's or
        # a socket device's rings to them).
        vh = q.command("insmod /vhost_iotlb.ko && insmod /vhost.ko && insmod /vhost_net.ko && "
                       "insmod /vsock.ko && insmod /vmw_vsock_virtio_transport_common.ko && "
                       "insmod /vhost_vsock.ko && : <>/dev/vhost-net && : <>/dev/vhost-vsock && "
                       "echo vhost-ok")
        assert vh.strip().endswith("vhost-ok"), vh
        print("Service VM: vhost-net and vhost-vsock loaded, /dev/vhost-net and /dev/vhost-vsock open",
              flush=True)
        # the log collector runs in the background through VM2's
        # life; its messages are checked after VM2 powers off.
        q.command("mkdir -p /tmp/hvlog && "
                  "(/hyper-trace 0 /tmp/hvlog /dev/acrn_hvlog_* > /tmp/hvlog.err 2>&1 &)")
        # the DM derives VM2's tree from this one, which has the
        # Service VM's hsm node (with VM1's peer-RAM window) -- VM2's must not.
        dt0 = q.command(DT_NODES).split()
        assert "hsm" in dt0 and "psci" in dt0, dt0
        # VM2's ivshmem memory is this Service VM's /dev/shm/hyper-shm,
        # 1 MiB, which exists before the DM opens it and starts with a pattern.
        shm = q.command("mkdir -p /dev/shm && mount -t tmpfs shm /dev/shm && "
                        f"dd if=/dev/zero of={SHM} bs=4096 count=256 2>/dev/null && "
                        f"printf HYPERSHM | dd of={SHM} conv=notrunc 2>/dev/null && echo shm-ok")
        assert "shm-ok" in shm, shm
        # VM2's input device is a uinput device of the Service VM's,
        # which /vinput creates and drives; the DM opens and grabs its evdev.
        src = q.command("insmod /evdev.ko && insmod /uinput.ko && "
                        "(/vinput src 'hyper vinput' > /tmp/vsrc.log 2>&1 & echo $! > /tmp/vsrc.pid) && "
                        "sleep 1 && cat /tmp/vsrc.log")
        # (The Service VM's kernel announces the new device on the console.)
        assert len(re.findall(r"^/dev/input/event\d+$", src, re.M)) == 1, src
        evdev0 = re.search(r"^/dev/input/event\d+$", src, re.M).group(0)
        sys0 = [l for l in q.command(INPUT_SYSFS.format(i=f"/sys/class/input/{evdev0[11:]}/device"))
                .splitlines() if not l.startswith("[")]
        # the Service VM's i2c-0 is the regchip test adapter (plain
        # I2C, register chips at 0x50 and 0x51); VM0 sets one register in each.
        i2c0 = q.command("insmod /i2c-core.ko && insmod /i2c-dev.ko && insmod /i2c_regchip.ko && "
                         "cat /sys/bus/i2c/devices/i2c-0/name && i2cset -y 0 0x50 0x10 0x5a && "
                         "i2cset -y 0 0x51 0x00 0x33 && i2cget -y 0 0x51 0x00")
        assert i2c0.splitlines()[-2:] == ["hyper i2c regchip", "0x33"], i2c0  # after i2c-dev's banner
        # the Service VM's gpiochip0 is gpio-mockup's 8 lines (QEMU
        # virt gives VM0 no GPIO); its debugfs reads a line and pulls an input.
        gpio0 = q.command("insmod /gpio-mockup.ko gpio_mockup_ranges=-1,8 && "
                          "mount -t debugfs none /sys/kernel/debug && "
                          f"echo /dev/gpiochip* && ls {MOCK} | wc -l")
        assert gpio0.split()[-2:] == ["/dev/gpiochip0", "8"], gpio0
        # where a VM the DM launches runs is the DM's to say, and
        # the hypervisor's to refuse: not before VM_CREATE (-EINVAL), not on
        # a pCPU that is not there (-EINVAL), real-time with both vCPUs on one
        # pCPU (-EINVAL), on the Service VM's pCPUs 0-1 (-EBUSY), nor for a
        # static VM (-EPERM). A refusal changes nothing; the query shows the
        # accepted real-time flag.
        aff = q.command("/hsm_test 0 affinity 2 3,2; /hsm_test 0 vmop create 2; "
                        "/hsm_test 0 affinity 2 2,4 2,2rt 1,2rt 0,3 2,3 3,2rt; "
                        "/hsm_test 0 affinity 1 2,3; /hsm_test 0 vmop destroy 2")
        aff = [l for l in aff.splitlines() if not l.startswith("[hv]")]
        assert aff == ["HSM: vm0 affinity 3,2=-22", "HSM: vm0 create rc 0",
                       "HSM: vm0 affinity 2,4=-22 2,2rt=-22 1,2rt=-16 0,3=-16 2,3=0:rt0 3,2rt=0:rt1",
                       "HSM: vm0 affinity 2,3=-1", "HSM: vm0 destroy rc 0"], aff
        # ADR-0038 amendment: besides its RAM window, the DM may map
        # into a CREATED VM2 only inside the PCI MMIO window it declared --
        # not before the declaration, not past its end (the ECAM), not over
        # the GIC -- and not over a region already there; at most 4 regions,
        # an unmap names one exactly, a static VM has no window (-EPERM).
        # The destroy releases what is left.
        seg = ["map@0x10000000=-22", "win@0x10000000+0x2f000000=0", "map@0x10000000=0",
               "map@0x10001000=-16", "map@0x3efff000=-22", "map@0x3effe000=0",
               "map@0x8000000=-22", "map@0x3f000000=-22", "unmap@0x10001000=-22",
               "unmap@0x10000000=0", "map@0x10001000=0", "map@0x20000000=0",
               "map@0x30000000=0", "map@0x38000000=-16"]
        got = q.command("/hsm_test 0 vmop create 2; /hsm_test 0 memseg 2 " +
                        " ".join(a.split("=")[0] for a in seg) +
                        "; /hsm_test 0 memseg 1 win@0x10000000+0x1000; /hsm_test 0 vmop destroy 2")
        got = [l for l in got.splitlines() if l.startswith("HSM: ")]
        assert got == ["HSM: vm0 create rc 0", "HSM: vm0 memseg " + " ".join(seg),
                       "HSM: vm0 memseg win@0x10000000+0x1000=-1", "HSM: vm0 destroy rc 0"], got
        print(f"MAP into created VM2 only inside its declared PCI window: {got[1][16:]}",
              flush=True)
        q.enter_shell()
        pages0 = table_pages(q)
        q.focus(0)
        # VM2 with vCPU0 on pCPU3 and vCPU1 on pCPU2 (the board's
        # own is 2-3). Not real-time: the DM refuses emulated devices to a
        # real-time VM (its own launch is after this one).
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--vcon --vblk /vm2/disk.img --vnet tap0 --vrnd "
                  f"--vinput {evdev0},hyper-vinput-01 --ivshmem hyper-shm,0x100000 --vi2c 0:50 --vgpio 0:1,3 "
                  "--cpu_affinity 3,2 > /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
        tap = q.command("for i in 1 2 3 4 5; do ip link show tap0 >/dev/null 2>&1 && break; "
                        "sleep 1; done; ip link set tap0 up && ip addr add 10.0.2.1/24 dev tap0 "
                        "&& echo tap0-ok || cat /tmp/dm2.log", timeout=20)
        assert "tap0-ok" in tap, tap
        vm2_shell(q)
        # two device models at once: VM2's stays attached while a
        # second one, VM0's userspace DM for VM1, serves VM1's probes.
        q.focus(0)
        q.command("(/hsm_test 0 dm 16 > /tmp/dm1.out 2>&1 &)")
        q.focus(1)
        rtt = q.command("/hsm_test 1 rtt 8").strip()
        assert re.fullmatch(r"HSM: vm1 io_req rtt \d+ us", rtt), rtt
        q.focus(0)
        dm1 = q.command("sleep 2; cat /tmp/dm1.out").strip()
        assert re.fullmatch(r"HSM: vm0 dm handled 16 slots 0x[0-9a-f]+", dm1), dm1
        print("VM2's device model and VM1's at once: " + dm1, flush=True)
        q.focus(2)
        assert q.command("cat /sys/devices/system/cpu/online").strip() == "0-1"
        assert "GICD_CTRL.DS=1" in q.command("dmesg | grep GICD_CTRL"), \
            "vm2 saw a secure-aware distributor"
        mem = re.search(r"^MemTotal:\s+(\d+) kB", q.command("cat /proc/meminfo"), re.M)
        assert mem is not None and 100 * 1024 <= int(mem.group(1)) <= 128 * 1024, mem
        # its 128 MB in the Service VM's 2 MB pages, mapped as blocks: a few
        # table pages, where 4 KB pages take one per 2 MB (64)
        q.enter_shell()
        pages = table_pages(q) - pages0
        q.focus(2)
        assert 0 < pages < 32, f"VM2's RAM took {pages} second-stage table pages"
        print(f"VM2's 128 MB RAM in 2 MB blocks: {pages} table pages", flush=True)
        dt2 = q.command(DT_NODES).split()
        assert dt2 == ["apb-clk", "chosen", "cpus", "interrupt-controller@8000000",
                       "memory@40000000", "pcie@3f000000", "pl011@9000000", "psci",
                       "rtc@9010000", "timer", "virtio_mmio@b000000", "virtio_mmio@b000200",
                       "virtio_mmio@b000400", "virtio_mmio@b000600", "virtio_mmio@b000800",
                       "virtio_mmio@b000a00", "virtio_mmio@b000c00", "watchdog@90c0000"], dt2
        print(f"VM2's device tree from the Service VM's: {' '.join(dt2)}; "
              f"hsm only in VM0", flush=True)
        # the collector reads every pCPU's trace buffer for 2 s, one
        # reader each, while VM2 (pCPUs 2-3 have no events until it runs)
        # sits at its shell, printing nothing between the records. The first
        # and last 64 records of each file go through the formatting script's
        # parser: known TRACE_2L events of the file's pCPU, timestamps never
        # going back; together they hold exits, interrupts and hypercalls.
        # a spin on each vCPU keeps its guest tick, and so its
        # timer exits, going through the window. The shell's own jobs, not
        # orphans: the pkill below waits for them (see the hvc0 echo above).
        q.command("for c in 1 2; do taskset $c sh -c 'while :; do :; done' & done")
        q.focus(0)
        tr = q.command("mkdir -p /tmp/trace && /hyper-trace 2 /tmp/trace /dev/acrn_trace_* 2>&1",
                       timeout=60)
        took = sorted(re.findall(r"^hyper-trace: acrn_trace_(\d+): (\d+) entries, found full \d+ times$",
                                 tr, re.M))
        assert [int(c) for c, _ in took] == list(range(PCPUS)) and \
            all(int(n) > 0 for _, n in took), tr
        seen = set()
        for c in range(PCPUS):
            f = f"/tmp/trace/acrn_trace_{c}"
            size = int(q.command(f"wc -c < {f}").split()[-1])
            n = min(size, 2048)
            head = trace_format.parse(od_read(q, f"od -Ad -tx1 -v -N 2048 {f}", n), c)
            tail = trace_format.parse(od_read(q, f"tail -c 2048 {f} | od -Ad -tx1 -v", n), c)
            assert size % 32 == 0 and len(head) == len(tail) == 64 and \
                (size < 4096 or head[-1][0] <= tail[0][0]), (c, size)
            # Which events the whole file holds: the low 32 bits of each
            # record's header word (od -tx4: two lines per 32-byte record,
            # the header's low word is the first line's third column).
            # Sampling only the first and last 64 records missed hypercalls
            # whenever none fell inside them.
            ids = q.command(f"od -An -tx4 -v {f} | awk 'NR%2==1{{print $3}}' | sort -u")
            seen |= {int(w, 16) for w in ids.split() if re.fullmatch(r"[0-9a-f]{8}", w)}
            # Payloads: a hypercall's caller is one of the three VMs, an
            # interrupt is a GIC INTID.
            assert all(r[3] < 3 for r in head + tail if r[2] == 0x10012) and \
                all(r[3] < 1020 for r in head + tail if r[2] == 0x10001), (c, head, tail)
        assert seen == {0x10, 0x10001, 0x10012, 0x20}, seen
        # pCPU0's two VMs both switch in there; pCPUs 2-3 enter
        # only VM2's own vCPU (its quantum may preempt it).
        pk = {c: sched_picks(q.command(SCHED_PICKS.format(bb="", f=f"/tmp/trace/acrn_trace_{c}")))
              for c in (0, 2, 3)}
        assert {(c, e) for c, e, _ in pk[0]} == {(0, 0), (0, 1)}, pk[0]
        assert {(c, e, f & ~SCHED_PREEMPTED) for c, e, f in pk[3]} == {(3, 2, 0)} and \
            {(c, e, f & ~SCHED_PREEMPTED) for c, e, f in pk[2]} == {(2, 2, 1)}, pk
        print(f"vCPU affinity: control pCPU0 in 2 s: " +
              ", ".join(f"vm{e} vcpu 0x{f:x} x{n}" for (_, e, f), n in sorted(pk[0].items())),
              flush=True)
        print("HSM trace " + ", ".join(f"pCPU{c} {n}" for c, n in took) +
              " entries in 2 s; first/last 64 per pCPU well-formed, monotonic", flush=True)
        q.focus(2)
        q.command("pkill -f 'while :; do :; done'; wait")
        # the DM's PCI bus 0 behind ECAM. VM2's stock
        # pci-host-generic enumerated it at boot -- the host bridge alone at
        # 00:00.0 -- and its config file reaches the DM through ECAM: raw IDs
        # and class, INTLINE takes a byte, the IDs ignore a write.
        cfg = "/sys/bus/pci/devices/0000:00:00.0/config"
        pci = q.command(f"(cd /sys/bus/pci/devices && echo *) && lspci | sort && od -An -tx1 -N16 {cfg} && "
                        f"printf '\\132' | dd of={cfg} bs=1 seek=60 conv=notrunc 2>/dev/null && "
                        f"dd if=/dev/zero of={cfg} bs=4 count=1 conv=notrunc 2>/dev/null && "
                        f"od -An -tx1 -j60 -N1 {cfg} && od -An -tx1 -N4 {cfg}").split()
        # The ivshmem is the bus's second device (checked below).
        assert pci[1] == "0000:00:01.0" and \
            pci[6:10] == ["00:01.0", "Class", "0500:", "1af4:1110"], pci
        pci = pci[:1] + pci[2:6] + pci[10:]
        assert pci[:6] == ["0000:00:00.0", "00:00.0", "Class", "0600:", "1275:1275",
                           "75"] and pci[6:9] == ["12", "75", "12"] and \
            pci[14:17] == ["00", "00", "06"] and pci[19] == "00" and \
            pci[21:] == ["5a", "75", "12", "75", "12"], pci
        # The tree Linux got has the interrupt-map QEMU virt's swizzle gives
        # (slot s pin p -> SPI 3 + (s + p) % 4, level-high, GIC phandle 1);
        # nothing parses it before a device with an INTx pin binds a driver.
        imap = q.command("hexdump -v -e '1/1 \"%02x\"' "
                         "/proc/device-tree/pcie@3f000000/interrupt-map && echo").strip()
        assert imap == "".join(f"{c:08x}" for s in range(4) for p in range(4) for c in
                               (s << 11, 0, 0, p + 1, 1, 0, 0, 0, 3 + (s + p) % 4, 4)), imap
        pmsg = [l for l in q.command("dmesg | grep -i -E 'pci|ecam'").splitlines() if l]
        assert any("ECAM at [mem 0x3f000000-0x3f0fffff] for [bus 00]" in l for l in pmsg) and \
            any("[1275:1275] type 00 class 0x060000" in l for l in pmsg) and \
            not [l for l in pmsg if re.search(r"(?i)error|fail|invalid|can't|cannot|warn|"
                                              r"reduced|conflict", l)], pmsg
        print(f"VM2 pci-host-generic enumerated {pci[1]} {' '.join(pci[2:5])}; "
              f"ECAM config read/write ok (INTLINE 0x{pci[21]}, IDs read-only); "
              f"{len(pmsg)} PCI boot lines, none an error", flush=True)
        # ivshmem-plain at 00:01.0 -- 1af4:1110, class 0500, BAR0 the
        # 256-byte registers, BAR2 the 1 MiB 64-bit memory -- reached from
        # user space through the sysfs resource files (no guest driver).
        # BAR0 is trapped to the DM; BAR2 is the shared memory mapped
        # into VM2. resource_peek does single LDR/STR.
        dev = "/sys/bus/pci/devices/0000:00:01.0"
        ids = q.command(f"echo 1 > /proc/sys/kernel/printk && echo 1 > {dev}/enable && "
                        f"cat {dev}/vendor {dev}/device {dev}/class && head -3 {dev}/resource").split()
        bars = [int(v, 16) for v in ids[3:]]
        # BAR1 is the 4 KiB MSI-X table and PBA (the vITS's doorbell).
        assert ids[:3] == ["0x1af4", "0x1110", "0x050000"] and bars[1] - bars[0] + 1 == 0x100 and \
            bars[4] - bars[3] + 1 == 0x1000 and bars[7] - bars[6] + 1 == 0x100000 and \
            bars[8] & 0x00100000, ids                   # IORESOURCE_MEM_64
        regs = q.command(f"for o in 0 4 8 12; do /resource_peek {dev}/resource0 4 $o; done").split()
        assert regs == ["0x0", "0x0", "0x0", "0xffffffff"], regs
        r2 = f"/resource_peek {dev}/resource2"
        seen = q.command(f"{r2} 4 0 && {r2} 4 4 && {r2} 8 0").split()
        assert seen == ["0x45505948", "0x4d485352", "0x4d48535245505948"], seen    # "HYPERSHM"
        q.focus(0)
        q.command(f"printf LIVE | dd of={SHM} bs=1 seek=524288 conv=notrunc 2>/dev/null")
        moved = [l for l in q.command("cat /tmp/dm2.log").splitlines() if " BAR2 at " in l]
        q.focus(2)
        live = q.command(f"{r2} 4 0x80000 && {r2} 4 0xffffc 0xc0ffee02 && "
                         f"{r2} 8 0x100 0x1122334455667788").split()
        assert live == ["0x4556494c"], live                                      # "LIVE"
        q.focus(0)
        reply = q.command(f"od -An -tx4 -j1048572 -N4 {SHM} && od -An -tx8 -j256 -N8 {SHM}").split()
        q.focus(2)
        assert reply == ["c0ffee02", "1122334455667788"], reply
        # The DM saw the guest put BAR2 where its sysfs says (vdev_baraddr).
        assert moved and moved[-1] == f"dm: ivshmem-pci-1 BAR2 at 0x{bars[6]:x}", (moved, bars)

        # BAR2 accesses do not trap. Each io_req of VM2 pulses the
        # Service VM's hsm-upcall line: 64 BAR2 reads add (almost) nothing to
        # its count, 64 reads of the trapped BAR0 at least 48 (the oracle
        # works). The DM's "trapped 0" at the end says the same for VM2's life.
        def upcalls():
            q.focus(0)
            row = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)", q.command("grep hsm-upcall /proc/interrupts"),
                            re.M)
            q.focus(2)
            return int(row.group(1)) + int(row.group(2))

        loop = "i=0; while [ $i -lt 64 ]; do {} > /dev/null; i=$((i+1)); done; echo loop-ok"
        u0 = upcalls()
        assert q.command(loop.format(f"{r2} 4 0x80000")).split()[-1] == "loop-ok"
        u1 = upcalls()
        assert q.command(loop.format(f"/resource_peek {dev}/resource0 4 0")).split()[-1] == "loop-ok"
        u2 = upcalls()
        assert u1 - u0 < 16 and u2 - u1 >= 48, (u0, u1, u2)
        print(f"VM2 ivshmem 00:01.0 1af4:1110 class 0500, BAR0 256 B, BAR2 1 MiB 64-bit at "
              f"0x{bars[6]:x} ({len(moved)} decode lines); registers 0/0/0, doorbell all ones; "
              f"read the Service VM's HYPERSHM (4 and 8 bytes) and a live LIVE; "
              f"its 4- and 8-byte replies read back in {SHM}; hsm-upcalls over 64 BAR2 reads "
              f"+{u1 - u0}, over 64 BAR0 reads +{u2 - u1}", flush=True)
        # the DM's PL031. The gate kernel has no /dev/mem, so VM2
        # reaches the registers through mmio_peek.ko; the AMBA bus itself
        # read the PrimeCell IDs.
        def peek(args):
            out = q.command("echo 1 > /proc/sys/kernel/printk && "
                            f"insmod /mmio_peek.ko {args} && "
                            "cat /sys/module/mmio_peek/parameters/val && rmmod mmio_peek")
            return [int(v) for v in out.split()[-1].split(",")]

        def host_now():
            q.focus(0)
            now = int(q.command("date +%s").split()[-1])
            q.focus(2)
            return now

        # config accesses the DM handles and one it does not: an
        # empty slot's last function reads all ones inside the window; one
        # past it (bus 1, outside bus-range) is the DM's empty bus -- one
        # logged miss, counted below -- and the DM goes on.
        assert peek("addr=0x3f0ff000") == [0xFFFFFFFF]
        assert peek("addr=0x3f100000") == [0xFFFFFFFF]
        # the doorbell's MSI-X vector through the vITS. VM2's GIC
        # node has the ITS child and the pcie node an msi-map; Linux's ITS
        # driver takes it, ivshmem_msix.ko takes the one vector -- an LPI
        # -- and counts it. Each doorbell write (BAR0 0x0C, peer 0 vector 0)
        # is an io_req to the DM, which sends (DeviceID 0x08, EventID) to
        # the hypervisor; the vITS translates it through the tables Linux
        # put in VM2's memory.
        itsmsg = [l for l in q.command("dmesg | grep -E 'ITS|LPI'").splitlines() if l]
        assert any("ITS [mem 0x08080000-0x0809ffff]" in l for l in itsmsg) and \
            not [l for l in itsmsg if re.search(r"(?i)error|fail|bug|corrupt|disabl", l)], itsmsg
        q.command("echo 1 > /proc/sys/kernel/printk && insmod /ivshmem_msix.ko")

        def msis():
            row = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+(\S+)\s.*ivshmem-msix$",
                            q.command("grep ivshmem-msix /proc/interrupts; true"), re.M)
            return (int(row.group(1)) + int(row.group(2)), row.group(3)) if row else (None, None)

        def ring(n):
            loop = (f"i=0; while [ $i -lt {n} ]; do insmod /mmio_peek.ko addr=0x{bars[0] + 0xc:x} "
                    "write=1 val=0 && rmmod mmio_peek; i=$((i+1)); done; sleep 1; echo ring-ok")
            assert q.command(loop).split()[-1] == "ring-ok"

        n0, chip = msis()
        entry = peek(f"addr=0x{bars[3]:x} count=4")      # address, data (EventID), control
        assert n0 == 0 and "ITS" in chip and entry[:2] == [0x08090040, 0] and \
            entry[3] == 0, (n0, chip, entry)
        ring(8)
        n1 = msis()[0]
        assert n1 == 8, n1
        # Negative: an EventID the ITT has no mapping for (Linux maps one of
        # its two), then one past the ITT -- each dropped by the vITS (the DM
        # counts it refused), nothing delivered; the real one again works.
        for bad in (entry[2] + 1, 1000):
            assert peek(f"addr=0x{bars[3] + 8:x} write=1 val={bad}") == [bad]
            ring(1)
        assert peek(f"addr=0x{bars[3] + 8:x} write=1 val={entry[2]}") == [entry[2]]
        n2 = msis()[0]
        ring(1)
        n3 = msis()[0]
        assert n2 == 8 and n3 == 9, (n2, n3)
        # Negative: rmmod frees the vector -- Linux sends DISCARD, then MAPD
        # V=0 -- and turns MSI-X off. Turned back on behind its back (Enable
        # in the capability at 0x40, the vector unmasked), the doorbell
        # reaches the vITS and is dropped: the device is unmapped.
        q.command("rmmod ivshmem_msix")
        gone = msis()[0]
        q.command(f"printf '\\200' | dd of={dev}/config bs=1 seek=67 conv=notrunc 2>/dev/null")
        assert peek(f"addr=0x{bars[3] + 12:x} write=1 val=0") == [0]
        ring(1)
        q.command(f"printf '\\000' | dd of={dev}/config bs=1 seek=67 conv=notrunc 2>/dev/null")
        # Bound again, the new mapping delivers. The sysfs enable from above
        # is dropped first: with it held, the driver's enable is a no-op and
        # leaves the power state the unbind set unknown, which MSI-X refuses.
        q.command(f"echo 0 > {dev}/enable && insmod /ivshmem_msix.ko")
        ring(1)
        n4 = msis()[0]
        assert gone is None and n4 == 1, (gone, n4, q.command("dmesg | tail -20"))
        msix_sent, msix_refused = 8 + 1 + 1, 3          # the DM's counts, checked at its exit
        print(f"VM2 ITS probed ({len(itsmsg)} ITS/LPI boot lines, none an error); "
              f"ivshmem-msix on {chip}, MSI-X entry 0x{entry[0]:x}/EventID {entry[2]}; "
              f"8 doorbells -> 8 LPIs; EventIDs {entry[2] + 1} (unmapped) and 1000 (past the "
              f"ITT) dropped; after rmmod (DISCARD, MAPD V=0) the re-enabled vector dropped; "
              f"rebound: 1 doorbell -> 1 LPI", flush=True)
        # the guest moves BAR2 behind its kernel's back (a raw write to
        # the BAR's low dword): the DM unmaps the old place and maps the new
        # one. The old place is gone -- its read is a DM miss, all ones --
        # and the new one is the shared memory both ways. Then back.
        cfg2 = f"{dev}/config"

        def bar2_to(addr):
            b = "".join(f"\\{(addr >> (8 * i)) & 0xFF:03o}" for i in range(4))
            # One 4-byte write (seek 6 blocks = 0x18): the DM ignores a BAR's bytes.
            q.command(f"printf '{b}' | dd of={cfg2} bs=4 seek=6 count=1 conv=notrunc 2>/dev/null")

        new2 = 0x20000000
        bar2_to(new2)
        assert peek(f"addr=0x{bars[6]:x}") == [0xFFFFFFFF]
        assert peek(f"addr=0x{new2:x}") == [0x45505948]                        # "HYPE"
        peek(f"addr=0x{new2 + 0x200:x} write=1 val=0x600df00d")
        q.focus(0)
        back = q.command(f"od -An -tx4 -j512 -N4 {SHM}").split()
        q.focus(2)
        bar2_to(bars[6])
        assert back == ["600df00d"] and q.command(f"{r2} 4 0x200").split() == ["0x600df00d"], back
        print(f"VM2 moved BAR2 0x{bars[6]:x} -> 0x{new2:x} -> back: the old place read "
              f"all ones (a DM miss), the new one HYPE and took a write the Service VM read",
              flush=True)
        # with RTC_CLASS and RTC_DRV_PL031 VM2 binds the DM's RTC as
        # rtc0 and RTC_HCTOSYS set its clock from it at boot: both read the
        # Service VM's time within 2 s.
        rtc0 = q.command("cat /sys/class/rtc/rtc0/name && ls /dev/rtc0 && hwclock -r -u && "
                         "dmesg | grep -E 'rtc-pl031|rtc0'").strip()
        t0 = host_now()
        since, vm2_now = (int(v) for v in
                          q.command("cat /sys/class/rtc/rtc0/since_epoch; date +%s").split())
        t1 = host_now()
        assert rtc0.startswith("rtc-pl031 9010000.rtc") and "/dev/rtc0" in rtc0 and \
            "registered as rtc0" in rtc0 and "setting system clock" in rtc0, rtc0
        assert t0 - 2 <= since <= t1 + 2 and t0 - 2 <= vm2_now <= t1 + 2, (t0, since, vm2_now, t1)
        print(f"VM2 rtc0 is rtc-pl031 9010000.rtc, since_epoch {since} and date {vm2_now} "
              f"within Service VM [{t0}, {t1}]; hwclock: {rtc0.splitlines()[2].strip()}",
              flush=True)
        # PeriphID0-3 as one word: rtc-pl031 matches 0x00041031 under 0x000fffff.
        amba = q.command("cat /sys/bus/amba/devices/9010000.rtc/id").strip()
        assert amba == "00141031", amba
        ids = peek("addr=0x9010fe0 count=8")
        assert ids == [0x31, 0x10, 0x14, 0x00, 0x0D, 0xF0, 0x05, 0xB1], ids
        t0 = host_now()
        dr = peek("addr=0x9010000")[0]
        t1 = host_now()
        assert t0 <= dr <= t1, (t0, dr, t1)
        # RTCLR moves VM2's clock a million seconds ahead; the Service VM's
        # stays where it was.
        lr = dr + 1_000_000
        peek(f"addr=0x9010008 write=1 val={lr}")
        dr_mr_lr = peek("addr=0x9010000 count=3")
        t2 = host_now()
        assert dr_mr_lr[2] == lr and lr <= dr_mr_lr[0] <= lr + (t2 - t1) + 1 and \
            t2 - t0 < 120, (t0, t1, t2, lr, dr_mr_lr)
        # Bad accesses are the guest's problem, not the DM's: a write to the
        # read-only RTCDR does nothing, no alarm is pending (RTCRIS/RTCMIS),
        # the write-only RTCICR and a reserved word read 0, and so does a
        # byte read; none of them is a miss ("unhandled 0" below).
        peek("addr=0x9010000 write=1 val=0")
        dr3 = peek("addr=0x9010000")[0]
        assert lr <= dr3 <= lr + 120, (lr, dr3)
        assert peek("addr=0x9010014 count=4") == [0, 0, 0, 0]
        assert peek("addr=0x9010001 size=1") == [0]
        print(f"VM2 rtc@9010000 amba id {amba}; RTCDR {dr} within Service VM "
              f"[{t0}, {t1}]; RTCLR {lr} -> RTCDR {dr_mr_lr[0]}, Service VM {t2}; "
              f"RTCDR write ignored, RIS/MIS/ICR/reserved and a byte read 0", flush=True)
        # Status 1 (ACKNOWLEDGE) only until virtio_console binds: read it first.
        vio = q.command("insmod /virtio.ko && insmod /virtio_ring.ko && insmod /virtio_mmio.ko && "
                        "for d in /sys/bus/virtio/devices/*; do cat $d/device $d/status; done").split()
        assert vio == ["0x0003", "0x00000001", "0x0002", "0x00000001",
                       "0x0001", "0x00000001", "0x0004", "0x00000001",
                       "0x0012", "0x00000001", "0x0022", "0x00000001",
                       "0x0029", "0x00000001"], vio
        hvc2 = q.command("insmod /virtio_console.ko && sleep 1 && "
                         "{ stty raw -echo; (sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                         "timeout 10 head -n1; wait $!; } < /dev/hvc0").strip()
        assert hvc2 == "hvc-echo-ok", hvc2
        # /proc/interrupts shows the INTID (SPI 65 + 32), both CPUs' counts.
        irq2 = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+97\s+Edge\s+virtio0$",
                         q.command("cat /proc/interrupts"), re.M)
        assert irq2 is not None and int(irq2.group(1)) + int(irq2.group(2)) > 0, irq2
        # the DM's disk (slot 1, line 98) carries an ext2 image with
        # busybox and a seed file: VM2 mounts it, runs the image's own busybox
        # under chroot (a rootfs), checks the seed against the host's md5,
        # writes ~2 MB, and finds it again after a remount -- and, below,
        # after a reboot: the bytes live in the DM's file.
        # Kernel messages (the disk's announcement, ext2's notes) share the
        # console: keep them off it, and drop any bracketed log line.
        blk = q.command("echo 1 > /proc/sys/kernel/printk && "
                        "insmod /virtio_blk.ko && insmod /ext2.ko && mkdir -p /mnt && "
                        "cat /sys/bus/virtio/devices/virtio1/status && "
                        "mount -t ext2 /dev/vda /mnt && "
                        "chroot /mnt /bin/busybox md5sum /hello.txt && "
                        "cp /bin/busybox /mnt/copy && fsync /mnt/copy && sync && umount /mnt && "
                        "mount -t ext2 /dev/vda /mnt && md5sum /mnt/copy /bin/busybox && "
                        "umount /mnt", timeout=60)
        blk = " ".join(l for l in blk.splitlines() if not l.startswith("[")).split()
        assert blk[0] == "0x0000000f" and blk[1:3] == [VBLK_SEED_MD5, "/hello.txt"] and \
            blk[3] == blk[5] and blk[4] == "/mnt/copy", blk
        irq3 = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+98\s+Edge\s+virtio1$",
                         q.command("cat /proc/interrupts"), re.M)
        assert irq3 is not None and int(irq3.group(1)) + int(irq3.group(2)) > 0, irq3
        # VM2's eth0 is the DM's virtio-net on line 99 (slot 2), its
        # other end the Service VM's tap0: each pings the other.
        png2 = q.command("insmod /failover.ko && insmod /net_failover.ko && insmod /virtio_net.ko && "
                         "ip addr add 10.0.2.2/24 dev eth0 && ip link set eth0 up && "
                         "ping -c 3 -W 3 10.0.2.1", timeout=40)
        assert re.search(r"3 packets transmitted, 3 packets received", png2), png2
        irq4 = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+99\s+Edge\s+virtio2",
                         q.command("cat /proc/interrupts"), re.M)
        assert irq4 is not None and int(irq4.group(1)) + int(irq4.group(2)) > 0, irq4
        # VM2's hwrng is the DM's virtio-rnd on line 100 (slot 3),
        # fed from the Service VM's /dev/urandom. Two 4 KiB reads: full
        # length, different, and most of the 256 byte values (a fill has one).
        rng = q.command("insmod /rng-core.ko && insmod /virtio-rng.ko && "
                        "cat /sys/class/misc/hw_random/rng_current && "
                        "head -c 4096 /dev/hwrng > /tmp/r1 && head -c 4096 /dev/hwrng > /tmp/r2 && "
                        "wc -c < /tmp/r1 && { cmp -s /tmp/r1 /tmp/r2 && echo same || echo differ; } && "
                        "od -An -tx1 -v /tmp/r1 | tr -s ' ' '\\n' | sort -u | grep -c .", timeout=30)
        rng = " ".join(l for l in rng.splitlines() if not l.startswith("[")).split()
        assert len(rng) == 4 and re.fullmatch(r"virtio_rng\.\d+", rng[0]) and \
            rng[1:3] == ["4096", "differ"] and int(rng[3]) >= 200, rng
        irq5 = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+100\s+Edge\s+virtio3$",
                         q.command("cat /proc/interrupts"), re.M)
        assert irq5 is not None and int(irq5.group(1)) + int(irq5.group(2)) > 0, irq5
        # VM2's USB stack loads; no bus yet (no host controller).
        usb2 = q.command("insmod /usb-common.ko && insmod /nls_base.ko && insmod /usbcore.ko && "
                         "insmod /xhci-hcd.ko && insmod /xhci-pci.ko && insmod /hid.ko && "
                         "insmod /usbhid.ko && insmod /hid-generic.ko && "
                         "ls /sys/bus/usb/devices | wc -l && echo usb-ok").split()
        assert usb2[-2:] == ["0", "usb-ok"], usb2
        print("VM2: USB core, xHCI and HID modules loaded, no USB bus", flush=True)
        # VM2's input device is the DM's virtio-input on line 101
        # (slot 4): the Service VM device's name, ids, properties and
        # capabilities, the DM's serial, and ABS_X's info.
        inp = q.command("insmod /evdev.ko && insmod /virtio_input.ko && sleep 1 && "
                        "ls /sys/class/input/input*/ | grep '^event' && "
                        "cat /sys/class/input/input*/uniq /sys/class/input/input*/phys").split()
        assert len(inp) == 3 and re.fullmatch(r"event\d+", inp[0]) and \
            inp[1] == "hyper-vinput-01" and re.fullmatch(r"virtio\d+/input0", inp[2]), inp
        evdev2 = f"/dev/input/{inp[0]}"
        sys2 = [l for l in q.command(INPUT_SYSFS.format(i=f"/sys/class/input/{inp[0]}/device"))
                .splitlines() if not l.startswith("[")]
        assert len(sys0) == 11 and sys2 == sys0 and sys2[0] == "hyper vinput", (sys0, sys2)
        # A reader in VM2 from before the Service VM device sends anything.
        abs2 = q.command(f"timeout 30 /vinput dump {evdev2} 9 > /tmp/ev.txt 2>&1 & echo $! > /tmp/ev.pid; "
                         "sleep 1 && cat /tmp/ev.txt").strip()
        assert abs2 == "abs -100 1023 4 8 10", abs2
        q.focus(0)
        # The DM grabbed the evdev: a Service VM reader sees none of it.
        grab = q.command(f"timeout 4 cat {evdev0} > /tmp/sos.ev & c=$!; sleep 1 && "
                         "kill -USR1 $(cat /tmp/vsrc.pid) && wait $c; wc -c < /tmp/sos.ev && "
                         "tail -1 /tmp/vsrc.log").split()
        # wait reports the reader timeout killed (ash: "Terminated").
        grab = [w for w in grab if w != "Terminated"]
        assert grab == ["0", "sent", "9"], grab
        q.focus(2)
        ev2 = [l for l in q.command("wait $(cat /tmp/ev.pid); cat /tmp/ev.txt").splitlines() if l.startswith("ev ")]
        want = [f"ev {t} {c} {v}" for t, c, v in
                ((1, 30, 1), (0, 0, 0), (1, 30, 0), (0, 0, 0), (2, 0, 5), (2, 1, -3), (0, 0, 0),
                 (3, 0, 512), (0, 0, 0))]
        assert ev2 == want, ev2
        # An LED the guest turns on (CAPSL) reaches the Service VM device.
        q.command(f"/vinput led {evdev2} 1 1")
        irq6 = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+101\s+Edge\s+virtio4$",
                         q.command("cat /proc/interrupts"), re.M)
        assert irq6 is not None and int(irq6.group(1)) + int(irq6.group(2)) > 0, irq6
        q.focus(0)
        led = q.command("sleep 1; tail -1 /tmp/vsrc.log").strip()
        assert led == "led 1 1", led
        print(f"VM2 {evdev2} is the Service VM's {evdev0} '{sys2[0]}' (ids, properties, "
              f"capabilities equal), serial {inp[1]}, ABS_X {abs2[4:]}; key, rel, abs events "
              f"arrived in order; a Service VM reader saw {grab[0]} bytes (grabbed); VM2's CAPSL "
              f"reached the source as '{led}'; virtio4 interrupts "
              f"{int(irq6.group(1)) + int(irq6.group(2))}", flush=True)
        # VM2's i2c-0 is the DM's virtio-i2c on line 102 (slot 5),
        # forwarding the Service VM's i2c-0 with only 0x50 allowed. VM2 reads
        # the register VM0 set, writes one (SMBus byte data, emulated over
        # I2C) and three bytes, and reads two back with a combined
        # write-then-read; VM0 then sees the writes. Every access to 0x51
        # fails in VM2 and no message reaches VM0's chips.
        q.focus(2)
        i2c2 = q.command("insmod /i2c-core.ko && insmod /i2c-dev.ko && insmod /i2c-virtio.ko && "
                         "cat /sys/bus/i2c/devices/i2c-0/name && i2cget -y 0 0x50 0x10 && "
                         "i2cset -y 0 0x50 0x11 0xa5 && i2ctransfer -y 0 w3@0x50 0x20 0xc0 0xde && "
                         "i2ctransfer -y 0 w1@0x50 0x10 r2", timeout=30)
        assert i2c2.splitlines()[-3:] == ["i2c_virtio at virtio bus 5", "0x5a", "0x5a 0xa5"], i2c2
        q.focus(0)
        x0 = q.command(XFERS).split()
        q.focus(2)
        deny = q.command("i2cget -y 0 0x51 0x00; echo rc=$?; i2cset -y 0 0x51 0x00 0x77; "
                         "echo rc=$?; i2ctransfer -y 0 w1@0x51 0x00 r1; echo rc=$?")
        # busybox's i2ctransfer exits 0 on a short transfer; it says so instead.
        assert re.findall(r"^rc=(\d+)$", deny, re.M) == ["1", "1", "0"] and \
            "i2ctransfer: warning: only 0/2 messages sent" in deny, deny
        irq7 = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+102\s+Edge\s+virtio5$",
                         q.command("cat /proc/interrupts"), re.M)
        assert irq7 is not None and int(irq7.group(1)) + int(irq7.group(2)) > 0, irq7
        q.focus(0)
        vm0 = q.command(f"{XFERS} && i2cget -y 0 0x51 0x00 && i2cget -y 0 0x50 0x11 && "
                        "i2ctransfer -y 0 w1@0x50 0x20 r2").split()
        assert vm0 == x0 + ["0x33", "0xa5", "0xc0", "0xde"], (x0, vm0)
        # VM2's gpiochip0 is the DM's virtio-gpio on line 103 (slot
        # 6): the Service VM's lines 1 and 3 at their own offsets, so 4 lines.
        # VM2 reads line 3, drives line 1 high and waits for an edge on 3;
        # VM0 sees line 1 high, both lines held by the DM, and raises 3; VM2
        # gets the rising edge. Lines 0 and 2 are off the list: VM2's
        # requests for them fail and VM0 has no line in use but the two.
        q.focus(2)
        g2 = q.command("insmod /gpio-virtio.ko && /vgpio /dev/gpiochip0 info && "
                       "/vgpio /dev/gpiochip0 in 3 && "
                       "{ /vgpio /dev/gpiochip0 edge 3 30 > /tmp/edge.txt 2>&1 & echo $! > /tmp/edge.pid; "
                       "/vgpio /dev/gpiochip0 out 1 1 30 > /tmp/out.txt 2>&1 & echo $! > /tmp/out.pid; "
                       "sleep 1; } && cat /tmp/out.txt")
        assert g2.splitlines()[-3:] == ["virtio6 4", "0", "out 1 1"], g2
        q.focus(0)
        g0 = q.command(f"cat {MOCK}/1 && grep hyper-dm /sys/kernel/debug/gpio && "
                       f"echo 1 > {MOCK}/3 && grep -c '^ gpio-' /sys/kernel/debug/gpio")
        g0 = [l.split() for l in g0.splitlines() if not l.startswith("[")]
        assert len(g0) == 4 and g0[0] == ["1"] and g0[3] == ["2"] and \
            g0[1][-2:] == ["out", "hi"] and g0[2][-2:] == ["in", "lo"] and \
            all("hyper-dm" in " ".join(l) for l in g0[1:3]), g0
        q.focus(2)
        g3 = q.command("wait $(cat /tmp/edge.pid); cat /tmp/edge.txt; kill $(cat /tmp/out.pid); "
                       "wait $(cat /tmp/out.pid); /vgpio /dev/gpiochip0 in 2; echo rc=$?; "
                       "/vgpio /dev/gpiochip0 out 0 1 0; echo rc=$?")
        assert "edge 3 rising value 1" in g3 and \
            re.findall(r"^rc=(\d+)$", g3, re.M) == ["1", "1"], g3
        # The lineevent comes only from line 3's interrupt handler in VM2 (vgpio
        # then frees it, and its /proc/interrupts row goes with it).
        irq8 = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+GICv3\s+103\s+Edge\s+virtio6$",
                         q.command("cat /proc/interrupts"), re.M)
        assert irq8 is not None and int(irq8.group(1)) + int(irq8.group(2)) > 0, irq8
        q.focus(0)
        png0 = q.command("ping -c 3 -W 3 10.0.2.2", timeout=40)
        assert re.search(r"3 packets transmitted, 3 packets received", png0), png0
        # A slow bus does not hold the DM's loop: VM0's chips now answer
        # 5 s late. While VM2's read of one waits in the DM's i2c worker,
        # VM2's hvc0 (the DM's virtio-console) echoes in about a second,
        # and the read completes after; a DM running I2C_RDWR on its loop
        # held the echo for the whole read. rt: the read's own time, to
        # its end (>= 4 with whole seconds), so the delay was in force.
        delay = q.command(f"echo 5000 > {REGCHIP_DELAY} && cat {REGCHIP_DELAY}").split()
        assert delay[-1:] == ["5000"], delay
        q.focus(2)
        slow = q.command("s0=$(date +%s); i2ctransfer -y 0 r1@0x50 > /tmp/slow.txt 2>&1 & sleep 0.5; "
                         "t0=$(date +%s); { stty raw -echo; (sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                         "timeout 10 head -n1; wait $!; } < /dev/hvc0; t1=$(date +%s); wait; "
                         "t2=$(date +%s); echo dt=$((t1 - t0)) rt=$((t2 - s0)); cat /tmp/slow.txt",
                         timeout=30).split()
        assert slow[-4:-2] in (["hvc-echo-ok", "dt=1"], ["hvc-echo-ok", "dt=2"]) and \
            re.fullmatch(r"rt=\d+", slow[-2]) and int(slow[-2][3:]) >= 4 and \
            re.fullmatch(r"0x[0-9a-f]{2}", slow[-1]), slow
        print(f"VM2 i2c read held by the bus for {slow[-2][3:]} s: hvc0 echoed meanwhile in "
              f"{slow[-3][3:]} s, read {slow[-1]} after", flush=True)
        # ADR-0040: the guest reboots -- PSCI SYSTEM_RESET, the DM
        # gets the lifeline event, resets the VM, reloads it and starts it
        # again -- and its shell and console come back; then it powers off
        # and the DM destroys it and exits by itself (wait: status 0). It
        # reboots with a slow i2c read in flight: the DM's reset does not
        # wait for it, and nothing of it is answered or counted.
        q.send("i2ctransfer -y 0 r1@0x50 & sleep 1; reboot -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_RESET - stopping all vCPUs\n", 30)
        q.wait(r"vm2 interactive shell", 90)
        end = time.monotonic() + 30
        while True:
            try:
                cmdline = q.command("cat /proc/cmdline", timeout=5)
                break
            except TimeoutError:
                if time.monotonic() >= end:
                    raise
                q.send("\n")
        assert "hv.vm=2" in cmdline.split(), cmdline
        q.focus(0)
        delay = q.command(f"echo 0 > {REGCHIP_DELAY} && cat {REGCHIP_DELAY}").split()
        assert delay[-1:] == ["0"], delay
        q.focus(2)
        hvc3 = q.command("insmod /virtio.ko && insmod /virtio_ring.ko && insmod /virtio_mmio.ko && "
                         "insmod /virtio_console.ko && sleep 1 && "
                         "{ stty raw -echo; (sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                         "timeout 10 head -n1; wait $!; } < /dev/hvc0").strip()
        assert hvc3 == "hvc-echo-ok", hvc3
        blk2 = q.command("echo 1 > /proc/sys/kernel/printk && "
                         "insmod /virtio_blk.ko && insmod /ext2.ko && mkdir -p /mnt && "
                         "mount -t ext2 /dev/vda /mnt && md5sum /mnt/copy && umount /mnt",
                         timeout=60)
        blk2 = " ".join(l for l in blk2.splitlines() if not l.startswith("[")).split()
        assert blk2 == [blk[3], "/mnt/copy"], blk2    # survived the reboot
        # the RTC keeps VM2's time across its reset, like a
        # battery-backed one: the DM did not reload it.
        dr4 = peek("addr=0x9010000")[0]
        assert lr <= dr4 <= lr + 600, (lr, dr4)
        # the shared memory outlives VM2's reset (it is the Service
        # VM's), and the re-enumerated device still reaches it.
        assert q.command(f"echo 1 > {dev}/enable && {r2} 4 0xffffc").split() == ["0xc0ffee02"]
        # the reset cleared the LPI side, so the rebooted kernel
        # probed the ITS again and did not find LPIs left enabled.
        its2 = [l for l in q.command("dmesg | grep -E 'ITS|LPI'").splitlines() if l]
        assert any("ITS [mem 0x08080000-0x0809ffff]" in l for l in its2) and \
            not [l for l in its2 if re.search(r"(?i)error|fail|bug|corrupt|disabl|enabled", l)], its2
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        q.command("wait $(cat /tmp/dm2.pid)", timeout=30)
        q.command("kill $(cat /tmp/vsrc.pid)")     # the source, after the DM let go
        # VM2's power-off message reached a log buffer with ACRN's
        # prefix, and every reader stopped cleanly on SIGTERM.
        err = q.command("killall -TERM hyper-trace; while pidof hyper-trace > /dev/null; do sleep 1; done; cat /tmp/hvlog.err")
        logs = re.findall(r"^hyper-trace: acrn_hvlog_(\d+): (\d+) entries, found full \d+ times$",
                          err, re.M)
        assert sorted(int(c) for c, _ in logs) == list(range(PCPUS)), err
        hvlog = q.command("grep -h 'PSCI: VM2 SYSTEM_OFF' /tmp/hvlog/acrn_hvlog_*")
        off = re.search(r"^\[(\d+)us\]\[cpu=(\d+)\]\[sev=5\]\[seq=(\d+)\]:"
                        r"\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs$", hvlog, re.M)
        assert off is not None and int(off.group(2)) < PCPUS, hvlog
        print(f"HSM log {off.group(0)}", flush=True)
        log2 = q.command("cat /tmp/dm2.log").splitlines()
        # every probe of the disk, the NIC, the console and the input
        # device (boot, reboot) negotiated both ring features: indirect
        # descriptors and event indices.
        ring2 = {l for l in log2 if " ring features " in l}
        assert ring2 == {"virtio-blk: ring features indirect_desc 1 event_idx 1",
                         "virtio-net: ring features indirect_desc 1 event_idx 1",
                         "virtio-console: ring features indirect_desc 1 event_idx 1",
                         "virtio-input: ring features indirect_desc 1 event_idx 1"}, log2
        dm2 = [l for l in log2 if l.startswith("dm: ")]
        # the one miss is the bus-1 read above, nothing else.
        miss = [l for l in dm2 if " unhandled " in l and not l.startswith("dm: vm2 stopped")]
        # and the read of BAR2's old place while it was moved.
        assert miss == ["dm: vm2 unhandled read 0x3f100000 size 4",
                        f"dm: vm2 unhandled read 0x{bars[6]:x} size 4"], dm2
        # the DM reports what VM2 got, once (its reboot keeps it).
        assert [l for l in dm2 if " affinity " in l] == ["dm: vm2 affinity 3,2"], dm2
        # its RAM came from the Service VM's 2 MB pages (64 reserved at boot)
        assert [l for l in dm2 if " RAM in " in l] == ["dm: vm2: RAM in 2 MB pages"], dm2
        dm2 = [l for l in dm2 if l not in miss and " BAR2 at " not in l and " affinity " not in l
               and " RAM in " not in l]
        ok = len(dm2) == 18
        con2 = re.fullmatch(r"dm: vm2 hvc0 tx (\d+) rx (\d+)", dm2[6]) if ok else None
        vda2 = re.fullmatch(r"dm: vm2 vda reads (\d+) writes (\d+) flushes (\d+) errors 0",
                            dm2[7]) if ok else None
        # the disk's notifies (0xb000250, data 0) were completed in the HSM
        # too: VM2's vCPU never waited on a file read or write.
        bkick2 = re.fullmatch(r"dm: vm2 blk notify io_req 0 ioeventfd (\d+) irqfd (\d+)",
                              dm2[8]) if ok else None
        net2 = re.fullmatch(r"dm: vm2 net tx (\d+) rx (\d+) dropped (\d+)", dm2[9]) if ok else None
        # the NIC's notifies too (0xb000450, data 0 for RX and 1 for TX)
        # were all completed in the HSM, its interrupts sent through the irqfd.
        nkick2 = re.fullmatch(r"dm: vm2 net notify io_req 0 ioeventfd (\d+) irqfd (\d+)",
                              dm2[10]) if ok else None
        rng2 = re.fullmatch(r"dm: vm2 rng bytes (\d+) refused 0", dm2[11]) if ok else None
        # every QueueNotify of the rng (0xb000650, data 0) was
        # completed in the HSM -- none reached the DM as an io_req -- and
        # every completion went out through the irqfd. The HSM logged its
        # side when VM2's destroy dropped them; the requests it completed
        # itself are in its handled count too.
        kick2 = re.fullmatch(r"dm: vm2 rng notify io_req 0 ioeventfd (\d+) irqfd (\d+)",
                             dm2[12]) if ok else None
        k2 = q.command("dmesg | grep -E 'hsm: vm2 (ioeventfd|irqfd) '")
        sig2 = re.findall(r"hsm: vm2 ioeventfd 0xb000650/4 data 0x0 signalled (\d+)$", k2, re.M)
        inj2 = re.findall(r"hsm: vm2 irqfd line 100 injected (\d+)$", k2, re.M)
        nsig2 = re.findall(r"hsm: vm2 ioeventfd 0xb000450/4 data 0x[01] signalled (\d+)$", k2, re.M)
        ninj2 = re.findall(r"hsm: vm2 irqfd line 99 injected (\d+)$", k2, re.M)
        bsig2 = re.findall(r"hsm: vm2 ioeventfd 0xb000250/4 data 0x0 signalled (\d+)$", k2, re.M)
        binj2 = re.findall(r"hsm: vm2 irqfd line 98 injected (\d+)$", k2, re.M)
        assert bkick2 and len(bsig2) == 1 and len(binj2) == 1 and \
            0 < int(bkick2.group(1)) <= int(bsig2[0]) and \
            0 < int(binj2[0]) <= int(bkick2.group(2)), (dm2, k2)
        assert nkick2 and len(nsig2) == 2 and len(ninj2) == 1 and \
            0 < int(nkick2.group(1)) <= sum(map(int, nsig2)) and \
            0 < int(ninj2[0]) <= int(nkick2.group(2)), (dm2, k2)
        assert kick2 and len(sig2) == 1 and len(inj2) == 1 and \
            0 < int(kick2.group(1)) <= int(sig2[0]) and 0 < int(inj2[0]) <= int(kick2.group(2)), \
            (dm2, k2)
        # the nine events, the one LED, nothing refused.
        inp2 = dm2[13] == "dm: vm2 input events 9 status 1 refused 0" if ok else None
        # no BAR2 access ever reached the DM; it followed every
        # decode change (boot, the move and back, the reboot) and BAR2 is
        # mapped at the end.
        # the doorbell's MSIs -- delivered, and dropped by the vITS.
        shm2 = re.fullmatch(r"dm: vm2 ivshmem maps (\d+) unmaps (\d+) trapped 0 "
                            rf"msix sent {msix_sent} refused {msix_refused}", dm2[14]) \
            if ok else None
        shm2 = shm2 and int(shm2.group(1)) == int(shm2.group(2)) + 1 and int(shm2.group(2)) >= 2
        # VM2's six requests to 0x50 went through, and the slow read; 0x51
        # was denied three times (byte-data read, write, i2ctransfer) and the
        # read halves of the two write-then-read groups failed without
        # reaching the adapter. The read cut by the reboot is not counted.
        i2c3 = dm2[15] == "dm: vm2 i2c ok 7 failed 2 denied 3 refused 0" if ok else None
        # VM2's 17 requests on lines 1 and 3 all went through (the last frees
        # line 1 when its holder is ended); 8 on
        # 0 and 2 were refused (gpiolib reads both directions at probe; each
        # failed request reads the direction, sets it -- or, for out, the
        # value first -- and frees the line); one edge.
        gpio3 = dm2[16] == "dm: vm2 gpio ok 17 failed 0 refused 8 malformed 0 events 1" \
            if ok else None
        st2 = re.fullmatch(r"dm: vm2 stopped, io_req (\d+) unhandled 2 hsm (\d+)",
                           dm2[17]) if ok else None
        # fsync on ext2 reaches the disk as a FLUSH request.
        # Six pings each way, at least: frames both ways through the DM.
        assert con2 and vda2 and int(vda2.group(2)) > 0 and int(vda2.group(3)) > 0 and \
            net2 and int(net2.group(1)) >= 6 and int(net2.group(2)) >= 6 and st2 and shm2 and inp2 and i2c3 and \
            gpio3 and \
            rng2 and int(rng2.group(1)) >= 2 * 4096 and dm2[0] == "dm: vm2 created, 128 MB at 0x40000000" and \
            dm2[1].startswith("dm: vm2 started, kernel ") and \
            dm2[2] == "dm: vm2 reset by the guest" and dm2[3] == dm2[1] and \
            dm2[4] == "dm: vm2 powered off" and dm2[5] == "dm: vm2 destroyed" and \
            con2.group(1) == con2.group(2) == str(3 * len("hvc-echo-ok\n")) and \
            int(st2.group(2)) == int(st2.group(1)) + int(sig2[0]) + sum(map(int, nsig2)) + \
            int(bsig2[0]), dm2
        print(f"VM2 Linux reached its shell, MemTotal {int(mem.group(1)) // 1024} MB, "
              f"CPUs 0-1; {dm2[1][4:]}", flush=True)
        print(f"VM2 hvc0 echo ok on line 97 (slot 0), virtio0 interrupts "
              f"{int(irq2.group(1)) + int(irq2.group(2))}; {dm2[6][4:]}; {dm2[17][4:]}", flush=True)
        print(f"after VM2's reboot its reply was still there; {dm2[14][4:]}", flush=True)
        print(f"virtio-input: {dm2[13][4:]}", flush=True)
        print("VM2 reboot -> DM reset, reloaded, shell and hvc0 back; poweroff -> "
              "DM destroyed it and exited 0", flush=True)
        print(f"VM2 mounted ext2 from virtio-blk (line 98), chroot md5 ok, 2 MB copy "
              f"intact after remount and reboot, virtio1 interrupts "
              f"{int(irq3.group(1)) + int(irq3.group(2))}; {dm2[7][4:]}; {dm2[8][4:]}, "
              f"HSM signalled {bsig2[0]}, injected {binj2[0]}", flush=True)
        print(f"VM2 <-> Service VM ping 3/3 both ways over virtio-net (line 99) and tap0, "
              f"virtio2 interrupts {int(irq4.group(1)) + int(irq4.group(2))}; {dm2[9][4:]}; "
              f"{dm2[10][4:]}, HSM signalled {'+'.join(nsig2)}, injected {ninj2[0]}", flush=True)
        print(f"VM2 hwrng {rng[0]} (line 100), two 4 KiB reads differ, {rng[3]} distinct "
              f"byte values, virtio3 interrupts {int(irq5.group(1)) + int(irq5.group(2))}; "
              f"{dm2[11][4:]}", flush=True)
        print(f"VM2's rng notifies all through the ioeventfd, completions through the "
              f"irqfd -- {dm2[12][4:]}; HSM signalled {sig2[0]}, injected {inj2[0]}; "
              f"{dm2[17][4:]} (hsm = io_req + {sig2[0]} + {sum(map(int, nsig2))} + {bsig2[0]} "
              f"kernel-handled)", flush=True)
        print(f"VM2 i2c-0 over virtio-i2c (line 102), virtio5 interrupts "
              f"{int(irq7.group(1)) + int(irq7.group(2))}: read 0x5a, wrote 0x11 and 0x20-0x21, "
              f"write-then-read ok, VM0 sees them; 0x51 failed x3 in VM2, VM0's chips got "
              f"{x0[0]} -> {vm0[0]} messages, 0x51 still 0x33; {dm2[15][4:]}", flush=True)
        print(f"VM2 gpiochip0 over virtio-gpio (line 103), virtio6 interrupts "
              f"{int(irq8.group(1)) + int(irq8.group(2))}: line 1 set out high (VM0 reads 1, "
              f"held by hyper-dm), line 3 read 0 then VM0's rising edge reached VM2 as an "
              f"interrupt (value 1); lines 0 and 2 refused in VM2, free in VM0; {dm2[16][4:]}",
              flush=True)
        # A DM killed by SIGKILL leaves VM2 running on the RAM the HSM pins
        # for it, and a request of VM2's then waits for nobody: STOP and
        # DESTROY both answer EBUSY. `--reclaim` takes VM2 back (attach,
        # serve what is owed, stop, pause, destroy); it is refused with its
        # DM alive, for a VM no DM launched, and with any launch option.
        q.focus(0)
        # Its lines go to a pipe nobody reads, with room for two pages: VM2
        # fills it by having its console negotiate again (a line of 59
        # bytes each time), and is served on.
        q.command("mkfifo /tmp/dmr.ff && { sleep 100000 <>/tmp/dmr.ff & } && echo $! > /tmp/dmr.rd && "
                  "head -c 57344 /dev/zero > /tmp/dmr.ff && "
                  f"{{ /hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--vcon > /tmp/dmr.ff 2>&1 & echo $! > /tmp/dmr.pid; }")
        vm2_shell(q)
        q.command("insmod /virtio.ko && insmod /virtio_ring.ko && insmod /virtio_mmio.ko && insmod /virtio_console.ko")
        t0 = time.monotonic()
        q.command("cd /sys/bus/virtio/drivers/virtio_console && d=$(ls -d virtio*) && for i in $(seq 200); do "
                  "echo $d > unbind && echo $d > bind || break; done; cd /; test $i = 200", timeout=60)
        took = time.monotonic() - t0
        q.focus(0)
        busy = dm_says(q.command("/hyper-dm --vmid 2 --reclaim; echo rc=$?; "
                                 "kill -0 $(cat /tmp/dmr.pid) && echo rc=alive"))
        assert busy == ["dm: vm2 reclaim: its device model is still running", "rc=1", "rc=alive"], busy
        q.focus(2)
        assert "hv.vm=2" in q.command("cat /proc/cmdline").split(), "VM2 after a refused reclaim"
        q.focus(0)
        static = dm_says(q.command("/hyper-dm --vmid 1 --reclaim; echo rc=$?; "
                                   "/hyper-dm --vmid 0 --reclaim; echo rc=$?"))
        assert static == ["dm: vm1 reclaim: not a post-launched VM", "rc=1",
                          "dm: vm0 reclaim: not a post-launched VM", "rc=1"], static
        mixed = dm_says(q.command("/hyper-dm --vmid 2 --reclaim --kernel /vm2/Image; echo rc=$?; "
                                  "/hyper-dm --vmid 2 --vcon --reclaim; echo rc=$?"))
        assert [l[:15] for l in mixed] == ["usage: hyper-dm", "rc=2"] * 2, mixed
        q.focus(1)
        assert "hv.vm=1" in q.command("cat /proc/cmdline").split(), "VM1 after a refused reclaim"
        q.focus(0)

        def huge():
            got = re.findall(r"^HugePages_(?:Total|Free):\s+(\d+)$",
                             q.command("grep -E '^HugePages_(Total|Free):' /proc/meminfo"), re.M)
            return tuple(int(v) for v in got)
        total, free = huge()
        assert total >= 64 and free == total - 64, (total, free)    # VM2's 128 MB in 2 MB pages
        kill = dm_says(q.command("kill -9 $(cat /tmp/dmr.pid); wait $(cat /tmp/dmr.pid); echo rc=$?"))
        assert kill == ["rc=137"], kill
        full = q.command("timeout 2 cat /tmp/dmr.ff | wc -c; kill $(cat /tmp/dmr.rd); rm /tmp/dmr.ff")
        full = int(re.search(r"^\d+$", full, re.M).group())     # the shell says "Terminated" too
        assert full > 57344 + 4000, f"{full} bytes in the pipe: it had room to the end"
        print(f"VM2's console bound 200 times in {took:.1f} s, its DM's log in a pipe nobody read ({full} bytes)",
              flush=True)
        assert huge() == (total, free), "the dead DM's RAM is still pinned"
        # an ECAM read: the dead DM's host bridge, a request nobody takes
        q.focus(2)
        q.send("od -An -tx4 -N4 /sys/bus/pci/devices/0000:00:00.0/config &\n")
        end = time.monotonic() + 15
        while not blocked_io(sched := hv_sched(q)):
            assert time.monotonic() < end, sched
            time.sleep(1)
        q.focus(0)
        rec = dm_says(q.command("/hyper-dm --vmid 2 --reclaim; echo rc=$?", 60))
        assert rec[0].startswith("dm: vm2 attached, ABI ") and \
            "dm: vm2 unhandled read 0x3f000000 size 4" in rec and \
            "dm: vm2 destroyed" in rec and rec[-1] == "rc=0", rec
        assert huge() == (total, total), "VM2's RAM not back"
        q.topology()                    # VM1 on, VM2 EMPTY again
        q.focus(0)
        print(f"SIGKILLed DM: VM2 kept running on {total - free} pinned 2 MB pages, vCPU 2.{blocked_io(sched)[0]} "
              f"BLOCKED_IO on an ECAM read; --reclaim refused with the DM alive, for VM1 and VM0, with "
              f"launch options; then served it, destroyed VM2, {total} of {total} pages free (the "
              f"real-time VM2 below launches on them)", flush=True)
        # a real-time VM gets nothing the DM emulates -- with --rtvm
        # an emulated device is refused before the DM opens the HSM.
        ref = q.command("/hyper-dm --vmid 2 --kernel /vm2/Image --vblk /vm2/disk.img "
                        "--cpu_affinity 3,2 --rtvm; echo rc=$?").splitlines()
        assert ref == ["dm: vm2 real-time: --vblk refused, the device model would emulate it",
                       "rc=1"], ref
        # the PMU is a real-time VM's only: --pmu without --rtvm is a usage
        # error, and the Service VM, from which the hypervisor hides it,
        # has no PMU to count with.
        ref = q.command("/hyper-dm --vmid 2 --kernel /vm2/Image --cpu_affinity 3,2 --pmu; "
                        "echo rc=$?").splitlines()
        assert ref[0].startswith("usage: hyper-dm") and ref[-1] == "rc=2", ref
        # --tee comes with the affinity; behind plain QEMU there is no
        # OP-TEE (its PSCI model answers VM_CREATED NOT_SUPPORTED): refused,
        # EINVAL, at the affinity, and VM2 destroyed (the next launch works).
        ref = q.command("/hyper-dm --vmid 2 --kernel /vm2/Image --tee; echo rc=$?").splitlines()
        assert ref[0].startswith("usage: hyper-dm") and ref[-1] == "rc=2", ref
        ref = q.command("/hyper-dm --vmid 2 --kernel /vm2/Image --cpu_affinity 3,2 --tee; "
                        "echo rc=$?").splitlines()
        assert "dm: vm2 affinity 3,2: Invalid argument" in ref and ref[-1] == "rc=1", ref
        nopmu = q.command("/pmu_count; echo rc=$?").splitlines()
        assert nopmu == ["pmu_count: perf_event_open: No such file or directory", "rc=1"], nopmu
        # VM2 real-time on pCPUs 3 and 2 with no device of
        # the DM's -- no RTC, no PCI bus, no io_req client. A collector holds
        # its pCPUs' trace buffers from before VM_CREATE to its shell; the
        # first VM2's records left in them are drained before.
        q.command("mkdir -p /tmp/drain /tmp/sched && /hyper-trace 1 /tmp/drain /dev/acrn_trace_2 "
                  "/dev/acrn_trace_3 > /dev/null 2>&1; "
                  "(/hyper-trace 0 /tmp/sched /dev/acrn_trace_2 /dev/acrn_trace_3 > /tmp/sched.err 2>&1 &)")
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--cpu_affinity 3,2 --rtvm --pmu > /tmp/dm3.log 2>&1 & echo $! > /tmp/dm3.pid")
        vm2_shell(q)
        dt3 = q.command(DT_NODES).split()
        assert dt3 == ["apb-clk", "chosen", "cpus", "interrupt-controller@8000000",
                       "memory@40000000", "pl011@9000000", "pmu", "psci", "timer",
                       "watchdog@90c0000"], dt3
        # and it counts with the PMU passed through (--pmu).
        cyc = q.command("/pmu_count; echo rc=$?").splitlines()
        cycles = re.fullmatch(r"pmu_count: cycles (\d+)", cyc[0]) if cyc else None
        assert cycles and int(cycles.group(1)) > 0 and cyc[-1] == "rc=0", cyc
        # and samples: Linux takes the PMU's overflow interrupt, linked to
        # the physical PPI 23, every 100000 cycles.
        # (TCG is slow: the kernel may log that it lowers the sample rate.)
        smp = q.command("/pmu_count sample; echo rc=$?; grep arm-pmu /proc/interrupts").splitlines()
        irq = [l for l in smp if l.endswith("arm-pmu")]
        pmu_irqs = sum(int(x) for x in irq[0].split(":", 1)[1].split()[:2]) if len(irq) == 1 else 0
        assert "rc=0" in smp and pmu_irqs > 0, smp
        # No quantum, and an idle vCPU's WFI does not trap: a spin on each
        # vCPU keeps its guest tick, and so its timer exits, going.
        q.command("for c in 1 2; do taskset $c sh -c 'while :; do :; done' & done")
        q.focus(0)
        # every pick-and-enter on pCPUs 2-3 since before VM2 existed
        # was VM2's own vCPU of that pCPU, and none followed a preemption --
        # no other vCPU switched in, no quantum expired. Its affinity is
        # fixed once it runs (-EINVAL).
        st = q.command("pkill -TERM -f 'hyper-trace 0 /tmp/sched'; while pgrep -f 'hyper-trace 0 /tmp/sched' > /dev/null; "
                      "do sleep 1; done; cat /tmp/sched.err")
        st = sorted(re.findall(r"^hyper-trace: acrn_trace_(\d+): (\d+) entries, found full 0 times$",
                               st, re.M))
        assert [c for c, _ in st] == ["2", "3"], st
        rt = {c: sched_picks(q.command(SCHED_PICKS.format(bb="", f=f"/tmp/sched/acrn_trace_{c}")))
              for c in (2, 3)}
        assert set(rt[3]) == {(3, 2, 0)} and set(rt[2]) == {(2, 2, 1)}, rt
        late = q.command("/hsm_test 0 affinity 2 2,3").strip()
        assert late == "HSM: vm0 affinity 2,3=-22", late
        print(f"real-time VM2 at its shell, the PMU passed through ({cycles.group(1)} user cycles "
              f"counted, {pmu_irqs} overflow interrupts sampling; the Service VM has none, --pmu "
              f"alone refused); picks on pCPU3 only vm2 vCPU0 "
              f"({rt[3][(3, 2, 0)]}), on pCPU2 only vm2 vCPU1 ({rt[2][(2, 2, 1)]}), none preempted, "
              f"in {', '.join(f'pCPU{c} {n}' for c, n in st)} entries; refusals "
              f"{' '.join(aff[2].split()[3:7])}, {aff[0].split()[-1]} before create, "
              f"{aff[3].split()[-1]} static, {late.split()[-1]} started", flush=True)
        # the real-time VM2 has the hypervisor's SP805 all the same:
        # Linux's sp805_wdt binds and /dev/watchdog0 appears (the pinned
        # kernel has no watchdog: core and driver are modules).
        q.focus(2)
        q.command("pkill -f 'while :; do :; done'; wait")
        # (The kernel's own lines -- taint, "registration successful" -- come first.)
        wd = q.command("insmod /watchdog.ko && insmod /sp805_wdt.ko && [ -c /dev/watchdog0 ] && "
                       "echo dev-ok && basename $(readlink /sys/bus/amba/devices/90c0000.watchdog/driver)")
        assert wd.split()[-2:] == ["dev-ok", "sp805-wdt"] and \
            "sp805-wdt 90c0000.watchdog: registration successful" in wd, wd
        # RESEN clear: the timeouts only raise the line. A 1M-tick load
        # (44 ms) runs for a second, from the background while the console
        # is the EL2 shell's, so VM2 is given no other line meanwhile: its
        # vCPUs' LINE count goes up by the one rise, RIS and MIS read 1, and
        # nothing is reset.
        peek = "insmod /mmio_peek.ko {} && cat /sys/module/mmio_peek/parameters/val && rmmod mmio_peek"
        q.command(peek.format("addr=0x90c0c00 write=1 val=0x1acce551"))  # WDOGLock: unlock
        q.command("(sleep 3; " + peek.format("addr=0x90c0000 count=3 write=1 val=0x100000,0,1") +
                  "; sleep 1; insmod /mmio_peek.ko addr=0x90c0008 count=4 && "
                  "cat /sys/module/mmio_peek/parameters/val > /tmp/wdt.val && rmmod mmio_peek; " +
                  peek.format("addr=0x90c0008 count=2 write=1 val=0,1") +
                  ") > /dev/null 2>&1 & echo $! > /tmp/wdt.pid")
        q.enter_shell()
        l0 = vm_lines(q, 2)
        time.sleep(8)
        l1 = vm_lines(q, 2)
        q.focus(2)
        ctl = [int(v) for v in q.command("wait $(cat /tmp/wdt.pid); cat /tmp/wdt.val").strip().split(",")]
        assert l1 - l0 == 1 and ctl == [1, 0, 1, 1], (l0, l1, ctl)      # ctrl, -, RIS, MIS
        assert "vwdt: VM2 timed out" not in q.transcript
        # a real-time VM's DM serves no io_req, so nothing it reads is
        # forwarded: at the address of the RTC a non-real-time VM2 gets
        # (0x9010000) it takes an external abort instead of waiting
        # (BLOCKED_IO) for good.
        # The watchdog's reset below boots it again without the oops.
        mark = len(q.transcript)
        rc = abort_rc(q, "insmod /mmio_peek.ko addr=0x9010000")
        assert rc == "139", f"real-time VM2's insmod not killed by an abort: {rc} " \
            f"{q.transcript[mark:][-600:]!r}"
        oops = q.command("dmesg | grep 'Internal error'")   # no colon: its echo is no panic match
        assert SEA_OOPS in oops, oops
        sea2 = q.transcript[mark:]          # the panic check below excludes it
        assert sea_only(sea2), sea2[-2000:]
        print("real-time VM2 read 0x9010000, its DM serves nothing: synchronous external "
              "abort, the kernel killed insmod", flush=True)
        # --reclaim with VM2's DM alive: refused -- a real-time VM's DM
        # never attaches, the lifeline registration it holds tells. VM2
        # runs on, and its DM still gets its power events: the reset below.
        q.focus(0)
        busy = dm_says(q.command("/hyper-dm --vmid 2 --reclaim; echo rc=$?; "
                                 "kill -0 $(cat /tmp/dm3.pid) && echo rc=alive"))
        assert busy == ["dm: vm2 reclaim: its device model is still running", "rc=1", "rc=alive"], busy
        q.focus(2)
        assert "hv.vm=2" in q.command("cat /proc/cmdline").split(), "VM2 after a refused reclaim"
        # Kicked every second against a 4 s timeout (2 s a stage), it runs
        # on; once the kicks stop (SIGKILL: no magic close), the hypervisor
        # resets it and its DM, as for the guest's own reboot, starts it again.
        q.command("watchdog -T 4 -t 1 /dev/watchdog0 && sleep 8")
        assert "vwdt: VM2 timed out" not in q.transcript and \
            "hv.vm=2" in q.command("cat /proc/cmdline").split()
        t0 = time.monotonic()
        q.send("killall -9 watchdog\n")
        q.wait(r"\[hv\] vwdt: VM2 timed out twice - reset\n", 30)    # may follow the prompt
        took = time.monotonic() - t0
        assert 1.0 <= took <= 10.0, took
        vm2_shell(q)
        print(f"real-time VM2: sp805_wdt bound, /dev/watchdog0; RESEN clear: "
              f"ctrl/RIS/MIS {ctl[0]}/{ctl[2]}/{ctl[3]} after 1 s, VM2 LINE {l0} -> {l1}, no "
              f"reset; kicked 8 s against 4 s, no reset; kicks stopped -> hypervisor reset "
              f"in {took:.1f} s, DM restarted it, shell back", flush=True)
        q.command("for c in 1 2; do taskset $c sh -c 'while :; do :; done' & done")
        q.focus(0)
        # The watchdog's run filled pCPUs 2-3's trace buffers: drained before.
        q.command("/hyper-trace 1 /tmp/drain /dev/acrn_trace_2 /dev/acrn_trace_3 > /dev/null 2>&1")
        # its DM stopped (SIGSTOP), VM2 runs on. Over 2 s its pCPUs
        # record its exits -- a pick, if any, still its own vCPU, never
        # preempted -- and in VM2 both vCPUs' timer interrupts count on.
        # The sleep takes dm3's SIGCHLD: ash (PID 1) installs it without
        # SA_RESTART, so landing on the END printf's write it drops END.
        q.command("kill -STOP $(cat /tmp/dm3.pid) && sleep 1")
        assert q.command(PROC_STATE.format(bb="", pid="/tmp/dm3.pid")).strip() == "T"
        win = q.command("mkdir -p /tmp/rt && /hyper-trace 2 /tmp/rt /dev/acrn_trace_2 /dev/acrn_trace_3 2>&1",
                        timeout=60)
        got = dict(re.findall(r"^hyper-trace: acrn_trace_(\d+): (\d+) entries, found full 0 times$",
                              win, re.M))
        assert sorted(got) == ["2", "3"] and all(int(n) >= 64 for n in got.values()), win
        pk = {c: sched_picks(q.command(SCHED_PICKS.format(bb="", f=f"/tmp/rt/acrn_trace_{c}")))
              for c in (2, 3)}
        assert set(pk[3]) <= {(3, 2, 0)} and set(pk[2]) <= {(2, 2, 1)}, pk
        q.focus(2)
        t0 = timer_counts(q.command("grep arch_timer /proc/interrupts"))
        t1 = timer_counts(q.command("sleep 2; grep arch_timer /proc/interrupts"))
        assert all(b > a for a, b in zip(t0, t1)), (t0, t1)
        q.focus(0)
        assert q.command(PROC_STATE.format(bb="", pid="/tmp/dm3.pid")).strip() == "T"
        # As in ACRN, a DM does not destroy a running RTVM: SIGTERM ends
        # the DM, not VM2, which needs nothing of it and runs on.
        dm3 = q.command("kill -CONT $(cat /tmp/dm3.pid) && sleep 1; kill -TERM $(cat /tmp/dm3.pid); "
                        "wait $(cat /tmp/dm3.pid); echo rc=$?; cat /tmp/dm3.log", timeout=30)
        dm3 = [l for l in dm3.splitlines() if l.startswith(("dm: ", "rc=")) and " RAM in " not in l]
        # (the watchdog's reset in between, served as the guest's own.)
        assert len(dm3) == 7 and dm3[:3] == ["rc=0", "dm: vm2 created, 128 MB at 0x40000000",
                                             "dm: vm2 affinity 3,2, real-time"] and \
            dm3[3].startswith("dm: vm2 started, kernel ") and \
            dm3[4] == "dm: vm2 reset by the guest" and \
            dm3[5].startswith("dm: vm2 started, kernel ") and \
            dm3[6] == "dm: vm2 real-time, left running", dm3
        q.focus(2)
        t2 = timer_counts(q.command("sleep 1; grep arch_timer /proc/interrupts"))
        assert all(b > a for a, b in zip(t1, t2)), (t1, t2)
        # Nobody manages it now: --reclaim takes it back, still running.
        q.focus(0)
        gone = dm_says(q.command("/hyper-dm --vmid 2 --reclaim; echo rc=$?", 60))
        assert gone[0].startswith("dm: vm2 attached, ABI ") and \
            gone[1:] == ["dm: vm2 destroyed", "rc=0"], gone
        print(f"--rtvm with --vblk refused; real-time VM2's tree {' '.join(dt3)}; "
              f"its DM stopped: pCPU2 {got['2']}, pCPU3 {got['3']} trace entries in 2 s, picks "
              f"{sum(pk[2].values())}/{sum(pk[3].values())} its own, none preempted, arch_timer "
              f"{t0} -> {t1}; --reclaim refused while its DM lived, the watchdog reset still its DM's; "
              f"SIGTERM: {dm3[6][4:]}, arch_timer -> {t2}; then --reclaim destroyed it", flush=True)
        # The Service VM's own USB: the qemu-xhci the hypervisor gives it
        # (board.h BOARD_SERVICE_PT, behind root port 00:0d.0) with QEMU's
        # USB keyboard on its first port, driven through the vITS's MSI-X.
        svmusb = q.command("insmod /usb-common.ko && insmod /nls_base.ko && insmod /usbcore.ko && "
                           "insmod /xhci-hcd.ko && insmod /xhci-pci.ko && sleep 2; d=/sys/bus/usb/devices/1-1; "
                           "echo U: $(cat $d/idVendor $d/idProduct $d/speed); echo U: $(cat $d/product); "
                           "echo U: $(ls /dev/bus/usb/001); "
                           "echo U: $(grep -c 'ITS-PCI-MSIX-0000:00:0d.0.*xhci_hcd' /proc/interrupts)", timeout=30)
        svmusb = [l[3:] for l in svmusb.splitlines() if l.startswith("U: ")]
        assert len(svmusb) == 4 and svmusb[:3] == ["0627 0001 480", "QEMU USB Keyboard", "001 002"] and \
            svmusb[3].isdigit() and int(svmusb[3]) > 0, svmusb
        # its own driver, usbhid, holds the keyboard until a DM takes it
        hid0 = q.command("insmod /hid.ko && insmod /usbhid.ko && sleep 1; "
                         "echo D: $(readlink /sys/bus/usb/devices/1-1:1.0/driver)")
        hid0 = [l[2:].strip().rsplit("/", 1)[-1] for l in hid0.splitlines() if l.startswith("D:")]
        assert hid0 == ["usbhid"], hid0
        print(f"Service VM: xhci_hcd at 00:0d.0 on {svmusb[3]} MSI-X vectors, "
              "1-1 the QEMU USB Keyboard (0627:0001, 480 Mbit/s) at /dev/bus/usb/001/002, "
              "usbhid bound", flush=True)
        # VM2 with four vCPUs, two on each of pCPUs 2 and 3: the DM's tree
        # has as many CPUs as --cpu_affinity names, and the guest brings
        # all four up through PSCI CPU_ON (a CPU is online once it ran).
        # Its NIC is on the Service VM's vhost-net: the frames of a ping
        # each way pass vhost, not the DM, which only forwards vhost's
        # completions as interrupts. Its socket device (CID 3) is on the
        # Service VM's vhost-vsock: 64 KiB echoed each way.
        # Its USB tablet's input is a uinput device of the Service VM's,
        # which /vinput creates and drives; the DM opens and grabs its evdev.
        tsrc = q.command("(/vinput src 'hyper tablet src' > /tmp/tsrc.log 2>&1 & echo $! > /tmp/tsrc.pid) && "
                         "sleep 1 && cat /tmp/tsrc.log")
        evdev5 = re.findall(r"^/dev/input/event\d+$", tsrc, re.M)
        assert len(evdev5) == 1, tsrc
        evdev5 = evdev5[0]
        # The Service VM's console quiet from here on: VM2's port reset of
        # a lent device resets it in the Service VM, whose usbcore logs
        # each ("reset ... USB device"), a line that could split one of
        # VM2's that a step compares.
        q.command("echo 1 > /proc/sys/kernel/printk")
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  f"--vnet tap0,vhost --vsock 3 --vusb-tablet {evdev5} --vusb-pt /dev/bus/usb/001/002 "
                  "--cpu_affinity 2,3,2,3 "
                  "> /tmp/dm5.log 2>&1 & echo $! > /tmp/dm5.pid")
        tap = q.command("for i in 1 2 3 4 5; do ip link show tap0 >/dev/null 2>&1 && break; "
                        "sleep 1; done; ip link set tap0 up && ip addr add 10.0.2.1/24 dev tap0 "
                        "&& echo tap0-ok || cat /tmp/dm5.log", timeout=20)
        assert "tap0-ok" in tap, tap
        vm2_shell(q)
        online = q.command("cat /sys/devices/system/cpu/online").strip()
        assert online == "0-3", online
        # no console on this VM2: its init loaded no virtio core either
        png5 = q.command("insmod /virtio.ko && insmod /virtio_ring.ko && insmod /virtio_mmio.ko && "
                         "insmod /failover.ko && insmod /net_failover.ko && insmod /virtio_net.ko && "
                         "ip addr add 10.0.2.2/24 dev eth0 && ip link set eth0 up && "
                         "ping -c 3 -W 3 10.0.2.1", timeout=40)
        assert re.search(r"3 packets transmitted, 3 packets received", png5), png5
        q.focus(0)
        png5 = q.command("ping -c 3 -W 3 10.0.2.2", timeout=40)
        assert re.search(r"3 packets transmitted, 3 packets received", png5), png5
        q.command("(/vsock_echo listen 5000 > /tmp/vse0 2>&1 &)")
        q.focus(2)
        vs5 = q.command("insmod /vsock.ko && insmod /vmw_vsock_virtio_transport_common.ko && "
                        "insmod /vmw_vsock_virtio_transport.ko && sleep 1 && "
                        "/vsock_echo send 2 5000 65536", timeout=60)
        assert vs5.strip().endswith("vsock_echo: 65536 bytes echoed"), vs5
        q.command("(/vsock_echo listen 5001 > /tmp/vse2 2>&1 &)")
        q.focus(0)
        vs0 = q.command("sleep 1; /vsock_echo send 3 5001 65536", timeout=60)
        assert vs0.strip().endswith("vsock_echo: 65536 bytes echoed"), vs0
        # Its xHCI (--vusb-tablet brings one): xhci_hcd binds and registers a USB 2.0 and a
        # USB 3.0 root hub, two ports each.
        q.focus(2)
        usb5 = q.command("echo 1 > /proc/sys/kernel/printk && "
                         "insmod /usb-common.ko && insmod /nls_base.ko && insmod /usbcore.ko && "
                         "insmod /xhci-hcd.ko && insmod /xhci-pci.ko && sleep 2 && "
                         "for d in /sys/bus/pci/devices/*; do grep -q 0x0c0330 $d/class && "
                         "basename $(readlink $d/driver); done; "
                         "for b in usb1 usb2; do d=/sys/bus/usb/devices/$b; "
                         "echo $b $(cat $d/speed $d/maxchild $d/version); done")
        assert usb5.split() == ["xhci_hcd", "usb1", "480", "2", "2.00",
                                "usb2", "5000", "2", "3.00"], usb5
        hubs5 = q.command("dmesg | grep -E 'hci version|ports detected'").splitlines()
        assert len(hubs5) == 3 and "hci version 0x100 " in hubs5[0] and \
            all(l.endswith("2 ports detected") for l in hubs5[1:]), hubs5
        # The tablet on its port 1 (--vusb-tablet): enumerated as a
        # high-speed device, usbhid takes its interface and hid-generic
        # makes an input device of its report descriptor.
        tab5 = q.command("insmod /hid.ko && insmod /usbhid.ko && insmod /hid-generic.ko && sleep 2; "
                         "d=/sys/bus/usb/devices/1-1; "
                         "echo $(cat $d/idVendor $d/idProduct $d/speed $d/bNumInterfaces); "
                         "cat $d/manufacturer $d/product; "
                         "basename $(readlink $d:1.0/driver); "
                         "basename $(readlink $d:1.0/0003:FB5D:0001.*/driver); "
                         "grep -c '^N: Name=\"hyper-dm HID Tablet\"$' /proc/bus/input/devices")
        assert tab5.splitlines() == ["fb5d 0001 480 1", "hyper-dm", "HID Tablet", "usbhid",
                                     "hid-generic", "1"], tab5
        # A reader of the tablet in VM2, then the Service VM source's
        # sequence (KEY_A, REL_X/Y, ABS_X 512 of -100..1023): what the
        # tablet reports of it is X, scaled to 0..32767 -- 17856.
        tev = q.command("insmod /evdev.ko; i=$(dirname $(grep -l '^hyper-dm HID Tablet$' "
                        "/sys/class/input/input*/name)); e=/dev/input/$(ls $i | grep '^event'); "
                        "timeout 30 /vinput dump $e 2 > /tmp/tev.txt 2>&1 & echo $! > /tmp/tev.pid; "
                        "sleep 1 && cat /tmp/tev.txt").strip()
        assert tev.startswith("abs 0 32767 "), tev
        q.focus(0)
        sent = q.command("kill -USR1 $(cat /tmp/tsrc.pid) && sleep 1 && tail -1 /tmp/tsrc.log").split()
        assert sent == ["sent", "9"], sent
        q.focus(2)
        tev = [l for l in q.command("wait $(cat /tmp/tev.pid); cat /tmp/tev.txt").splitlines()
               if l.startswith("ev ")]
        assert tev == ["ev 3 0 17856", "ev 0 0 0"], tev
        # The Service VM's USB keyboard, lent on port 2 (--vusb-pt): VM2
        # enumerates the real device and usbhid takes it; a key typed on
        # it (QMP sendkey) reaches VM2 through the DM's usbfs URBs.
        kbd5 = q.command("d=/sys/bus/usb/devices/1-2; echo $(cat $d/idVendor $d/idProduct $d/speed); "
                         "cat $d/product; basename $(readlink $d:1.0/driver); "
                         "i=$(dirname $(grep -l '^QEMU QEMU USB Keyboard$' /sys/class/input/input*/name)); "
                         "e=/dev/input/$(ls $i | grep '^event'); "
                         "(timeout 8 dd if=$e bs=24 2>/dev/null | od -An -v -tx1 > /tmp/kev.txt) & "
                         "echo $! > /tmp/kev.pid; sleep 1")
        assert kbd5.splitlines()[:3] == ["0627 0001 480", "QEMU USB Keyboard", "usbhid"], kbd5
        Qmp(os.environ.get("LINUX_QMP", "build/test-linux/qmp.sock")).call(
            "human-monitor-command", {"command-line": "sendkey a"})
        # its input_events in 8 s (arm64: a 16-byte timeval, type, code,
        # value), less autorepeat's (KEY_A 2 and its SYN), should the
        # release come late
        raw = bytes(int(h, 16) for h in
                    q.command("wait $(cat /tmp/kev.pid); cat /tmp/kev.txt", timeout=20).split()
                    if re.fullmatch(r"[0-9a-f]{2}", h))
        kev = [struct.unpack_from("<HHi", raw, k + 16) for k in range(0, len(raw) - 23, 24)]
        kev = [v for k, v in enumerate(kev) if v != (1, 30, 2) and (k == 0 or kev[k - 1] != (1, 30, 2))]
        assert kev == [(4, 4, 0x70004), (1, 30, 1), (0, 0, 0), (4, 4, 0x70004), (1, 30, 0), (0, 0, 0)], kev
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        dm5 = q.command("wait $(cat /tmp/dm5.pid); echo rc=$?; cat /tmp/dm5.log", timeout=30)
        dm5 = dm5.splitlines()
        q.command("kill $(cat /tmp/tsrc.pid)")     # the tablet's source, after the DM let go
        assert "rc=0" in dm5 and "dm: vm2 affinity 2,3,2,3" in dm5 and "dm: vm2 destroyed" in dm5, dm5
        assert "dm: vm2 nic tap0 on vhost-net" in dm5 and "dm: vm2 net tx 0 rx 0 dropped 0" in dm5, dm5
        # vhost-net has both ring features, so the NIC offered and got them.
        assert {l for l in dm5 if " ring features " in l} == \
            {"virtio-net: ring features indirect_desc 1 event_idx 1"}, dm5
        vh5 = [re.fullmatch(r"dm: vm2 net notify io_req 0 ioeventfd 0 irqfd (\d+)", l) for l in dm5]
        vh5 = [int(m.group(1)) for m in vh5 if m]
        assert len(vh5) == 1 and vh5[0] > 0, dm5
        assert "dm: vm2 vsock cid 3 on vhost-vsock" in dm5, dm5
        assert "dm: vm2 usb xhci at 00:01.0" in dm5 and f"dm: vm2 usb tablet on port 1 from {evdev5}" in dm5 and \
            "dm: vm2 usb /dev/bus/usb/001/002 on port 2" in dm5, dm5
        us5 = [re.fullmatch(r"dm: vm2 usb commands (\d+) events (\d+) interrupts (\d+)", l) for l in dm5]
        us5 = [tuple(map(int, m.groups())) for m in us5 if m]
        # enumeration: Enable Slot, Address Device twice, Configure
        # Endpoint at least; each command and each control transfer an
        # event, every one of them an interrupt or folded into one.
        assert len(us5) == 1 and us5[0][0] >= 4 and us5[0][1] > us5[0][0] and us5[0][2] > 0, dm5
        vk5 = [re.fullmatch(r"dm: vm2 vsock notify io_req 0 ioeventfd (\d+) irqfd (\d+)", l) for l in dm5]
        vk5 = [(int(m.group(1)), int(m.group(2))) for m in vk5 if m]
        assert len(vk5) == 1 and vk5[0][1] > 0, dm5
        # The DM let go of the keyboard on its way out (USBDEVFS_CONNECT):
        # the Service VM's usbhid has its interface again.
        back5 = q.command("d=/sys/bus/usb/devices/1-1:1.0/driver; "
                          "for i in 1 2 3 4 5; do [ -e $d ] && break; sleep 1; done; echo D: $(readlink $d)",
                          timeout=20)
        back5 = [l[2:].strip().rsplit("/", 1)[-1] for l in back5.splitlines() if l.startswith("D:")]
        assert back5 == ["usbhid"], ("1-1:1.0 not given back to usbhid", back5, dm5[-15:])
        print(f"VM2 with four vCPUs on pCPUs 2,3,2,3: CPUs {online} online; ping 3/3 both ways over "
              f"vhost-net (DM moved 0 frames, read 0 kicks, raised {vh5[0]} interrupts); 64 KiB echoed "
              f"each way over vhost-vsock, CID 3 <-> 2 (DM: {vk5[0][0]} event-queue kicks, "
              f"{vk5[0][1]} interrupts); xHCI at 00:01.0 bound by xhci_hcd, root hubs USB 2.0 and "
              f"3.0 with 2 ports each; the USB tablet on port 1 enumerated, usbhid and hid-generic bound, "
              f"its Service VM evdev's ABS_X 512 read in VM2 as 17856 of 32767; the Service VM's USB "
              f"keyboard lent on port 2, usbhid bound, a QMP 'sendkey a' read in VM2 as KEY_A down and up "
              f"(DM: {us5[0][0]} commands, {us5[0][1]} events, {us5[0][2]} interrupts); powered off, "
              f"the keyboard given back to the Service VM's usbhid",
              flush=True)
        # A DM killed while it holds the keyboard (SIGKILL: no atexit)
        # gives it back through the keeper it forked at the lend. This DM
        # lends the keyboard, creates VM2 and waits for a kernel that never
        # comes (a FIFO nobody writes to), so no guest runs and VM2 never
        # starts. usbfs's claim shows as the driver "usbfs". After the
        # kill -9, usbhid has the keyboard again, no hyper-dm process is
        # left (the keeper exited) and the Service VM destroys VM2.
        q.command("rm -f /tmp/kfifo && mkfifo /tmp/kfifo")
        q.command("/hyper-dm --vmid 2 --kernel /tmp/kfifo --vusb-pt /dev/bus/usb/001/002 --cpu_affinity 3,2 "
                  "> /tmp/dmk.log 2>&1 & echo $! > /tmp/dmk.pid")
        drv = "d=/sys/bus/usb/devices/1-1:1.0/driver; "
        lentk = q.command("for i in $(seq 20); do grep -q '^dm: vm2 created, ' /tmp/dmk.log && break; sleep 1; done; "
                          + drv + "echo D: $(readlink $d); cat /tmp/dmk.log", timeout=40)
        dk = [l[2:].strip().rsplit("/", 1)[-1] for l in lentk.splitlines() if l.startswith("D:")]
        assert dk == ["usbfs"] and re.search(r"^dm: vm2 usb /dev/bus/usb/001/002 on port \d+$", lentk, re.M) and \
            re.search(r"^dm: vm2 created, ", lentk, re.M), lentk
        killk = q.command("kill -9 $(cat /tmp/dmk.pid); wait $(cat /tmp/dmk.pid); " + drv +
                          "for i in $(seq 10); do readlink $d | grep -q '/usbhid$' && ! pidof hyper-dm > /dev/null && "
                          "break; sleep 1; done; echo D: $(readlink $d); echo P: $(pidof hyper-dm) end; "
                          "/hsm_test 0 vmop destroy 2; rm -f /tmp/kfifo", timeout=30)
        dk = [l[2:].strip().rsplit("/", 1)[-1] for l in killk.splitlines() if l.startswith("D:")]
        assert dk == ["usbhid"], ("1-1:1.0 not given back to usbhid after kill -9", killk, lentk)
        assert "P: end" in killk.splitlines(), ("a hyper-dm process left after kill -9", killk)
        assert "HSM: vm0 destroy rc 0" in killk.splitlines(), killk
        print("A DM killed (SIGKILL) holding the Service VM's keyboard, VM2 created and not started: "
              "the keyboard given back to usbhid, no hyper-dm process left, VM2 destroyed", flush=True)
        # The Service VM's USB disk (usb-storage on its qemu-xhci, which
        # it has no driver for), found by VID:PID and lent alone to a VM2
        # of its own: VM2's usb-storage and sd read the pattern the
        # Makefile wrote and write a new one at 1 MiB, which then is in
        # the backing file. Block I/O comes as scatter-gather: bulk TDs
        # of chained TRBs. Lent by its port path (sysfs's name, as 2-2),
        # which the DM turns into its usbfs node.
        # relative to ROOT, QEMU's working directory, as QEMU opens it
        disk = ROOT / os.environ.get("LINUX_USBDISK", "build/test-linux/usbdisk.img")
        assert disk.read_bytes() == USBDISK_SEQ, f"{disk}: not the Makefile's pattern"
        find6 = ("for d in /sys/bus/usb/devices/*; do "
                 "[ \"$(cat $d/idVendor 2>/dev/null):$(cat $d/idProduct 2>/dev/null)\" = 46f4:0001 ] && "
                 "[ \"$(cat $d/serial)\" != hyper-usb-two ] && "
                 "printf 'N: /dev/bus/usb/%03d/%03d %s %s\\n' $(cat $d/busnum $d/devnum $d/speed) $(basename $d); "
                 "done; true")
        node6 = [l[3:].split() for l in q.command(find6).splitlines() if l.startswith("N: ")]
        # one (the second disk aside), SuperSpeed: on the xHCI's USB 3 root hub,
        # the keyboard's bus untouched
        assert len(node6) == 1 and node6[0][1] == "5000" and re.fullmatch(r"\d+-\d+(\.\d+)*", node6[0][2]), node6
        node6, port6 = node6[0][0], node6[0][2]
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  f"--vusb-pt {port6} --cpu_affinity 3,2 > /tmp/dm6.log 2>&1 & echo $! > /tmp/dm6.pid")
        vm2_shell(q)
        # VM2's USB host and disk drivers, its console quiet
        mods6 = ("echo 1 > /proc/sys/kernel/printk && "
                 "insmod /usb-common.ko && insmod /nls_base.ko && insmod /usbcore.ko && "
                 "insmod /xhci-hcd.ko && insmod /xhci-pci.ko && insmod /scsi_common.ko && "
                 "insmod /scsi_mod.ko && insmod /sd_mod.ko && insmod /usb-storage.ko")
        sda6q = (mods6 + " && for i in $(seq 30); do [ -b /dev/sda ] && break; sleep 1; done; "
                 "d=$(dirname $(grep -l '^46f4$' /sys/bus/usb/devices/*/idVendor)); "
                 "echo S: $(cat $d/idProduct $d/speed) $(basename $(readlink $d/$(basename $d):1.0/driver)) "
                 "$(cat /sys/block/sda/size)")
        sda6 = [l[3:] for l in q.command(sda6q, timeout=60).splitlines() if l.startswith("S: ")]
        assert sda6 == ["0001 5000 usb-storage 8192"], \
            (sda6, q.command("dmesg | grep -iE 'usb|scsi|sd ' | tail -40", timeout=20))
        # The disk I/O runs in the background, 60 s at most, so that a
        # stuck one still lets the shell answer with what went wrong.
        def disk_io(cmd):
            return q.command(f"rm -f /tmp/io.*; (({cmd}) > /tmp/io.out 2>&1; echo $? > /tmp/io.rc) & "
                             "for i in $(seq 60); do [ -f /tmp/io.rc ] && break; sleep 1; done; "
                             "echo rc=$(cat /tmp/io.rc 2>/dev/null); cat /tmp/io.out; true", timeout=90).split()

        def disk_log():
            return q.command("dmesg | grep -iE 'usb|xhci|scsi|sd |error|reset' | tail -40", timeout=20)
        # the first 256 KiB as the Makefile wrote them
        rd6 = disk_io("dd if=/dev/sda bs=64k count=4 | md5sum")
        assert rd6[0] == "rc=0" and hashlib.md5(USBDISK_SEQ[:256 * 1024]).hexdigest() in rd6, (rd6, disk_log())
        # 256 KiB of a new pattern at 1 MiB, synced; read back past the page cache
        new6 = hashlib.md5(USBDISK_NEW).hexdigest()
        wr6 = disk_io("yes hyper-usb-td | head -c 262144 > /tmp/new && md5sum /tmp/new && "
                      "dd if=/tmp/new of=/dev/sda bs=64k seek=16 conv=fsync && "
                      "sync && echo 3 > /proc/sys/vm/drop_caches && "
                      "dd if=/dev/sda bs=64k skip=16 count=4 | md5sum")
        assert wr6[0] == "rc=0" and wr6.count(new6) == 2, (wr6, disk_log())
        # The disk unplugged from the Service VM while VM2 has it (QMP
        # device_del in the outer QEMU; QEMU drops its drive with it and
        # nothing later needs it): the DM finds usbfs gone and detaches it
        # from its port, so VM2's hub driver sees the disconnect and sd lets
        # go of /dev/sda; the DM stays up, VM2 answers.
        Qmp(os.environ.get("LINUX_QMP", "build/test-linux/qmp.sock")).call("device_del", {"id": "usbstick"})
        gone6 = q.command("for i in $(seq 20); do dmesg | grep -q 'USB disconnect' && [ ! -b /dev/sda ] && break; "
                          "sleep 1; done; dmesg | grep 'USB disconnect'; [ -b /dev/sda ] && echo sda-held; true",
                          timeout=40)
        assert "USB disconnect" in gone6 and "sda-held" not in gone6, (gone6, disk_log())
        q.focus(0)
        svm6 = q.command("kill -0 $(cat /tmp/dm6.pid) && echo dm-alive; "
                         "dmesg | grep 'USB disconnect' | tail -2; cat /tmp/dm6.log; true")
        assert "dm-alive" in svm6.split(), svm6
        q.focus(2)
        assert q.command("echo vm2-alive").split() == ["vm2-alive"]

        def dm6_tail():
            q.focus(0)
            t = q.command("tail -20 /tmp/dm6.log; true")
            q.focus(2)
            return t
        # Plugged in again on the same port: a new drive node on the same
        # backing file, the disk on QEMU port 2 (named: QEMU gives a new
        # device its first free port, and device_del put 2 last). The
        # Service VM's usbcore gives it a new usbfs node on the same port
        # path; the DM hears its uevent and lends it again on port 3, so VM2
        # enumerates it anew: /dev/sda back, VM2's write at 1 MiB on it.
        qmp6 = Qmp(os.environ.get("LINUX_QMP", "build/test-linux/qmp.sock"))
        qmp6.call("blockdev-add", {"driver": "raw", "node-name": "usbdisk2",
                                   "file": {"driver": "file", "filename": str(disk)}})
        qmp6.call("device_add", {"driver": "usb-storage", "bus": "usb-bus.0", "port": "2",
                                 "drive": "usbdisk2", "id": "usbstick2",
                                 "serial": "hyper-usb-one"})
        # hub_port_init's line, at every enumeration (not the "New USB
        # device found" one: CONFIG_USB_ANNOUNCE_NEW_DEVICES is off)
        new6n = "new SuperSpeed USB device number"
        replug6 = q.command(f"for i in $(seq 30); do [ $(dmesg | grep -c '{new6n}') -ge 2 ] && [ -b /dev/sda ] && "
                            f"break; sleep 1; done; echo N: $(dmesg | grep -c '{new6n}'); "
                            "[ -b /dev/sda ] && echo sda-back; true", timeout=60)
        n6 = re.search(r"^N: (\d+)$", replug6, re.M)
        assert n6 and int(n6.group(1)) >= 2 and "sda-back" in replug6.split(), (replug6, disk_log(), dm6_tail())
        rd6b = disk_io("dd if=/dev/sda bs=64k skip=16 count=4 | md5sum")
        assert rd6b[0] == "rc=0" and new6 in rd6b, (rd6b, disk_log(), dm6_tail())
        # VM2 reboots with a read loop on the disk in flight and its devices
        # not shut down (sysrq b: no xhci_shutdown, the controller left
        # running on its rings): the same DM resets VM2 and starts it again,
        # and the new kernel enumerates the disk anew, reads both patterns
        # back and logs no xHCI or USB error.
        # (two loops: usb-storage takes one command at a time, the other keeps the next one queued)
        rb6 = q.command("for j in 1 2; do (while :; do dd if=/dev/sda of=/dev/null bs=64k count=64; "
                        "echo 3 > /proc/sys/vm/drop_caches; done > /dev/null 2>&1 &); done; sleep 1; "
                        "[ -w /proc/sysrq-trigger ] && echo sysrq-ok; true")
        assert "sysrq-ok" in rb6.split(), rb6
        mark6, t6 = len(q.transcript), time.monotonic()
        q.send("echo b > /proc/sysrq-trigger\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_RESET - stopping all vCPUs\n", 30)
        vm2_shell(q)
        sda6r = [l[3:] for l in q.command(sda6q, timeout=60).splitlines() if l.startswith("S: ")]
        assert sda6r == sda6, (sda6r, disk_log(), dm6_tail())
        rd6r = disk_io("dd if=/dev/sda bs=64k count=4 | md5sum; dd if=/dev/sda bs=64k skip=16 count=4 | md5sum")
        assert rd6r[0] == "rc=0" and hashlib.md5(USBDISK_SEQ[:256 * 1024]).hexdigest() in rd6r and \
            new6 in rd6r, (rd6r, disk_log(), dm6_tail())
        took6 = time.monotonic() - t6
        err6 = q.command("dmesg | grep -iE 'xhci|usb|scsi|sd ' | "
                         "grep -iE 'error|fail|halt|died|timeout|reset|warn|bug|unexpected'; true", timeout=20)
        assert not [l for l in err6.splitlines() if l.strip()], (err6, disk_log())
        # the hypervisor's side: the reset, VM2's reload, its second vCPU, nothing else
        hv6 = [l for l in q.transcript[mark6:].splitlines() if l.startswith("[hv]")]
        assert len(hv6) == 4 and hv6[0] == "[hv] PSCI: VM2 SYSTEM_RESET - stopping all vCPUs" and \
            hv6[1].startswith("[hv] Linux guest: VMID=") and \
            hv6[2].startswith("[hv] PSCI: CPU_ON vCPU1 -> ON_PENDING ") and hv6[3] == "[hv] console: VM2", hv6
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        dm6 = q.command("wait $(cat /tmp/dm6.pid); echo rc=$?; cat /tmp/dm6.log", timeout=30).splitlines()
        assert "rc=0" in dm6 and "dm: vm2 usb xhci at 00:01.0" in dm6 and \
            f"dm: vm2 usb {port6} on port 3" in dm6 and "dm: vm2 destroyed" in dm6, dm6
        us6 = [re.fullmatch(r"dm: vm2 usb commands (\d+) events (\d+) interrupts (\d+)", l) for l in dm6]
        us6 = [tuple(map(int, m.groups())) for m in us6 if m]
        assert len(us6) == 1 and all(n > 0 for n in us6[0]), dm6
        # one DM for both boots: created once, reset once, started twice the
        # same, and nothing in its log beyond what this VM2 explains
        started6 = [l for l in dm6 if l.startswith("dm: vm2 started, kernel ")]
        assert len([l for l in dm6 if l.startswith("dm: vm2 created, ")]) == 1 and \
            dm6.count("dm: vm2 reset by the guest") == 1 and len(started6) == 2 and \
            len(set(started6)) == 1, dm6
        known6 = re.compile(r"rc=0|dm: vm2: RAM in 2 MB pages|dm: vm2 (affinity 3,2|created, .*|started, kernel .*|"
                            r"usb xhci at 00:01\.0|usb \S+ on port 3|reset by the guest|powered off|"
                            r"usb commands .*|stopped, io_req .*|destroyed)|dm: usb-pt \S+ (gone|back on \S+)")
        assert not [l for l in dm6 if l.strip() and not known6.fullmatch(l)], ("unexpected DM lines", dm6)
        # the DM logged the unplug, then the return on the same port
        assert re.search(rf"^dm: usb-pt {re.escape(port6)} gone$.*^dm: usb-pt {re.escape(port6)} back on " +
                         re.escape(node6.rsplit("/", 1)[0]) + r"/\d{3}$",
                         "\n".join(dm6), re.M | re.S), ("no usb-pt gone/back lines", dm6)
        # the write went through to the Service VM's disk: QEMU's file
        back6 = disk.read_bytes()
        assert len(back6) == USBDISK_SIZE and back6[1 << 20:(1 << 20) + 256 * 1024] == USBDISK_NEW and \
            back6[:1 << 20] == USBDISK_SEQ[:1 << 20] and back6[(1 << 20) + 256 * 1024:] == \
            USBDISK_SEQ[(1 << 20) + 256 * 1024:], f"{disk}: VM2's write not there"
        print(f"VM2 with the Service VM's USB disk {node6} (46f4:0001, 5000 Mbit/s) lent by its port "
              f"path {port6} on port 3: "
              f"usb-storage and sd bound, /dev/sda 4 MiB; its first 256 KiB read as the Makefile wrote "
              f"them, 256 KiB written at 1 MiB with fsync read back and found in the host's backing "
              f"file (DM: {us6[0][0]} commands, {us6[0][1]} events, {us6[0][2]} interrupts); unplugged "
              f"from the Service VM (QMP device_del): VM2 saw the USB disconnect, the DM stayed up; "
              f"plugged in again on the same port (QMP blockdev-add, device_add): lent again, VM2 "
              f"enumerated it anew and read its 256 KiB back from /dev/sda; rebooted (sysrq b) with a read "
              f"loop on it in flight: the same DM reset VM2, which enumerated the disk anew and read both "
              f"patterns back in {took6:.1f} s, no xHCI or USB error; powered off",
              flush=True)
        # The DM started on that port path while the port is empty (the
        # disk unplugged again; its node usbdisk2 stays, unused): VM2's
        # port 3 empty until the disk is plugged in on QEMU port 2, a
        # third node on the same file; then the DM lends it and VM2
        # enumerates it and reads both patterns from /dev/sda.
        qmp6.call("device_del", {"id": "usbstick2"})
        empty7 = q.command(f"for i in $(seq 20); do [ -e /sys/bus/usb/devices/{port6} ] || break; sleep 1; done; "
                           f"[ -e /sys/bus/usb/devices/{port6} ] && echo still-there; true", timeout=40)
        assert "still-there" not in empty7.split(), empty7
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  f"--vusb-pt {port6} --cpu_affinity 3,2 > /tmp/dm6.log 2>&1 & echo $! > /tmp/dm6.pid")
        vm2_shell(q)
        # its USB 3 root hub found nothing on port 3
        none7 = q.command(mods6 + f"; sleep 2; echo N: $(dmesg | grep -c '{new6n}')", timeout=60)
        assert "N: 0" in none7.splitlines(), (none7, disk_log(), dm6_tail())
        qmp6.call("blockdev-add", {"driver": "raw", "node-name": "usbdisk3",
                                   "file": {"driver": "file", "filename": str(disk)}})
        qmp6.call("device_add", {"driver": "usb-storage", "bus": "usb-bus.0", "port": "2",
                                 "drive": "usbdisk3", "id": "usbstick3",
                                 "serial": "hyper-usb-one"})
        plug7 = q.command(f"for i in $(seq 30); do dmesg | grep -q '{new6n}' && [ -b /dev/sda ] && break; sleep 1; "
                          f"done; dmesg | grep '{new6n}'; [ -b /dev/sda ] && echo sda-there; true", timeout=60)
        assert new6n in plug7 and "sda-there" in plug7.split(), (plug7, disk_log(), dm6_tail())
        rd7 = disk_io("dd if=/dev/sda bs=64k count=4 | md5sum && dd if=/dev/sda bs=64k skip=16 count=4 | md5sum")
        assert rd7[0] == "rc=0" and hashlib.md5(USBDISK_SEQ[:256 * 1024]).hexdigest() in rd7 and new6 in rd7, \
            (rd7, disk_log(), dm6_tail())
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        dm7 = q.command("wait $(cat /tmp/dm6.pid); echo rc=$?; cat /tmp/dm6.log", timeout=30).splitlines()
        assert "rc=0" in dm7 and f"dm: vm2 usb {port6} on port 3, absent" in dm7 and \
            "dm: vm2 destroyed" in dm7, dm7
        assert re.search(rf"^dm: usb-pt {re.escape(port6)} back on " + re.escape(node6.rsplit("/", 1)[0]) + r"/\d{3}$",
                         "\n".join(dm7), re.M), ("no usb-pt back line", dm7)
        print(f"DM started on port path {port6} with the disk unplugged: VM2's port 3 empty until the "
              f"disk was plugged in (QMP device_add), then lent, VM2 enumerated it and read both "
              f"patterns from /dev/sda; powered off", flush=True)
        # Two lent at once (two --vusb-pt, each by its port path): that
        # disk and the Service VM's second one (its serial hyper-usb-two,
        # 1 MiB of its own pattern), on VM2's ports 3 and 4 in that order.
        # VM2's usb-storage takes both; each disk (told apart by size)
        # reads its own pattern.
        disk8 = ROOT / os.environ.get("LINUX_USBDISK2", "build/test-linux/usbdisk2.img")
        assert disk8.read_bytes() == USBDISK_TWO, f"{disk8}: not the Makefile's pattern"
        port8 = [l[3:].strip() for l in q.command(
            "for d in /sys/bus/usb/devices/*; do "
            "[ \"$(cat $d/serial 2>/dev/null)\" = hyper-usb-two ] && echo P: $(basename $d); done; true"
        ).splitlines() if l.startswith("P: ")]
        assert len(port8) == 1 and re.fullmatch(r"\d+-\d+(\.\d+)*", port8[0]) and port8[0] != port6, port8
        port8 = port8[0]
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  f"--vusb-pt {port6} --vusb-pt {port8} --cpu_affinity 3,2 > /tmp/dm8.log 2>&1 & "
                  "echo $! > /tmp/dm8.pid")
        vm2_shell(q)
        two8 = q.command(mods6 + " && for i in $(seq 30); do [ -b /dev/sda ] && [ -b /dev/sdb ] && break; sleep 1; "
                         "done; for v in $(grep -l '^46f4$' /sys/bus/usb/devices/*/idVendor); do d=$(dirname $v); "
                         "echo U: $(cat $d/speed) $(basename $(readlink $d/$(basename $d):1.0/driver)); done; "
                         "echo B: $(cat /sys/block/sda/size /sys/block/sdb/size)", timeout=60)
        usb8 = [l[3:].strip() for l in two8.splitlines() if l.startswith("U: ")]
        blk8 = [l[3:].split() for l in two8.splitlines() if l.startswith("B: ")]
        assert usb8 == ["5000 usb-storage"] * 2 and len(blk8) == 1 and sorted(blk8[0]) == ["2048", "8192"], \
            (two8, disk_log())
        big8, small8 = ("sda", "sdb") if blk8[0][0] == "8192" else ("sdb", "sda")
        rd8 = disk_io(f"dd if=/dev/{big8} bs=64k count=4 | md5sum && dd if=/dev/{small8} bs=64k count=16 | md5sum")
        assert rd8[0] == "rc=0" and hashlib.md5(USBDISK_SEQ[:256 * 1024]).hexdigest() in rd8 and \
            hashlib.md5(USBDISK_TWO).hexdigest() in rd8, (rd8, disk_log())
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        dm8 = q.command("wait $(cat /tmp/dm8.pid); echo rc=$?; cat /tmp/dm8.log", timeout=30).splitlines()
        assert "rc=0" in dm8 and f"dm: vm2 usb {port6} on port 3" in dm8 and \
            f"dm: vm2 usb {port8} on port 4" in dm8 and "dm: vm2 destroyed" in dm8, dm8
        print(f"VM2 with two Service VM USB disks lent at once, {port6} on port 3 and {port8} on port 4: "
              f"usb-storage bound to both, /dev/{big8} 4 MiB and /dev/{small8} 1 MiB each read as its "
              f"backing file holds; powered off", flush=True)
        # Lent by its usbfs node, the first disk is that device alone.
        # The second disk leaves its port (QMP device_del usbstickb; its
        # -drive goes with it); the first is lent by node, unplugged
        # (usbstick3) and the second plugged in on its port (usbstickb2,
        # same QEMU port 2, so the same port path; its serial differs):
        # the DM refuses it, VM2's port stays empty and the Service VM
        # keeps it: enumerated there, its interface not the DM's (usbfs's
        # claim would bind it to "usbfs"; the Service VM has no driver of
        # its own for it). The first plugged in again (usbstick4) is lent:
        # VM2 reads it.
        qmp6.call("device_del", {"id": "usbstickb"})
        gone9 = q.command(f"for i in $(seq 20); do [ -e /sys/bus/usb/devices/{port8} ] || break; sleep 1; done; "
                          f"[ -e /sys/bus/usb/devices/{port8} ] && echo still-there; true", timeout=40)
        assert "still-there" not in gone9.split(), gone9
        node9 = [l[3:].split() for l in q.command(find6).splitlines() if l.startswith("N: ")]
        assert len(node9) == 1 and node9[0][2] == port6, node9
        node9 = node9[0][0]
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  f"--vusb-pt {node9} --cpu_affinity 3,2 > /tmp/dm9.log 2>&1 & echo $! > /tmp/dm9.pid")
        vm2_shell(q)
        sda9 = q.command(mods6 + " && for i in $(seq 30); do [ -b /dev/sda ] && break; sleep 1; done; "
                         f"echo N: $(dmesg | grep -c '{new6n}'); [ -b /dev/sda ] && echo sda-there; true", timeout=60)
        assert "N: 1" in sda9.splitlines() and "sda-there" in sda9.split(), (sda9, disk_log())

        def dm9_tail():
            q.focus(0)
            t = q.command("tail -20 /tmp/dm9.log; true")
            q.focus(2)
            return t
        qmp6.call("device_del", {"id": "usbstick3"})
        gone9 = q.command("for i in $(seq 20); do dmesg | grep -q 'USB disconnect' && [ ! -b /dev/sda ] && break; "
                          "sleep 1; done; dmesg | grep 'USB disconnect'; [ -b /dev/sda ] && echo sda-held; true",
                          timeout=40)
        assert "USB disconnect" in gone9 and "sda-held" not in gone9, (gone9, disk_log(), dm9_tail())
        qmp6.call("blockdev-add", {"driver": "raw", "node-name": "usbdiskb2",
                                   "file": {"driver": "file", "filename": str(disk8)}})
        qmp6.call("device_add", {"driver": "usb-storage", "bus": "usb-bus.0", "port": "2",
                                 "drive": "usbdiskb2", "id": "usbstickb2", "serial": "hyper-usb-two"})
        refuse9 = f"dm: usb-pt {port6} back as another device, not lent"
        q.focus(0)
        svm9 = q.command(f"for i in $(seq 20); do grep -qxF '{refuse9}' /tmp/dm9.log && break; sleep 1; done; "
                         f"echo C: $(grep -cxF '{refuse9}' /tmp/dm9.log); d=/sys/bus/usb/devices/{port6}; "
                         "echo S: $(cat $d/serial) $(readlink $d/$(basename $d):1.0/driver) end", timeout=40)
        c9 = re.search(r"^C: (\d+)$", svm9, re.M)
        assert c9 and int(c9.group(1)) >= 1 and "S: hyper-usb-two end" in svm9.splitlines(), (svm9, dm9_tail())
        q.focus(2)
        none9 = q.command(f"sleep 3; echo N: $(dmesg | grep -c '{new6n}')", timeout=20)
        assert "N: 1" in none9.splitlines(), (none9, disk_log(), dm9_tail())
        qmp6.call("device_del", {"id": "usbstickb2"})
        qmp6.call("blockdev-add", {"driver": "raw", "node-name": "usbdisk4",
                                   "file": {"driver": "file", "filename": str(disk)}})
        qmp6.call("device_add", {"driver": "usb-storage", "bus": "usb-bus.0", "port": "2",
                                 "drive": "usbdisk4", "id": "usbstick4",
                                 "serial": "hyper-usb-one"})
        back9 = q.command(f"for i in $(seq 30); do [ $(dmesg | grep -c '{new6n}') -ge 2 ] && [ -b /dev/sda ] && "
                          f"break; sleep 1; done; echo N: $(dmesg | grep -c '{new6n}'); "
                          "[ -b /dev/sda ] && echo sda-back; true", timeout=60)
        assert "N: 2" in back9.splitlines() and "sda-back" in back9.split(), (back9, disk_log(), dm9_tail())
        rd9 = disk_io("dd if=/dev/sda bs=64k count=4 | md5sum && dd if=/dev/sda bs=64k skip=16 count=4 | md5sum")
        assert rd9[0] == "rc=0" and hashlib.md5(USBDISK_SEQ[:256 * 1024]).hexdigest() in rd9 and new6 in rd9, \
            (rd9, disk_log(), dm9_tail())
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        dm9 = q.command("wait $(cat /tmp/dm9.pid); echo rc=$?; cat /tmp/dm9.log; "
                        "echo D: $(basename $(readlink /sys/bus/usb/devices/1-1:1.0/driver))", timeout=30).splitlines()
        assert "rc=0" in dm9 and f"dm: vm2 usb {node9} on port 3" in dm9 and "dm: vm2 destroyed" in dm9 and \
            "D: usbhid" in dm9, dm9
        # gone, refused (once per uevent: add, then bind), then the disk itself back, once
        assert re.search(rf"^dm: usb-pt {re.escape(port6)} gone$.*^{re.escape(refuse9)}$.*"
                         rf"^dm: usb-pt {re.escape(port6)} back on " + re.escape(node9.rsplit("/", 1)[0]) +
                         r"/\d{3}$", "\n".join(dm9), re.M | re.S) and \
            sum(l.startswith(f"dm: usb-pt {port6} back on ") for l in dm9) == 1, ("no gone/refused/back lines", dm9)
        print(f"VM2 with the USB disk lent by its node {node9}: unplugged, the second disk (serial "
              f"hyper-usb-two) plugged in on its port {port6} was refused by the DM ('{refuse9}'), VM2's "
              f"port stayed empty and the Service VM kept it unclaimed; the first disk plugged in "
              f"again was lent, VM2 enumerated it and read both patterns; powered off, the Service VM's "
              f"keyboard still on usbhid", flush=True)
        # Lent by its usbfs node, the disk follows itself to another port:
        # unplugged (usbstick4) and plugged in on QEMU port 4 (usbstick5,
        # on a new drive node), a SuperSpeed port as its own, with its
        # serial hyper-usb-one (not QEMU's default one: made from the port,
        # and too long to give back, as usb-storage's serial is also its
        # SCSI disk's device_id, at most 20 characters). The DM lends it
        # from its new port ("now on"), and VM2 enumerates it anew on its
        # same port and reads both patterns.
        node10 = [l[3:].split() for l in q.command(find6).splitlines() if l.startswith("N: ")]
        assert len(node10) == 1 and node10[0][2] == port6, node10
        node10 = node10[0][0]
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  f"--vusb-pt {node10} --cpu_affinity 3,2 > /tmp/dm10.log 2>&1 & echo $! > /tmp/dm10.pid")
        vm2_shell(q)
        sda10 = q.command(mods6 + " && for i in $(seq 30); do [ -b /dev/sda ] && break; sleep 1; done; "
                          f"echo N: $(dmesg | grep -c '{new6n}'); [ -b /dev/sda ] && echo sda-there; true",
                          timeout=60)
        assert "N: 1" in sda10.splitlines() and "sda-there" in sda10.split(), (sda10, disk_log())

        def dm10_tail():
            q.focus(0)
            t = q.command("tail -20 /tmp/dm10.log; true")
            q.focus(2)
            return t
        qmp6.call("device_del", {"id": "usbstick4"})
        gone10 = q.command("for i in $(seq 20); do dmesg | grep -q 'USB disconnect' && [ ! -b /dev/sda ] && break; "
                           "sleep 1; done; dmesg | grep 'USB disconnect'; [ -b /dev/sda ] && echo sda-held; true",
                           timeout=40)
        assert "USB disconnect" in gone10 and "sda-held" not in gone10, (gone10, disk_log(), dm10_tail())
        qmp6.call("blockdev-add", {"driver": "raw", "node-name": "usbdisk5",
                                   "file": {"driver": "file", "filename": str(disk)}})
        qmp6.call("device_add", {"driver": "usb-storage", "bus": "usb-bus.0", "port": "4",
                                 "drive": "usbdisk5", "id": "usbstick5",
                                 "serial": "hyper-usb-one"})
        q.focus(0)
        moved10 = q.command(f"for i in $(seq 20); do grep -q '^dm: usb-pt {port6} now on ' /tmp/dm10.log && break; "
                            "sleep 1; done; " + find6, timeout=40)
        port10 = [l[3:].split() for l in moved10.splitlines() if l.startswith("N: ")]
        # on the same root hub (SuperSpeed), another port
        assert len(port10) == 1 and port10[0][1] == "5000" and port10[0][2] != port6 and \
            re.fullmatch(r"\d+-\d+(\.\d+)*", port10[0][2]), (port10, dm10_tail())
        port10 = port10[0][2]
        q.focus(2)
        back10 = q.command(f"for i in $(seq 30); do [ $(dmesg | grep -c '{new6n}') -ge 2 ] && [ -b /dev/sda ] && "
                           f"break; sleep 1; done; echo N: $(dmesg | grep -c '{new6n}'); "
                           "[ -b /dev/sda ] && echo sda-back; true", timeout=60)
        assert "N: 2" in back10.splitlines() and "sda-back" in back10.split(), (back10, disk_log(), dm10_tail())
        rd10 = disk_io("dd if=/dev/sda bs=64k count=4 | md5sum && dd if=/dev/sda bs=64k skip=16 count=4 | md5sum")
        assert rd10[0] == "rc=0" and hashlib.md5(USBDISK_SEQ[:256 * 1024]).hexdigest() in rd10 and new6 in rd10, \
            (rd10, disk_log(), dm10_tail())
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        dm10 = q.command("wait $(cat /tmp/dm10.pid); echo rc=$?; cat /tmp/dm10.log; "
                         "echo D: $(basename $(readlink /sys/bus/usb/devices/1-1:1.0/driver))", timeout=30).splitlines()
        assert "rc=0" in dm10 and f"dm: vm2 usb {node10} on port 3" in dm10 and "dm: vm2 destroyed" in dm10 and \
            "D: usbhid" in dm10, dm10
        # gone from its port, now on the new one (once), back on there
        now10 = f"dm: usb-pt {port6} now on {port10}"
        assert re.search(rf"^dm: usb-pt {re.escape(port6)} gone$.*^{re.escape(now10)}$.*"
                         rf"^dm: usb-pt {re.escape(port10)} back on " + re.escape(node10.rsplit("/", 1)[0]) +
                         r"/\d{3}$", "\n".join(dm10), re.M | re.S) and \
            dm10.count(now10) == 1, ("no gone/now on/back lines", dm10)
        print(f"VM2 with the USB disk lent by its node {node10}: unplugged from {port6} and plugged in on "
              f"{port10} (QMP device_add port 4, its serial kept): the DM lent it from there "
              f"('{now10}'), VM2 enumerated it anew on its same port and read both patterns; powered "
              f"off, the Service VM's keyboard still on usbhid", flush=True)
        # the hypervisor scanned the PCIe bus and placed the
        # edu's BAR; the Service VM's PCI bus holds its own function only
        # (BOARD_SERVICE_PT, the qemu-xhci) -- nothing of the edu it gives away.
        hv = re.search(r"^\[hv\] PCI: (\d+) devices, BARs placed from 0x10000000$", q.transcript, re.M)
        assert hv is not None and int(hv.group(1)) >= 3, "no PCIe scan"
        svm = q.command("echo $(cd /sys/bus/pci/devices && echo *); ls /proc/device-tree | grep pcie | wc -l").split()
        assert svm == ["0000:00:0d.0", "1"], svm
        # The DM passes 00:02.0 to a real-time VM2 (HC_DEV_ASSIGN at
        # CREATED): its BAR GPA = HPA, its configuration space the
        # hypervisor's pci_vdev behind the trapped ECAM.
        mark = len(q.transcript)
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--cpu_affinity 3,2 --rtvm --pt 0x10 > /tmp/dm4.log 2>&1 & echo $! > /tmp/dm4.pid")
        vm2_shell(q)
        log = re.search(r"^\[hv\]   BAR0 mem (0x[0-9a-f]+) \+0x100000$", q.transcript[mark:], re.M)
        assert log is not None and re.search(r"^\[hv\] PCI 0:2\.0 1234:11e8 -> VM2$",
                                             q.transcript[mark:], re.M), "no assign lines"
        bar0 = int(log.group(1), 16)
        dt4 = q.command(DT_NODES + "; [ -f /proc/device-tree/chosen/linux,pci-probe-only ] && echo probe-only").split()
        assert dt4 == sorted([d for d in dt3 if d != "pmu"] + ["pcie@3f000000"]) + ["probe-only"], dt4   # no --pmu here
        dev = "/sys/bus/pci/devices/0000:00:02.0"
        cfg = f"{dev}/config"
        r0 = f"/resource_peek {dev}/resource0"
        ids = q.command(f"(cd /sys/bus/pci/devices && echo *) && cat {dev}/vendor {dev}/device && head -1 {dev}/resource && "
                        f"od -An -tx4 -N4 {cfg} && printf '\\000\\000\\000\\040' | "
                        f"dd of={cfg} bs=1 seek=16 conv=notrunc 2>/dev/null && od -An -tx4 -j16 -N4 {cfg}").split()
        assert ids[:3] == ["0000:00:02.0", "0x1234", "0x11e8"] and int(ids[3], 16) == bar0 and \
            int(ids[4], 16) == bar0 + 0xfffff and ids[6] == "11e81234" and int(ids[7], 16) == bar0, ids
        # probe-only: Linux claimed the BAR where the hypervisor put it and
        # assigned nothing of its own (the BAR cannot move).
        pmsg = [l for l in q.command("dmesg | grep -E 'pci|PCI'").splitlines() if "0000:00:02.0" in l]
        assert any(f"BAR 0 [mem 0x{bar0:08x}-0x{bar0 + 0xfffff:08x}]" in l for l in pmsg) and \
            not [l for l in pmsg if re.search(r"(?i)assigned|error|fail|can't|conflict", l)], pmsg
        # (The kernel's "enabling device" line lands in the reply.)
        regs = re.findall(r"^0x[0-9a-f]+$", q.command(f"echo 1 > {dev}/enable && {r0} 4 0 && "
                                                     f"{r0} 4 4 0x12345678 && {r0} 4 4"), re.M)
        assert regs == ["0x10000ed", "0xedcba987"], regs
        # Every other BDF reads all ones: the host bridge, and the
        # virtio-net QEMU has at 00:01.0.
        peek = "insmod /mmio_peek.ko addr={} && cat /sys/module/mmio_peek/parameters/val && rmmod mmio_peek"
        empty = re.findall(r"^\d+$", q.command(peek.format("0x3f000000") + " && " +
                                                peek.format("0x3f008000")), re.M)
        assert empty == ["4294967295", "4294967295"], empty
        # pt DMA and MSI -- the pcie node's msi-map to the vITS;
        # the hypervisor binds the vector (physical ITS: DeviceID 0x10,
        # EventID 0 -> LPI 8192 + slot) and injects each LPI as VM2's own
        # message, so the row is an ITS one. Then the device's DMA writes
        # EventID 1, which no ITT maps, to the doorbell: the SMMU lets it
        # through (the page is in the domain) and the ITS drops it (no third
        # interrupt). MSI first: the function's first probe (VM2 Linux leaves
        # a reprobed function without a PM capability in power state
        # "unknown", which MSI refuses), and with no outside read, so any
        # SMMU fault shows: the hypervisor prints a requester's first report
        # after each assignment, and 0x10 was just assigned to VM2.
        mark_msi = len(q.transcript)
        mlines, mrow = edu_msi(q.command(f"insmod /edu_dma.ko msi=1 forge={EDU_FORGE}; dmesg | grep edu_dma:; "
                                         "grep edu_dma /proc/interrupts", timeout=30))
        assert mrow is not None and mrow[0].startswith("ITS") and mrow[1] == 2 and len(mlines) == 4 and \
            mlines[1:] == EDU_MSI_OK[1:] and re.fullmatch(EDU_MSI_OK[0].format(r"\d+"), mlines[0]), (mlines, mrow)
        assert "[hv] IOMMU: DMA blocked" not in q.transcript[mark_msi:], "the doorbell write faulted"
        print(f"VM2 edu MSI through the physical ITS and its vITS: {mrow[1]} on {mrow[0]}; "
              f"DMA of EventID 1 to the doorbell {EDU_FORGE}: no SMMU fault, not delivered", flush=True)
        # the guest moves the MSI to vCPU0, then to vCPU1
        # (smp_affinity: Linux sends its vITS a MOVI each time it changes);
        # edu raises three MSIs on each (a write to its 0x60 register). The
        # hypervisor's trace of pCPUs 2-3 -- VM2's vCPU1 and vCPU0 (--cpu_affinity
        # 3,2) -- drained first, then read across the moves, shows where the
        # physical LPI arrived: three on each pCPU, so the physical ITS
        # followed the guest both ways and the vITS injected locally (an LPI
        # still on the old pCPU would be six on one, the other kicked).
        irq = re.fullmatch(EDU_MSI_OK[0].format(r"(\d+)"), mlines[0]).group(1)
        q.focus(0)
        lpi_trace = "/dev/acrn_trace_2 /dev/acrn_trace_3"
        q.command(f"mkdir -p /tmp/lt0 /tmp/lt && /hyper-trace 1 /tmp/lt0 {lpi_trace} 2>/dev/null")
        q.command(f"/hyper-trace 0 /tmp/lt {lpi_trace} 2>/dev/null & echo $! > /tmp/lt.pid")
        q.focus(2)
        raise_msi = f"{r0} 4 0x60 1"
        cpus0 = irq_cpus(q.command("grep edu_dma /proc/interrupts"))
        cpus1 = irq_cpus(q.command(
            f"echo 1 > /proc/irq/{irq}/smp_affinity && {raise_msi} && {raise_msi} && {raise_msi} && "
            f"echo 2 > /proc/irq/{irq}/smp_affinity && {raise_msi} && {raise_msi} && {raise_msi} && "
            f"sleep 1 && grep edu_dma /proc/interrupts"))
        q.focus(0)
        q.command("pkill -TERM hyper-trace; wait $(cat /tmp/lt.pid); "
                  "while pidof hyper-trace >/dev/null; do sleep 1; done")
        lpis = {c: trace_lpis(q.command(TRACE_LPIS.format(f=f"/tmp/lt/acrn_trace_{c}"))) for c in (2, 3)}
        assert (cpus1[0] - cpus0[0], cpus1[1] - cpus0[1]) == (3, 3), (cpus0, cpus1)
        assert len(lpis[2]) == 1 and lpis[2] == lpis[3] and list(lpis[2].values()) == [3], lpis
        print(f"VM2 moved edu's MSI (IRQ {irq}) to vCPU0, then vCPU1: guest CPU0/CPU1 "
              f"+{cpus1[0] - cpus0[0]}/+{cpus1[1] - cpus0[1]}; physical LPI {next(iter(lpis[3]))} on "
              f"pCPU3 x{lpis[3][next(iter(lpis[3]))]}, pCPU2 x{lpis[2][next(iter(lpis[2]))]}", flush=True)
        q.focus(2)
        # CPU hotplug under the passthrough MSI, its affinity left on CPU1:
        # CPU1 taken down (Linux MOVIs the event to CPU0, then PSCI CPU_OFF),
        # one MSI on CPU0, CPU1 up again (CPU_ON); the MSI moved back to CPU1
        # arrives there. VM2's vCPU1 is pCPU2, which no other VM uses.
        online = "/sys/devices/system/cpu/cpu1/online"
        mark = len(q.transcript)
        h = [irq_cpus(q.command("grep edu_dma /proc/interrupts")),
             irq_cpus(q.command(f"echo 0 > {online} && {raise_msi} && sleep 1 && echo 1 > {online} && "
                                "sleep 1 && grep edu_dma /proc/interrupts", timeout=60)),
             irq_cpus(q.command(f"echo 2 > /proc/irq/{irq}/smp_affinity && {raise_msi} && sleep 1 && "
                                "grep edu_dma /proc/interrupts"))]
        deltas = [(b[0] - a[0], b[1] - a[1]) for a, b in zip(h, h[1:])]
        assert deltas == [(1, 0), (0, 1)], h
        assert re.search(r"^\[hv\] PSCI: VM2 CPU_OFF - stopping vCPU1 \(pCPU2\)", q.transcript[mark:], re.M) and \
            re.search(r"^\[hv\] PSCI: CPU_ON vCPU1 -> ON_PENDING \(pCPU2\)", q.transcript[mark:], re.M), q.transcript[mark:]
        print(f"VM2 CPU1 offline and online under its passthrough MSI (IRQ {irq}): "
              f"CPU0, CPU1 per phase {deltas}", flush=True)
        # pt DMA and INTx (VM2 Linux numbers the IRQ its own way; the row has the INTID).
        lines, row = edu_dma(q.command("rmmod edu_dma; dmesg -c > /dev/null; "
                                       "insmod /edu_dma.ko outside=0x80080000; dmesg | grep edu_dma:; "
                                       "grep edu_dma /proc/interrupts", timeout=30))
        assert row == (37, 4) and len(lines) == 4 and lines[1:] == EDU_DMA_OK[1:] and \
            re.fullmatch(EDU_DMA_OK[0].format(r"\d+"), lines[0]), (lines, row)
        assert re.search(r"^\[hv\] IOMMU: DMA blocked: dev 0x10 \(VM2\) read 0x80080000 ", q.transcript[mark:],
                         re.M), "outside read not reported"
        # The DM gone (SIGTERM), the function still answers.
        q.focus(0)
        dm4 = q.command("kill -TERM $(cat /tmp/dm4.pid); wait $(cat /tmp/dm4.pid); echo rc=$?; cat /tmp/dm4.log",
                        timeout=30)
        dm4 = [l for l in dm4.splitlines() if l.startswith(("dm: ", "rc="))]
        assert dm4[0] == "rc=0" and "dm: vm2 device 0x10 assigned" in dm4 and \
            "dm: vm2 device 0x10 INTx 37 -> line 37: bound" in dm4 and \
            dm4[-1] == "dm: vm2 real-time, left running", dm4
        q.focus(2)
        late = q.command(f"od -An -tx4 -N4 {cfg} && {r0} 4 4 0x0f0f0f0f && {r0} 4 4").split()
        assert late == ["11e81234", "0xf0f0f0f0"], late
        # CPU hotplug under the passthrough INTx: the line taken to CPU1,
        # CPU1 taken down (Linux moves the line to CPU0, then PSCI CPU_OFF)
        # and up again (CPU_ON), the line taken back to CPU1. One raise per
        # phase, a second for the level to be taken and acknowledged.
        # VM2's vCPU1 is pCPU2 (--cpu_affinity 3,2), which no other VM uses.
        intx = re.fullmatch(EDU_DMA_OK[0].format(r"(\d+)"), lines[0]).group(1)
        to_cpu1 = f"echo 2 > /proc/irq/{intx}/smp_affinity"
        once = f"{r0} 4 0x60 1 && sleep 1 && grep edu_dma /proc/interrupts"
        online = "/sys/devices/system/cpu/cpu1/online"
        mark = len(q.transcript)
        h = [irq_cpus(q.command("grep edu_dma /proc/interrupts")),
             irq_cpus(q.command(f"{to_cpu1} && {once}")),
             irq_cpus(q.command(f"echo 0 > {online} && {r0} 4 0x60 1 && sleep 1 && echo 1 > {online} && "
                                "sleep 1 && grep edu_dma /proc/interrupts", timeout=60)),
             irq_cpus(q.command(f"{to_cpu1} && {once}"))]
        deltas = [(b[0] - a[0], b[1] - a[1]) for a, b in zip(h, h[1:])]
        assert deltas == [(0, 1), (1, 0), (0, 1)], h
        assert re.search(r"^\[hv\] PSCI: VM2 CPU_OFF - stopping vCPU1 \(pCPU2\)", q.transcript[mark:], re.M) and \
            re.search(r"^\[hv\] PSCI: CPU_ON vCPU1 -> ON_PENDING \(pCPU2\)", q.transcript[mark:], re.M), q.transcript[mark:]
        print(f"VM2 CPU1 offline and online under its passthrough INTx (IRQ {intx}): "
              f"CPU1, CPU0, CPU1 per phase {deltas}", flush=True)
        # Powered off and destroyed by the Service VM: the function is
        # quiesced and given back -- assigned again, once; the hypervisor's
        # host bridge and an empty slot refused; deassigned and assigned.
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        mark = len(q.transcript)
        steps = [("vmop pause 2", "pause rc 0"),
                 ("vmop destroy 2", "destroy rc 0"),
                 ("vmop create 2", "create rc 0"),
                 ("dev assign 2 0x10", "assign 2 0x10 rc 0"),        # reclaimed
                 ("dev assign 2 0x10", "assign 2 0x10 rc -16"),
                 ("dev assign 2 0x0", "assign 2 0x0 rc -1"),         # host bridge
                 ("dev assign 2 0x18", "assign 2 0x18 rc -19"),      # no function
                 ("dev deassign 2 0x10", "deassign 2 0x10 rc 0"),
                 ("dev assign 2 0x10", "assign 2 0x10 rc 0"),
                 ("vmop destroy 2", "destroy rc 0")]
        got = [l for l in q.command("; ".join(f"/hsm_test 0 {c}" for c, _ in steps), timeout=60).splitlines()
               if l.startswith("HSM: ")]
        assert got == [f"HSM: vm0 {w}" for _, w in steps], got
        quiet = re.findall(r"^\[hv\] VM2: PCI 0:2\.0 quiesced$", q.transcript[mark:], re.M)
        assert len(quiet) == 3, q.transcript[mark:]
        print(f"Service VM's PCI only its 00:0d.0; real-time VM2 --pt 0x10: tree + pcie@3f000000, "
              f"probe-only; 00:02.0 1234:11e8 alone, BAR0 0x{bar0:x} (GPA = HPA, cannot move), ID "
              f"{regs[0]} and ~x; 00:00.0, 00:01.0 all ones; edu DMA through its RAM ok, "
              f"0x80080000 blocked (SMMU fault), 4 INTx on INTID 37; DM exit: "
              f"{dm4[-1][4:]}, config and BAR still answer; destroyed: quiesced x{len(quiet)}, "
              f"{len(steps)} assign/deassign/lifecycle steps exact", flush=True)
        # MSI-X end to end: A real-time VM2 is given QEMU's e1000e
        # -- behind a PCIe root port, host 01:00.0 (StreamID and
        # ITS DeviceID 0x100), seen by VM2 at the port's 00:04.0 -- its DM
        # exits, then e1000e_msix.ko raises each of the
        # 5 vectors (the table trapped, each vector bound -- physical ITS
        # EventID i -- and its message the hypervisor's), masks vector 2
        # (the device's mask bit: it keeps the message pending, the PBA
        # read through the trap shows it) and unmasks it.
        mark = len(q.transcript)
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--cpu_affinity 3,2 --rtvm --pt 0x100 > /tmp/dm5.log 2>&1 & echo $! > /tmp/dm5.pid")
        vm2_shell(q)
        assert re.search(r"^\[hv\] PCI 1:0\.0 8086:10d3 -> VM2\n(?:.*\n)*?\[hv\]   seen by VM2 at 0:4\.0$",
                         q.transcript[mark:], re.M), "no assign line"
        q.focus(0)
        dm5 = q.command("kill -TERM $(cat /tmp/dm5.pid); wait $(cat /tmp/dm5.pid); echo rc=$?; cat /tmp/dm5.log",
                        timeout=30)
        assert "rc=0" in dm5.splitlines() and "dm: vm2 real-time, left running" in dm5 and \
            "dm: vm2 device 0x100 INTx: the hypervisor's line, bound" in dm5, dm5
        assert re.search(r"^\[hv\] VM2: PCI 1:0\.0 INTx -> line 35$", q.transcript[mark:], re.M), "no INTx line"
        q.focus(2)
        mlines, mrows, mchips = msix_check(q.command(MSIX_CMD.format(bb="", ko="/e1000e_msix.ko"), timeout=30))
        assert mlines == [l.format("0000:00:04.0") for l in MSIX_OK] and msix_rows_ok(mrows) and \
            mchips == ["ITS-PCI-MSIX-0000:00:04.0"], (mlines, mrows, mchips)
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        got = [l for l in q.command("/hsm_test 0 vmop pause 2; /hsm_test 0 vmop destroy 2", timeout=30).splitlines()
               if l.startswith("HSM: ")]
        assert got == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], got
        print(f"MSI-X ARM, function behind a root port: real-time VM2 --pt 0x100 (e1000e behind a root port, "
              f"seen at 00:04.0), DM exited: 5 MSI-X vectors each on its own "
              f"({mchips[0]}, rows {mrows}); vector 2 masked: not delivered, PBA 0x4; unmasked: delivered once, "
              f"PBA 0x0", flush=True)
        # INTx behind a root port: VM2 is given the edu behind rp7 (host
        # 03:00.0, seen at the port's 00:07.0). Its BDF names no line, so
        # the DM asks the hypervisor, which binds the one the port's slot
        # wires (INTID 38) -- the line VM2's interrupt-map gives slot 7 --
        # and stops forcing INTx Disable; edu_dma's 4 transfers raise it.
        mark = len(q.transcript)
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--cpu_affinity 3,2 --rtvm --pt 0x300 > /tmp/dm7.log 2>&1 & echo $! > /tmp/dm7.pid")
        vm2_shell(q)
        assert re.search(r"^\[hv\] VM2: PCI 3:0\.0 INTx -> line 38$", q.transcript[mark:], re.M), "no INTx line"
        q.focus(0)
        dm7 = q.command("kill -TERM $(cat /tmp/dm7.pid); wait $(cat /tmp/dm7.pid); echo rc=$?; cat /tmp/dm7.log",
                        timeout=30)
        assert "rc=0" in dm7.splitlines() and "dm: vm2 real-time, left running" in dm7 and \
            "dm: vm2 device 0x300 INTx: the hypervisor's line, bound" in dm7, dm7
        q.focus(2)
        lines, row = edu_dma(q.command("dmesg -c > /dev/null; insmod /edu_dma.ko outside=0x80080000; "
                                       "dmesg | grep edu_dma:; grep edu_dma /proc/interrupts", timeout=30))
        assert row == (38, 4) and len(lines) == 4 and lines[1:] == EDU_DMA_OK[1:] and \
            re.fullmatch(EDU_DMA_OK[0].replace("00:02.0", "00:07.0").format(r"\d+"), lines[0]), (lines, row)
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        got = [l for l in q.command("/hsm_test 0 vmop pause 2; /hsm_test 0 vmop destroy 2", timeout=30).splitlines()
               if l.startswith("HSM: ")]
        assert got == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], got
        print("INTx behind a root port: real-time VM2 --pt 0x300 (edu behind a root port, seen at 00:07.0), "
              "the hypervisor bound INTID 38; edu DMA through its RAM ok, 0x80080000 blocked, 4 INTx on "
              "INTID 38; e1000e behind its port bound INTID 35 the same way", flush=True)
        # Behind a switch: rp9 -> upstream port 04:00.0 -> downstream ports
        # 05:00.0 and 05:01.0 (QEMU's have no ACS: the root port's subtree
        # is one isolation group), an edu below each. VM2 is given the one
        # below 05:01.0 (host 07:00.0), seen at that port's 00:01.0; its INTA
        # reaches the root port as INTB, host line 37, while VM2's
        # interrupt-map gives slot 1 line 36.
        mark = len(q.transcript)
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--cpu_affinity 3,2 --rtvm --pt 0x700 > /tmp/dm8.log 2>&1 & echo $! > /tmp/dm8.pid")
        vm2_shell(q)
        assert re.search(r"^\[hv\] PCI 7:0\.0 1234:11e8 -> VM2\n(?:.*\n)*?\[hv\]   seen by VM2 at 0:1\.0$",
                         q.transcript[mark:], re.M), "no switch assign line"
        assert re.search(r"^\[hv\] VM2: PCI 7:0\.0 INTx -> line 37 \(VM2's 36\)$", q.transcript[mark:], re.M), \
            "no swizzled INTx line"
        q.focus(0)
        dm8 = q.command("kill -TERM $(cat /tmp/dm8.pid); wait $(cat /tmp/dm8.pid); echo rc=$?; cat /tmp/dm8.log",
                        timeout=30)
        assert "rc=0" in dm8.splitlines() and "dm: vm2 device 0x700 INTx: the hypervisor's line, bound" in dm8, dm8
        q.focus(2)
        lines, row = edu_dma(q.command("dmesg -c > /dev/null; insmod /edu_dma.ko outside=0x80080000; "
                                       "dmesg | grep edu_dma:; grep edu_dma /proc/interrupts", timeout=30))
        assert row == (36, 4) and len(lines) == 4 and lines[1:] == EDU_DMA_OK[1:] and \
            re.fullmatch(EDU_DMA_OK[0].replace("00:02.0", "00:01.0").format(r"\d+"), lines[0]), (lines, row)
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        got = [l for l in q.command("/hsm_test 0 vmop pause 2; /hsm_test 0 vmop destroy 2", timeout=30).splitlines()
               if l.startswith("HSM: ")]
        assert got == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], got
        print("Behind a switch: real-time VM2 --pt 0x700 (edu below a switch's downstream port 05:01.0, seen at "
              "00:01.0): host line 37 (INTB at the root port), VM2's 36; edu DMA through its RAM ok, 0x80080000 "
              "blocked, 4 INTx on VM2's INTID 36", flush=True)
        # SR-IOV hand-off: VM1 holds QEMU's igb PF (host 02:00.0, seen at
        # 00:05.0) and turns two VFs on; the DM lends VF 1 (02:10.2: function
        # 2, stride 2) to a real-time VM2, which sees it at function 0,
        # 00:05.0, where Linux looks, and drives it with igbvf
        # (link from the PF over the mailbox, MSI-X through the vITS).
        # Meanwhile VM1 reads the VF as absent and its VF Enable clear
        # waits (SR-IOV Control at 0x168 keeps VFE); VM2's destroy gives
        # the VF back, and the clear follows.
        t0 = time.monotonic()
        pf, vf = "/sys/bus/pci/devices/0000:00:05.0", "/sys/bus/pci/devices/0000:00:15.2"
        up = ("n=$(ls {d}/net) && ip link set $n up && i=0; "
              "while [ \"$(cat /sys/class/net/$n/carrier 2>/dev/null)\" != 1 ] && [ $i -lt 10 ]; do "
              "sleep 1; i=$((i+1)); done; echo carrier=$(cat /sys/class/net/$n/carrier)")
        ctl = f"ctl=$(od -An -tx2 -j 0x168 -N2 {pf}/config | tr -d \" \")"
        q.focus(1)
        on = q.command("insmod /i2c-core.ko 2>/dev/null; insmod /i2c-algo-bit.ko && insmod /igb.ko && " +
                       up.format(d=pf) + f" && ip addr add 10.99.0.1/24 dev $n && "
                       f"echo 0 > {pf}/sriov_drivers_autoprobe && "
                       f"echo 2 > {pf}/sriov_numvfs && echo vfs=$(cat {pf}/sriov_numvfs) "
                       f"id=$(od -An -tx4 -N4 {vf}/config | tr -d \" \")", timeout=30)
        assert re.search(r"^carrier=1$", on, re.M) and re.search(r"^vfs=2 id=10ca8086$", on, re.M), on
        q.focus(0)
        mark = len(q.transcript)
        q.command(f"/hyper-dm --vmid 2 --kernel /vm2/Image --ramdisk /vm2/initrd.cpio.gz --bootargs '{VM2_ARGS}' "
                  "--cpu_affinity 3,2 --rtvm --pt 0x282 > /tmp/dm6.log 2>&1 & echo $! > /tmp/dm6.pid")
        vm2_shell(q)
        assert re.search(r"^\[hv\] PCI 2:10\.2 8086:10ca -> VM2\n(?:.*\n)*?\[hv\]   seen by VM2 at 0:5\.0$",
                         q.transcript[mark:], re.M), "no VF assign line"
        q.focus(0)
        dm6 = q.command("kill -TERM $(cat /tmp/dm6.pid); wait $(cat /tmp/dm6.pid); echo rc=$?; cat /tmp/dm6.log",
                        timeout=30)
        assert "rc=0" in dm6.splitlines() and "dm: vm2 real-time, left running" in dm6 and \
            "dm: vm2 device 0x282 INTx: none, MSI only" in dm6, dm6
        q.focus(2)
        # igbvf's watchdog raises its rx vector every 2 s once the link is up
        vf2 = q.command("insmod /igbvf.ko && " + up.format(d="/sys/bus/pci/devices/0000:00:05.0") +
                        " && sleep 3 && echo $(grep ITS-PCI-MSIX-0000:00:05.0 /proc/interrupts | "
                        "awk '{n++; s+=$2+$3} END{print \"msix=\" n \" irqs=\" s}')", timeout=30)
        m = re.search(r"^msix=3 irqs=(\d+)$", vf2, re.M)
        assert re.search(r"^carrier=1$", vf2, re.M) and m and int(m.group(1)) > 0, vf2
        # The guest resets its VF (sysfs reset: FLR), igbvf bound: the
        # device's MSI-X table is cleared, and Linux's restore
        # (pci_restore_msi_state) writes the messages back -- the only writes
        # of them; igbvf's reset_prepare / reset_done take the interface down
        # and up around it (rings, interrupt enables), no message. The
        # interrupts go on, and traffic once the PF answers the VF's reset
        # (its link may take more than the 10 s waited for).
        vfd = "/sys/bus/pci/devices/0000:00:05.0"
        vf_irqs = ("echo $(grep ITS-PCI-MSIX-0000:00:05.0 /proc/interrupts | "
                   "awk '{n++; s+=$2+$3} END{print \"msix=\" n \" irqs=\" s}')")
        rst = q.command(f"ip addr add 10.99.0.2/24 dev $(ls {vfd}/net) && {vf_irqs}; "
                        f"echo rm=$(cat {vfd}/reset_method); echo 1 > {vfd}/reset; echo reset=$?; "
                        f"{up.format(d=vfd)}; "
                        f"ping -c 5 -W 2 10.99.0.1; sleep 3; {vf_irqs}", timeout=60)
        rst_n = [int(n) for n in re.findall(r"^msix=3 irqs=(\d+)$", rst, re.M)]
        pong = re.search(r"^(\d+) packets transmitted, (\d+) packets received", rst, re.M)
        assert re.search(r"^rm=flr$", rst, re.M) and re.search(r"^reset=0$", rst, re.M) and \
            len(rst_n) == 2 and rst_n[1] > rst_n[0] and pong and int(pong.group(2)) >= 1, rst
        q.focus(1)
        held = q.command(f"echo id=$(od -An -tx4 -N4 {vf}/config | tr -d \" \"); echo 0 > {pf}/sriov_numvfs; "
                         f"echo vfs=$(cat {pf}/sriov_numvfs) {ctl}", timeout=30)
        m = re.search(r"^vfs=0 ctl=([0-9a-f]{4})$", held, re.M)
        assert re.search(r"^id=ffffffff$", held, re.M) and m and int(m.group(1), 16) & 9 == 9, held
        q.focus(2)
        # the VF still answers in VM2: its class dword is the device's own
        # (all ones were it off); its link does not come back: VM1's igb,
        # its VFs off, answers no VF mailbox
        still = q.command("echo cls=$(od -An -tx4 -j8 -N4 /sys/bus/pci/devices/0000:00:05.0/config | tr -d \" \")")
        assert re.search(r"^cls=02000001$", still, re.M), still
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM2 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.focus(0)
        mark = len(q.transcript)
        got = [l for l in q.command("/hsm_test 0 vmop pause 2; /hsm_test 0 vmop destroy 2", timeout=30).splitlines()
               if l.startswith("HSM: ")]
        assert got == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], got
        assert re.search(r"^\[hv\] VM2: PCI 2:10\.2 quiesced\n(?:.*\n)*?\[hv\] SMMUv3: StreamID 0x282 "
                         r"detached, aborted again$", q.transcript[mark:], re.M), q.transcript[mark:]
        q.focus(1)
        off = q.command(f"echo {ctl}")
        m = re.search(r"^ctl=([0-9a-f]{4})$", off, re.M)
        assert m and int(m.group(1), 16) & 9 == 0, off
        q.focus(0)
        print(f"SR-IOV: VM1 holds the igb PF and turns 2 VFs on; DM --rtvm --pt 0x282 lends VF 1 (function 2) to VM2 "
              f"(seen at 00:05.0, function 0): igbvf link up, its 3 MSI-X vectors delivered through the vITS; reset by VM2 (FLR): "
              f"interrupts {rst_n[0]} -> {rst_n[1]}, ping {pong.group(2)}/{pong.group(1)}; meanwhile VM1 reads it all-ones "
              f"and its VF Enable clear waits; VM2 destroyed: quiesced, StreamID detached, VFs then off "
              f"({time.monotonic() - t0:.0f} s)", flush=True)
        # ADR-0038: the DM launches the post-launched VM2 on
        # 128 MB of its own memory -- the HSM pins and maps it -- and the
        # guest's store into its last 8 bytes shows up in the DM's buffer;
        # destroy hands the pages back, so a second round works the same.
        # ADR-0039: the guest reads the first word at x0 and
        # it is the device tree the DM built for its RAM.
        # (Each create also logs the hypervisor's launch line.)
        # each round also gives VM2 the PL061 (no static VM has
        # it in this profile) before it starts; the guest reads its AMBA
        # PeripheralID0 (0x61) through its own Stage-2 -- so destroy took
        # the device back, or the second round's assign would be refused.
        t0 = time.monotonic()
        dm2 = [l for l in q.command("/hyper-dm --vmid 2 --launch-test --pt 0x9030000",
                                    timeout=120).splitlines()
               if l.startswith("dm: ") and " RAM in " not in l]
        took = time.monotonic() - t0           # the map cost (2 MB pages when free)
        rounds = ["dm: vm2 created, 128 MB at 0x40000000",
                  "dm: vm2 device 0x9030000 assigned",
                  "dm: vm2 wrote its last 8 bytes into our memory",
                  r"dm: vm2 found our \d+-byte device tree at x0 = 0x42000000",
                  "dm: vm2 read 0x61 from its device at 0x9030fe0",
                  "dm: vm2 destroyed"]
        want = rounds + rounds + ["dm: vm2 launch test passed twice"]
        assert len(dm2) == len(want) and all(re.fullmatch(w, l) for w, l in zip(want, dm2)), dm2
        print(f"{dm2[-1]} ({took:.1f} s for two 128 MB rounds)", flush=True)
        print(f"{dm2[3]}", flush=True)
        print(f"{dm2[1]}, {dm2[4]}; destroyed and assigned again", flush=True)
        # the refusals, each with its exact errno; then assign,
        # deassign, assign, and destroy takes it back (VM1 runs, VM2 is
        # EMPTY until the create here).
        steps = [("dev assign 2 0x9030000", "assign 2 0x9030000 rc -22"),   # EMPTY
                 ("dev assign 1 0x9030000", "assign 1 0x9030000 rc -22"),   # STARTED
                 ("dev assign 0 0x9030000", "assign 0 0x9030000 rc -22"),   # itself
                 ("dev assign 9 0x9030000", "assign 9 0x9030000 rc -19"),   # no VM
                 ("vmop create 2", "create rc 0"),
                 ("dev assign 2 0x9000000", "assign 2 0x9000000 rc -1"),    # console UART
                 ("dev assign 2 0x8000000", "assign 2 0x8000000 rc -1"),    # GICD
                 ("dev assign 2 0x9050000", "assign 2 0x9050000 rc -1"),    # SMMUv3
                 ("dev assign 2 0x9040000", "assign 2 0x9040000 rc -19"),   # not listed
                 ("dev deassign 2 0x9030000", "deassign 2 0x9030000 rc -19"),
                 ("dev assign 2 0x9030000", "assign 2 0x9030000 rc 0"),
                 ("dev assign 2 0x9030000", "assign 2 0x9030000 rc -16"),
                 ("dev deassign 2 0x9030000", "deassign 2 0x9030000 rc 0"),
                 ("dev assign 2 0x9030000", "assign 2 0x9030000 rc 0"),
                 ("vmop destroy 2", "destroy rc 0"),
                 ("vmop create 2", "create rc 0"),
                 ("dev assign 2 0x9030000", "assign 2 0x9030000 rc 0"),     # reclaimed
                 ("vmop destroy 2", "destroy rc 0")]
        dev = [l for l in q.command("; ".join(f"/hsm_test 0 {c}" for c, _ in steps),
                                    timeout=60).splitlines() if l.startswith("HSM: ")]
        assert dev == [f"HSM: vm0 {w}" for _, w in steps], dev
        print(f"{len(steps)} assign/deassign/lifecycle steps, refusals exact", flush=True)
        # the requests woke the consumer through the io_req
        # upcall line, not a poll -- its interrupt count is at least 2.
        irqs = q.command("grep hsm-upcall /proc/interrupts")
        m = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)", irqs, re.M)
        assert m is not None and int(m.group(1)) + int(m.group(2)) >= 2, irqs
        q.focus(1)
        # the lifecycle is the Service VM's alone.
        own = q.command("/hsm_test 1 vmop destroy 0").strip()
        assert own == "HSM: vm1 destroy rc -1", own        # -EPERM
        own = q.command("/hsm_test 1 dev assign 2 0x9030000").strip()
        assert own == "HSM: vm1 assign 2 0x9030000 rc -1", own   # -EPERM
        own = q.command("/hsm_test 1 dev assign 2 0x10").strip()
        assert own == "HSM: vm1 assign 2 0x10 rc -1", own        # -EPERM
        print("boot/topology/console: PASS", flush=True)
        # the read VM0 does in the last step, now from static VM1, no device
        # model attached: its tree puts no DM device there, so no DM will
        # ever answer. It takes the same abort instead of waiting
        # (BLOCKED_IO) for good. Before the watchdog's reset, which boots
        # VM1 again without the oops.
        q.command("cd /tmp && zcat /vm2/initrd.cpio.gz | cpio -id mmio_peek.ko 2>/dev/null; cd /")
        mark = len(q.transcript)
        rc = abort_rc(q, f"taskset 2 insmod /tmp/mmio_peek.ko addr={SEA_IPA:#x}")
        assert rc == "139", f"VM1's insmod not killed by an abort: {rc}, BLOCKED_IO vCPU1." \
            f"{blocked_io(hv_sched(q), 1)} {q.transcript[mark:][-600:]!r}"
        oops = q.command("dmesg | grep 'Internal error'")   # no colon: its echo is no panic match
        assert SEA_OOPS in oops, oops
        assert q.command("taskset 2 sh -c 'cut -d\" \" -f39 /proc/self/stat'").split() == ["1"]
        sea1 = q.transcript[mark:]          # the panic check below excludes it
        assert sea_only(sea1), sea1[-2000:]
        print(f"VM1 read IPA {SEA_IPA:#x} with no DM attached: synchronous external abort, "
              "the kernel killed insmod, vCPU1 runs on", flush=True)
        # the static VM1's watchdog: kicks stopped, the hypervisor
        # resets it and, as on its own reboot, boots it again.
        # VM0 idle: its wfi traps while pCPU0 owes the scrub, so VM1's RAM
        # comes back between its wakes (about 4-8 s), not in 2 ms per
        # 10 ms quantum (18 s and more). A busy host can slow one round
        # past 15 s: one of three below it is enough, the rest holds in each.
        for resets in (1, 2, 3):
            mark = len(q.transcript)
            wd = q.command("insmod /watchdog.ko && insmod /sp805_wdt.ko && [ -c /dev/watchdog0 ] && "
                           "echo dev-ok && watchdog -T 2 -t 1 /dev/watchdog0 && sleep 3")
            assert wd.split()[-1] == "dev-ok" and \
                "vwdt: VM1 timed out" not in q.transcript[mark:], wd
            t0 = time.monotonic()
            q.send("killall -9 watchdog\n")
            q.wait(r"\[hv\] vwdt: VM1 timed out twice - reset\n", 30)    # may follow the prompt
            took = time.monotonic() - t0
            q.wait(r"^\[hv\] VM1 rebooted from its boot image \(0\)\n", 60)
            back = time.monotonic() - t0 - took
            assert 0.5 <= took <= 10.0 and "hv.vm=1" in q.reach_shell().split(), took
            # the PF reset at the reboot: its BARs and VF BARs where they were
            pf_bars_same(pf_bars, q.command("dmesg | grep 'pci 0000:00:05.0: .*BAR'"))
            print(f"static VM1 kicked 3 s against 2 s, no reset; kicks stopped -> "
                  f"hypervisor reset in {took:.1f} s, rebooted from its boot image {back:.1f} s "
                  f"later, shell back (round {resets})", flush=True)
            if back < 15.0:
                break
        assert back < 15.0, f"VM1's RAM back {back:.1f} s after the reset, 15 s or more in every round"
        # no device model manages the static VM1, so the hypervisor
        # reboots it: its boot image back, as QEMU loaded it, and a shell.
        # Its 256 MB come back in chunks from pCPU0, which the Service
        # VM's CPU0 shares: a loop there, busy, never misses the CPU
        # for long (in one go it lost it about 1 s).
        q.focus(0)
        q.command("rm -f /tmp/gap /tmp/gap.stop; taskset 1 sh -c 'read a b </proc/uptime; "
                  "p=${a%.*}${a#*.}; m=0; while [ ! -e /tmp/gap.stop ]; do read a b </proc/uptime; "
                  "c=${a%.*}${a#*.}; [ $((c - p)) -gt $m ] && m=$((c - p)); p=$c; done; "
                  "echo $m >/tmp/gap' & true")
        q.focus(1)
        t0 = time.monotonic()
        q.send("reboot -f\n")
        q.wait(r"^\[hv\] PSCI: VM1 SYSTEM_RESET - stopping all vCPUs\n", 30)
        # its RAM gets about 2 ms of every quantum while CPU0 is busy
        q.wait(r"^\[hv\] VM1 rebooted from its boot image \(0\)\n", 60)
        assert "hv.vm=1" in q.reach_shell().split(), "VM1's shell after the reboot"
        took = time.monotonic() - t0
        q.focus(0)
        gap = int(q.command("touch /tmp/gap.stop; while [ ! -s /tmp/gap ]; do sleep 1; done; "
                            "cat /tmp/gap").split()[-1]) * 10
        q.focus(1)
        assert gap < 400, f"the Service VM's CPU0 stalled {gap} ms during VM1's reboot"
        pf_bars_same(pf_bars, q.command("dmesg | grep 'pci 0000:00:05.0: .*BAR'"))
        print(f"VM1 reboot -> reloaded by the hypervisor, shell back in {took:.1f} s; "
              f"the Service VM's CPU0 waited at most {gap} ms", flush=True)
        # SYSTEM_OFF cannot return a guest completion marker.
        q.send("poweroff -f\n")
        q.wait(r"^\[hv\] PSCI: VM1 SYSTEM_OFF - stopping all vCPUs\n", 30)
        q.topology(stopped=True)
        q.focus(0)
        # act on VM1's power-off as a device model would (ADR-0037):
        # the lifeline says "off"; pause, destroy, create; a branch-to-self at
        # the static entry stands in for a loaded image; start, then pause and
        # destroy again. Illegal transitions are refused along the way, and
        # so are reset and destroy while an io_req consumer serves VM1.
        entry = re.search(r"^\[hv\] Linux guest: VMID=2 entry=(0x[0-9a-f]+)",
                          q.transcript, re.M).group(1)
        # create re-runs VM1's boot-vCPU reset, which logs the launch line
        # in the middle of the output: compare the HSM lines only.
        life = [l for l in q.command(f"/hsm_test 0 lifecycle 1 {entry}").splitlines()
                if l.startswith("HSM: ")]
        assert life == [
            # the watchdog's resets, the reboot, this power-off
            f"HSM: vm0 lifeline event 1 seq {resets + 2} lc 2",
            "HSM: vm0 reset running rc -16",
            "HSM: vm0 start running rc -22",
            "HSM: vm0 destroy self rc -22",
            "HSM: vm0 attached pause rc 0 quiesced 1",
            "HSM: vm0 destroy attached rc -16",
            "HSM: vm0 reset attached rc -16",
            "HSM: vm0 destroy rc 0 lc 0",
            "HSM: vm0 start empty rc -22",
            "HSM: vm0 create rc 0 lc 1",
            "HSM: vm0 start rc 0 lc 2 online 1",
            "HSM: vm0 final pause rc 0 quiesced 1",
            "HSM: vm0 final destroy rc 0 lc 0",
        ], life
        print("VM1 off -> destroy, create, start, destroy via ioctls; "
              "illegal transitions refused", flush=True)
        # a static VM given the function at run time gets a
        # domain of its RAM and the StreamID attached; its destroy detaches
        # it (aborted again) and frees the domain -- so VM2 can take it.
        mark = len(q.transcript)
        steps = [("vmop create 1", "create rc 0"),
                 ("dev assign 1 0x10", "assign 1 0x10 rc 0"),
                 ("dev assign 2 0x10", "assign 2 0x10 rc -22"),     # EMPTY
                 ("vmop destroy 1", "destroy rc 0"),
                 ("vmop create 2", "create rc 0"),
                 ("dev assign 2 0x10", "assign 2 0x10 rc 0"),
                 ("vmop destroy 2", "destroy rc 0")]
        got = [l for l in q.command("; ".join(f"/hsm_test 0 {c}" for c, _ in steps), timeout=60).splitlines()
               if l.startswith("HSM: ")]
        assert got == [f"HSM: vm0 {w}" for _, w in steps], got
        tail = q.transcript[mark:]
        assert re.search(r"^\[hv\] PCI 0:2\.0 1234:11e8 -> VM1$", tail, re.M) and \
            re.search(r"^\[hv\] VM1: PCI 0:2\.0 quiesced\n(?:.*\n)*?\[hv\] SMMUv3: StreamID 0x10 detached, "
                      r"aborted again$", tail, re.M) and \
            re.search(r"^\[hv\] PCI 0:2\.0 1234:11e8 -> VM2$", tail, re.M), tail
        print("static VM1 given 00:02.0 at run time (SMMU domain, attached); destroy: "
              "quiesced, StreamID detached and aborted, domain freed; VM2 took it after", flush=True)
        # unload unregisters every buffer -- none stopped on a
        # corrupt ring -- and drops the devices; loading again registers
        # afresh (nothing left to replace) and the collector reads again.
        # (The kernel also prints these lines on this console: compare sets.)
        un = q.command("rmmod hsm && echo DEVICES $(ls /dev | grep -c '^acrn_') && "
                       "dmesg | grep -E 'hsm: pCPU[0-9]+ (trace|hvlog) '")
        gone = set(re.findall(r"hsm: pCPU(\d+) (trace|hvlog) unregistered, (\d+) dropped$", un, re.M))
        assert sorted((int(c), t) for c, t, _ in gone) == \
            sorted((c, t) for c in range(PCPUS) for t in ("trace", "hvlog")) and \
            re.search(r"^DEVICES 0$", un, re.M) and \
            not re.search(r"stopped|failed|replaced", un), un
        re_in = q.command(f"insmod /hsm.ko && echo LOADS $(dmesg | grep -c 'hsm: trace/log buffers on "
                          f"{PCPUS} pCPUs') REPLACED $(dmesg | grep -c 'replaced a registration') && "
                          "mkdir -p /tmp/trace2 && /hyper-trace 1 /tmp/trace2 /dev/acrn_trace_0 2>&1")
        assert re.search(r"^LOADS 2 REPLACED 0$", re_in, re.M) and \
            re.search(r"^hyper-trace: acrn_trace_0: [1-9]\d* entries", re_in, re.M), re_in
        print("HSM unload unregistered " + ", ".join(f"pCPU{c} {t} {n} dropped"
                                                          for c, t, n in sorted(gone)) +
              "; reload registered again, collector read pCPU0", flush=True)
        # the HSM's user interface under a short seeded fuzz, after every
        # hsm_test check (it stops consumers and destroys VM2): nothing
        # leaks, the kernel reports nothing, the module still unloads.
        failed = hsm_fuzz_round(q, HSM_FUZZ_SEED, HSM_FUZZ_SECONDS)
        assert not failed, f"hsm fuzz: {failed}"
        print(f"HSM fuzz seed {HSM_FUZZ_SEED}, {HSM_FUZZ_SECONDS} s: no leak, no kernel report, "
              f"cases {', '.join(HSM_FUZZ_CASES)} pass, unload clean", flush=True)
        # NO_HZ_IDLE legitimately stops arch_timer on an idle CPU. Pin a timer
        # workload on EACH surviving vCPU before requiring counter progress.
        for cpu in (0, 1):
            q.command(f"taskset -c {cpu} sleep 0.1")
            q.command(f"taskset -c {cpu} sh -c 'while :; do sleep 0.1; done' >/dev/null 2>&1 & echo $!")
        before = timer_counts(q.command("grep arch_timer /proc/interrupts"))
        q.command("sleep 3")
        after = timer_counts(q.command("grep arch_timer /proc/interrupts"))
        assert all(b > a for a, b in zip(before, after)), f"timer stalled: {before} -> {after}"
        assert "hv.vm=0" in q.command("cat /proc/cmdline").split()
        # ADR-0038: the Service VM has 768 MB (room for post-launched VMs'
        # RAM); the kernel reports a little less than it was given.
        mem = int(q.command("sed -n 's/^MemTotal: *\\([0-9]*\\) kB/\\1/p' /proc/meminfo"))
        assert 600 * 1024 < mem <= 768 * 1024, mem
        assert not PANIC.search(q.transcript.replace(sea1, "").replace(sea2, "")), "panic in log"
        print(f"survivor timers: {before} -> {after}; console: PASS", flush=True)
        # nothing typed into any VM was dropped -- every byte the
        # gate sent fitted its VM's ring.
        q.enter_shell()
        q.send("vm_list\n")
        mark = len(q.transcript)
        q.wait(r"hv> ")
        table = q.transcript[mark:]
        assert "console input dropped" not in table, table
        print("no console input dropped", flush=True)
        # every SMCCC call the guests' Linux makes has an answer;
        # a new boot probe must not fall to the hypervisor's unknown path.
        unknown = re.findall(r"\[hv\] (?:PSCI: unknown fn|HVC: unknown func_id)=\S+",
                             q.transcript)
        assert not unknown, f"unanswered SMCCC calls: {sorted(set(unknown))}"
        # every pCPU traps guest debug-register access (MDCR_EL2):
        # each Linux CPU's boot-time OSLAR_EL1 write reaches EL2 on its own
        # pCPU, which reports its first such trap. A pCPU missing here lets
        # a guest program the physical breakpoints / PMU, unswitched across
        # VMs. The registers the vCPU's debug shadow owns are not unhandled.
        pcpus = {0} | {int(n) for n in re.findall(r"\[hv\] pCPU(\d+) online", q.transcript)}
        trapped = {int(n) for n in re.findall(
            r"\[hv\] vdebug: pCPU(\d+) traps guest debug registers", q.transcript)}
        unhandled = re.findall(r"\[hv\] EC=0x18 unhandled sysreg cpu\d+ (S2_0_\S+)", q.transcript)
        assert not unhandled, f"debug registers left unhandled: {sorted(set(unhandled))}"
        assert pcpus <= trapped, f"debug traps missing on pCPU {sorted(pcpus - trapped)}"
        print(f"debug-register traps on pCPU {sorted(trapped)}", flush=True)
        # a read nothing backs: the Service VM's kernel, on vCPU1, reads an
        # IPA no window maps and nothing emulates (VM2's mmio_peek.ko, the
        # same kernel build). As on a bus with nothing there, it takes a
        # synchronous external abort (EC 0x25, DFSC 0x10): the kernel oopses
        # and kills insmod, and vCPU1 runs on. Last: the oops taints the kernel.
        q.focus(0)
        q.command("cd /tmp && zcat /vm2/initrd.cpio.gz | cpio -id mmio_peek.ko 2>/dev/null; cd /")
        mark = len(q.transcript)
        rc = abort_rc(q, f"taskset 2 insmod /tmp/mmio_peek.ko addr={SEA_IPA:#x}")
        assert rc == "139", f"insmod not killed by an abort (vCPU1 lost?): {rc} " \
            f"{q.transcript[mark:][-600:]!r}"
        oops = q.command("dmesg | grep 'Internal error:'")
        assert "Internal error: synchronous external abort: 0000000096000010 [#1]" in oops, oops
        assert q.command("taskset 2 sh -c 'cut -d\" \" -f39 /proc/self/stat'").split() == ["1"]
        print(f"VM0 read IPA {SEA_IPA:#x} nothing backs on vCPU1: synchronous external abort, "
              "the kernel killed insmod, vCPU1 runs on", flush=True)
        print("Linux XVM PASS", flush=True)
    finally:
        q.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--log", default="/tmp/linux-xvm.log")
    args = parser.parse_args()
    if args.self_test:
        self_test()
    else:
        run(args.log)
