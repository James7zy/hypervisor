#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""x86 Linux gate: two SMP Linux VMs, console focus, IPI wake, guest reset.

--vmx: the VMX backend under KVM (nested VMX), the same
flow and checks; only the hypervisor's log prefix and the exit codes in
the trace differ (EXITS)."""
import argparse
import io
import os
import re
import socket
import sys
import time
from unittest import mock

sys.dont_write_bytecode = True          # no __pycache__ in the tree from this import
from run_linux_xvm_test import (ABI, INPUT_SYSFS, MOCK, PROC_STATE, ROOT, SCHED_PICKS,  # noqa: E402
                                SCHED_PREEMPTED, XFERS, IDLE_WFX_MAX, Qemu, od_read, idle_wfx,
                                pnmi_backtrace, sched_picks, trace_format)

# Images staged by QEMU's loader at each VM's ram_pa + the builder's GPAs
# (board.h, x86_boot.h): bzImage at 64 MB, initramfs at 128 MB.
STAGE = {0: (0x44000000, 0x48000000), 1: (0x84000000, 0x88000000)}
FAILED = r"Kernel panic|\[hv\] BUG|parked|EXCEPTION"
FORBIDDEN = r"FW_BUG|APIC ID mismatch|failed to report alive|unchecked MSR|ACPI (BIOS )?Error"
# Linux skips the IPI when CPU1 is awake already (49 of 50 seen), so 90%.
IPI_RUNS, IPI_MIN, IPI_SECS = 50, 45, 10
PCPUS = 4                   # board.mk: one trace and one log buffer each
SHM = "/dev/shm/hyper-shm"  # the Service VM side of VM2's ivshmem
IVSHMEM = "/sys/bus/pci/devices/0000:00:04.0"   # after the three virtio-pci slots
RNG = "/sys/bus/pci/devices/0000:00:03.0"       # virtio-rng, INTA on GSI 19
WDT = "/sys/bus/pci/devices/0000:00:1e.0"       # the hypervisor's i6300ESB
VIRTIO_PCI_NOTIFY = 0x3000  # virtio_pci.h: the doorbells' offset in BAR4
# The x86 probes (trace.h): the backend's exit dispatch, the physical
# interrupt dispatch (x86_irq, as arm64's) and the common hypercall entry.
TRACE_EVENTS = {0x10, 0x10001, 0x10012, 0x20}   # and the scheduler's picks
# Per backend: the physical-interrupt exit, and every exit code its dispatch
# handles (svm.c, vmx.c; anything else parks the vCPU). SVM: the VMCB's
# EXITCODE (vmcb.h); VMX: the basic exit reason, with bit 31 (entry
# failure) and the other flag bits clear (vmcs.h).
EXITS = {
    "SVM": (0x60, {0x40 + 1, 0x40 + 17, 0x60, 0x61, 0x64, 0x72, 0x76, 0x78, 0x7a, 0x7b, 0x7c,
                   0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x8a, 0x8b, 0x8d, 0x400}),
    "VMX": (1, {0, 1, 7, 10, 12, 13, 18, *range(19, 28), 28, 30, 31, 32, 36, 39, 43, 44, 45, 48, 50,
                53, 55, 56, 59}),
}
# VMX with virtual-interrupt delivery: the CPU delivers the vLAPIC's
# interrupts, so no interrupt-window exit (7); a level vector's EOI (the
# virtio devices' fasteoi lines) is an EOI-induced exit (45), an edge one
# none; ICR writes (IPIs) are still APIC writes (56).
VMX_INTR_WINDOW, VMX_EOI_INDUCED, VMX_APIC_WRITE = 7, 45, 56
APICV = ("APIC-register virtualization", "virtual-interrupt delivery", "posted interrupts")
# TPR shadow under them: caps_init stacks them all, so one off turns off
# every layer above it too. --vmx-off: QEMU's vmx-<name> for each, same order.
LAYERS = ("TPR shadow",) + APICV
VMX_OFF = ("flexpriority", "apicv-register", "apicv-vid", "posted-intr")


def apicv_layers(off=()):
    """The LAYERS expected on with the VMX_OFF features in `off` off."""
    return LAYERS[:min((VMX_OFF.index(o) for o in off), default=len(LAYERS))]
# A VM's power-off prints each pCPU's IPI counters; VMX with posted
# interrupts adds the notifications sent and those the host took.
IPIS = re.compile(r"^\[hv\] (SVM|VMX): pCPU(\d+) kicks (\d+) ticks (\d+)(?: posted sent (\d+) host (\d+))?$", re.M)


def apicv_on(backend, log, on=LAYERS):
    """VMX: the "VMX on:" line has TPR shadow if `on` has it, else CR8 exits,
    and after VPID (either way) names exactly the APICV layers of `on`;
    SVM has none to check."""
    m = re.search(r"^x86: VMX on: (.*)$", log, re.M)
    items = m[1].split(", ") if m else []
    return backend != "VMX" or (len(items) >= 4 and items[2] == ("TPR shadow" if LAYERS[0] in on else "CR8 exits")
                                and items[4:] == [a for a in on if a in APICV])


def ipi_counts(backend, log, pi=True):
    """The last IPI counters of each pCPU, {pcpu: (kicks, ticks, sent, host)};
    None unless every line is the backend's, VMX's with posted interrupts
    (`pi`) with the posted counts, some notification sent and
    pi_mostly_in_guest, SVM's and the others without."""
    pi = pi and backend == "VMX"
    last = {int(m[2]): (m[1], m[5]) + tuple(int(x) for x in (m[3], m[4], m[5] or 0, m[6] or 0))
            for m in IPIS.finditer(log)}
    if not last or any(b != backend or (p is not None) != pi for b, p, *_ in last.values()):
        return None
    out = {c: tuple(v[2:]) for c, v in last.items()}
    sent = sum(v[2] for v in out.values())
    return out if not pi or (sent > 0 and pi_mostly_in_guest(out)) else None


def pi_mostly_in_guest(ipis):
    """VMX: fewer notifications reach the host's IDT gate (an idle pCPU)
    than are sent -- the rest went to a running guest, without an exit."""
    return sum(v[3] for v in ipis.values()) < sum(v[2] for v in ipis.values())


def vid_exits_ok(backend, codes, on=LAYERS):
    """VMX with virtual-interrupt delivery: the trace's exit codes hold
    EOI-induced exits and APIC writes, and no interrupt window; with
    APIC-register virtualization alone, APIC writes (windows allowed);
    without, and SVM: nothing to check."""
    if backend != "VMX" or APICV[0] not in on:
        return True
    if APICV[1] not in on:
        return VMX_APIC_WRITE in codes
    return {VMX_EOI_INDUCED, VMX_APIC_WRITE} <= codes and VMX_INTR_WINDOW not in codes


def fasteoi_irq(ints, gsi, dev):
    """Linux's IRQ number for `dev` on IO-APIC pin `gsi` (fasteoi), or None."""
    m = re.search(rf"^\s*(\d+):.*\sIO-APIC\s+{gsi}-fasteoi\s+{dev}$", ints, re.M)
    return m and int(m[1])


def exits_ok(backend, codes):
    """The trace's exit codes: the physical-interrupt exit among them, and
    none the backend's dispatch does not handle."""
    intr, handled = EXITS[backend]
    return intr in codes and codes <= handled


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


def loc_counts(text):
    """CPU0 and CPU1 local timer interrupt counts (one LOC row)."""
    rows = re.findall(r"^\s*LOC:\s+(\d+)\s+(\d+)\s+Local timer interrupts\s*$", text, re.M)
    if len(rows) != 1:
        raise AssertionError(f"want one LOC row: {text!r}")
    return tuple(map(int, rows[0]))


def hang_self_test():
    dump = ("pCPU 0 cur 0.0 idle 0 queue - slice 812 due 0 preempt 0 next 812 ticks 9\n"
            "vCPU 2.0 pCPU 2 BLOCKED queued 0 io 3 pending -1 if 1 nmi 0 init 0 sipi -1\n")
    hq = mock.Mock(transcript="hv> ", log=io.StringIO())
    # a stale prompt and the echo come first; the dump arrives in two reads
    parts = ["hv> sched\n" + dump[:40], dump[40:] + "hv> "]
    hq.send.side_effect = lambda t: None
    hq.read.side_effect = lambda t: setattr(hq, "transcript", hq.transcript + (parts.pop(0) if parts else ""))
    with mock.patch.object(time, "sleep") as nap:
        assert hv_sched(hq) == dump + "hv> ", hv_sched
        hq.send.assert_called_with("sched\n")
        # no answer: bounded (a clock 5 s on per look), and hang_dump goes
        # on to the next sample and the LAPICs
        hq.read.side_effect = None
        with mock.patch.object(time, "monotonic", side_effect=(5.0 * i for i in range(100))):
            hang_dump(hq)
        nap.assert_called_once_with(3)
    out = hq.log.getvalue()
    assert out.count("[gate] hv sched, sample ") == 2 and 'no dump: TimeoutError("no sched dump' in out, out
    assert all(f"[gate] info lapic {c}\n" in out for c in range(4)) and out.count("info lapic 3") == 2, out


def self_test():
    # a printk inside VM2's /init line (an svm DM gate's transcript)
    up = ("[vm2] x86 guest up: 4 [    2.584746] clocksource: tsc: mask: 0xffffffffffffffff "
          "max_cycles: 0x2b75f6f9728, max_idle_ns: 440795235804 \n[vm2] ns\n[vm2] cpu\n")
    assert not re.search(r"\[vm2\] x86 guest up: (\d+) cpu", up)
    assert re.search(r"\[vm2\] " + GUEST_UP, up).group(1) == "4"
    assert re.search(r"\[vm2\] " + GUEST_UP, "[vm2] x86 guest up: 2 cpu\n").group(1) == "2"
    # already in the transcript: no wait; a timeout logs the monitor's answer, then raises
    fq = mock.Mock(transcript="x\n" + up, log=io.StringIO(), wait=mock.Mock(side_effect=TimeoutError),
                   read=mock.Mock(side_effect=AssertionError("QEMU exited: 0")))
    assert guest_up(fq, 4, mark=2).group(1) == "4" and not fq.wait.called
    try:
        guest_up(fq, 2, mark=2)
        assert False, "count not checked"
    except AssertionError as e:
        assert "up: 4" in str(e), e
    try:
        with mock.patch.object(time, "sleep"):
            guest_up(fq, 4, mark=len(fq.transcript))
        assert False, "no timeout"
    except TimeoutError as e:
        assert "[gate] VM2 not up: " in fq.log.getvalue() and str(e) == "", e
        # QEMU gone: each sample says why it has no dump, the timeout stays the error
        assert fq.log.getvalue().count("no dump: AssertionError('QEMU exited: 0')") == 2, fq.log.getvalue()
    hang_self_test()
    assert loc_counts(" LOC:   123   456   Local timer interrupts\n") == (123, 456)
    for bad in ("", " LOC: 1 Local timer interrupts\n", " LOC: 1 2 Local timer interrupts\n" * 2):
        try:
            loc_counts(bad)
        except AssertionError:
            pass
        else:
            raise AssertionError("accepted invalid LOC rows")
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
    assert exits_ok("SVM", {0x60, 0x78, 0x7b, 0x400}) and exits_ok("VMX", {0, 1, 7, 12, 30, 48})
    assert exits_ok("VMX", {1, 44, 56}) and not exits_ok("SVM", {0x60, 56})
    assert exits_ok("VMX", {1, 45})
    on = ("x86: VMX on: EPT, unrestricted guest, TPR shadow, VPID, APIC-register virtualization, "
          "virtual-interrupt delivery, posted interrupts\n")
    assert apicv_on("VMX", "[hv] x\n" + on) and apicv_on("SVM", "x86: SVM on: NPT\n")
    assert not apicv_on("VMX", on.replace(", APIC-register virtualization", "")) and not apicv_on("VMX", "")
    assert not apicv_on("VMX", on.replace(", virtual-interrupt delivery", ""))
    assert not apicv_on("VMX", on.replace(", posted interrupts", ""))
    vx = ("[hv] VMX: pCPU0 kicks 9 ticks 100 posted sent 0 host 1\n"
          "[hv] VMX: pCPU1 kicks 2 ticks 90 posted sent 5 host 0\n")
    assert ipi_counts("VMX", vx) == {0: (9, 100, 0, 1), 1: (2, 90, 5, 0)}
    assert ipi_counts("VMX", vx + "[hv] VMX: pCPU1 kicks 3 ticks 95 posted sent 0 host 0\n") is None  # none sent
    assert ipi_counts("VMX", vx.replace(" posted sent 0 host 1", "")) is None
    assert ipi_counts("VMX", "") is None and ipi_counts("SVM", vx) is None
    assert ipi_counts("SVM", "[hv] SVM: pCPU0 kicks 4 ticks 7\n") == {0: (4, 7, 0, 0)}
    assert ipi_counts("SVM", "[hv] SVM: pCPU0 kicks 4 ticks 7 posted sent 1 host 0\n") is None
    assert pi_mostly_in_guest({0: (9, 100, 0, 1), 1: (2, 90, 5, 0)})
    assert not pi_mostly_in_guest({0: (9, 100, 2, 3), 1: (2, 90, 1, 0)})       # host 3 of 3 sent
    assert not pi_mostly_in_guest({0: (9, 100, 4, 0), 1: (2, 90, 0, 4)})       # host 4 of 4 sent
    assert ipi_counts("VMX", vx.replace("host 1", "host 5")) is None            # host 5 of 5 sent
    assert not apicv_on("VMX", on.replace("APIC-register virtualization", "no APIC-register virtualization"))
    assert vid_exits_ok("VMX", {1, 12, 45, 56}) and vid_exits_ok("SVM", {0x60, 7})
    assert not vid_exits_ok("VMX", {1, 7, 45, 56}) and not vid_exits_ok("VMX", {1, 56})
    assert not vid_exits_ok("VMX", {1, 45})
    ints = " 25:   1   0   IO-APIC  17-fasteoi   virtio0\n 27:   4   2   IO-APIC  19-fasteoi   virtio2\n"
    assert fasteoi_irq(ints, 19, "virtio2") == 27 and fasteoi_irq(ints, 19, "virtio0") is None
    assert fasteoi_irq(ints.replace("19-fasteoi", "19-edge"), 19, "virtio2") is None
    for backend, codes in (("SVM", {0x78, 0x400}), ("SVM", {0x60, 0x7f}), ("SVM", {0x60, 0x401}),
                           ("VMX", {12, 48}), ("VMX", {1, 2}), ("VMX", {1, 0x80000021}),
                           ("VMX", {0x60, 1}), ("SVM", {1, 0x60})):
        assert not exits_ok(backend, codes), (backend, codes)
    assert guest_lines("shm-o\nVMX: launching VMID=3 entry=0x1000000\n[vm2] up\nshm-ok\n") == "shm-ok"
    assert guest_lines("a\n[hv] x\nb\n\n[vm1] y\nc\n") == "a\nb\n\nc"
    # cut out of the end marker (a gate's 'alive\nGATE_149'); a last line that is no part of it stays
    assert guest_lines("alive\nGATE_149\n[vm2] up\n", "GATE_149_END:0") == "alive"
    assert guest_lines("alive\nGATE_14\n[vm2] up\n", "GATE_149_END:0") == "alive"
    assert guest_lines("alive\n[vm2] up\n", "GATE_149_END:0") == "alive"
    assert guest_lines("alive\nGATE_148\n[vm2] up\n", "GATE_149_END:0") == "alive\nGATE_148"
    assert guest_lines("alive\nGATE_149\n[vm2] up\nx\n", "GATE_149_END:0") == "alive\nGATE_149\nx"
    assert guest_lines("alive\nGATE_149\n[vm2] up\n") == "alive\nGATE_149"
    assert guest_lines("x\n149\n[hv] a\n", "GATE_149_END:0") == "x\n149"
    # The fallbacks: each disabled set's expected layers, its "VMX on:" line
    # exact, its IPI lines and exit codes.
    for off, layers in (((), LAYERS), (("posted-intr",), LAYERS[:3]), (("apicv-vid",), LAYERS[:2]),
                        (("apicv-register",), LAYERS[:1]), (("posted-intr", "apicv-register"), LAYERS[:1]),
                        (("flexpriority",), ()), (("apicv-vid", "flexpriority"), ())):
        assert apicv_layers(off) == layers, (off, layers)
        tpr = "TPR shadow" if layers else "CR8 exits"
        line = f"x86: VMX on: EPT, unrestricted guest, {tpr}, VPID" + "".join(", " + a for a in layers[1:]) + "\n"
        assert apicv_on("VMX", line, layers) and apicv_on("VMX", line.replace("VPID", "no VPID"), layers)
        assert (layers == LAYERS) == apicv_on("VMX", line), off
        assert not apicv_on("VMX", line.replace("\n", ", foo\n"), layers), off      # one extra
        assert all(not apicv_on("VMX", line.replace(", " + a, ""), layers) for a in layers[1:]), off   # one missing
        assert layers == LAYERS or not apicv_on("VMX", line.replace("\n", ", " + LAYERS[len(layers)] + "\n"), layers)
        other = line.replace(tpr, "CR8 exits" if layers else "TPR shadow")      # the TPR item swapped
        assert not apicv_on("VMX", other, layers) and not apicv_on("VMX", line.replace(f", {tpr}", ""), layers)
        assert (ipi_counts("VMX", vx, APICV[2] in layers) is not None) == (APICV[2] in layers), off
    assert apicv_on("VMX", on.replace("VPID", "no VPID")) and not apicv_on("VMX", on.replace("TPR shadow", "CR8 exits"))
    assert not apicv_on("VMX", "x86: VMX on: EPT, unrestricted guest\n", ())
    plain = "[hv] VMX: pCPU0 kicks 9 ticks 100\n[hv] VMX: pCPU1 kicks 2 ticks 90\n"
    assert ipi_counts("VMX", plain, False) == {0: (9, 100, 0, 0), 1: (2, 90, 0, 0)}
    assert ipi_counts("VMX", plain) is None and ipi_counts("VMX", plain + vx, False) is None
    assert ipi_counts("VMX", vx.replace("host 1", "host 5"), False) is None   # posted fields, PI off
    assert ipi_counts("SVM", "[hv] SVM: pCPU0 kicks 4 ticks 7\n", False) == {0: (4, 7, 0, 0)}
    assert vid_exits_ok("VMX", {1, 7, 56}, LAYERS[:2]) and vid_exits_ok("VMX", {1, 7, 45, 56}, LAYERS[:2])
    assert not vid_exits_ok("VMX", {1, 7, 45}, LAYERS[:2]) and not vid_exits_ok("VMX", {1, 7}, LAYERS[:3])
    assert vid_exits_ok("VMX", {1, 7, 48}, LAYERS[:1]) and vid_exits_ok("VMX", {1, 7, 28, 48}, ())
    assert vid_exits_ok("VMX", {1, 12, 45, 56}, LAYERS[:3])
    # qemu_argv reads the images' paths: give it some, restored on return.
    with mock.patch.dict(os.environ, {k: os.environ.get(k, "x") for k in ("X86_LINUX_IMAGE", "X86_LINUX_INITRD", "X86_HV_ELF")}):
        for off, cpu in (((), "host,-hypervisor"), (("apicv-vid", "posted-intr"), "host,-hypervisor,-vmx-apicv-vid,-vmx-posted-intr")):
            argv = qemu_argv(vmx=True, off=off)
            assert argv[argv.index("-cpu") + 1] == cpu, argv
    init = "[hv] VMX: VM1 INIT vCPU1: waiting for SIPI\n"
    sipi = "[hv] VMX: VM1 SIPI vCPU1 at 0x9a000\n"
    assert hotplug_ok("VMX", 1, "x\n" + init + "[vm1] y\n" + sipi) and hotplug_ok("VMX", 1, "ab" + init + sipi)
    assert not hotplug_ok("VMX", 1, sipi) and not hotplug_ok("VMX", 1, init)          # one half
    assert not hotplug_ok("VMX", 1, sipi + init) and not hotplug_ok("VMX", 1, init + init + sipi)
    assert not hotplug_ok("VMX", 1, init + sipi + sipi) and not hotplug_ok("SVM", 1, init + sipi)
    assert not hotplug_ok("VMX", 0, init + sipi) and not hotplug_ok("VMX", 1, "")
    assert not hotplug_ok("VMX", 1, init + sipi, 2) and \
        hotplug_ok("VMX", 2, init.replace("1", "2") + sipi.replace("1", "2"), 2)
    idle = "[   20.1] NMI backtrace for cpu 1 skipped: idling at pv_native_safe_halt+0xf/0x20\n"
    assert nmi_idle("x\n" + idle, 1) and nmi_idle(idle.split("] ", 1)[1], 1)
    assert not nmi_idle(idle, 0) and not nmi_idle(idle.replace(" skipped: idling", ""), 1)
    assert not nmi_idle("", 1)
    dump = ("[  18.9] NMI backtrace for cpu 1\n[  18.9] CPU: 1 UID: 0 PID: 0 Comm: swapper/1\n"
            "[  18.9] Call Trace:\n[  18.9]  default_idle+0x9/0x10\n[  18.9]  do_idle+0x21f/0x250\n")
    sysrq = ("[  18.9] NMI backtrace for cpu 0\n[  18.9]  default_idle_call+0x32/0xf0\n"
             "[  18.9]  __handle_sysrq+0xd2/0x190\n[  18.9] Sending NMI from CPU 0 to CPUs 1:\n")
    assert nmi_idle(sysrq + dump, 1) and not nmi_idle(sysrq + dump, 0)
    # no dump for CPU1 (its NMI dropped), or one outside the idle loop
    assert not nmi_idle(sysrq, 1) and not nmi_idle(dump.replace("default_idle+", "pnmi_spin+"), 1)
    assert not nmi_idle(dump.replace("cpu 1\n", "cpu 1 \n"), 1)
    # between HLTs: the idle task's RIP in the idle loop (a gate's dump), not halted
    loop = ("[   25.797499] NMI backtrace for cpu 1\n"
            "[   25.797564] CPU: 1 UID: 0 PID: 0 Comm: swapper/1 Tainted: G           O       6.12.103 #2\n"
            "[   25.797605] RIP: 0010:do_idle+0xad/0x250\n"
            "[   25.797659] RSP: 0018:ffffc900000a3ef8 EFLAGS: 00010046\n"
            "[   25.797897] Call Trace:\n[   25.798001]  <TASK>\n"
            "[   25.798019]  cpu_startup_entry+0x24/0x30\n[   25.798041]  start_secondary+0xf7/0x100\n"
            "[   25.798111]  </TASK>\n")
    assert not nmi_idle(sysrq + loop, 1) and not nmi_idle(sysrq + loop.replace("do_idle+", "cpuidle_idle_call+"), 1)
    # switching to the idle task, a timer interrupt on top (a gate's dump;
    # its Code: and register lines dropped)
    switch = ("[   24.308964] NMI backtrace for cpu 1\n"
              "[   24.309074] CPU: 1 UID: 0 PID: 0 Comm: swapper/1 Tainted: G           O       6.12.103 #2\n"
              "[   24.309100] Tainted: [O]=OOT_MODULE\n"
              "[   24.309131] RIP: 0010:native_apic_mem_eoi+0xd/0x20\n"
              "[   24.309458] Call Trace:\n[   24.309655]  <IRQ>\n"
              "[   24.309664]  __sysvec_apic_timer_interrupt+0x1b/0x120\n"
              "[   24.309698]  sysvec_apic_timer_interrupt+0x66/0x80\n"
              "[   24.309826]  </IRQ>\n[   24.309833]  <TASK>\n"
              "[   24.309840]  asm_sysvec_apic_timer_interrupt+0x1a/0x20\n"
              "[   24.309858] RIP: 0010:finish_task_switch.isra.0+0x8b/0x270\n"
              "[   24.309976]  ? finish_task_switch.isra.0+0x85/0x270\n"
              "[   24.310011]  __schedule+0x400/0x8e0\n[   24.310038]  schedule_idle+0x1e/0x40\n"
              "[   24.310052]  cpu_startup_entry+0x24/0x30\n[   24.310067]  start_secondary+0xf7/0x100\n"
              "[   24.310084]  common_startup_64+0x12c/0x138\n[   24.310158]  </TASK>\n")
    stuck = dump.replace("default_idle+", "pnmi_spin+")
    assert not nmi_idle(sysrq + switch, 1) and not nmi_idle(dump.replace("  default_idle+", "  ? default_idle+"), 1)
    # halted, but an interrupt above it had woken it: not halted when asked
    woken = dump.replace("Call Trace:\n", "Call Trace:\n[  18.9]  <IRQ>\n"
                         "[  18.9]  __sysvec_apic_timer_interrupt+0x1b/0x120\n[  18.9]  </IRQ>\n"
                         "[  18.9]  <TASK>\n[  18.9]  asm_sysvec_apic_timer_interrupt+0x1a/0x20\n")
    assert not nmi_idle(sysrq + woken, 1) and nmi_idle(sysrq + dump + "[  19.0]  <IRQ>\n", 1)
    # asked again: halted once is enough, never halted in 3 asks fails
    assert nmi_halted([sysrq + switch, sysrq + dump], 1) and nmi_halted([sysrq + loop, sysrq + switch, idle], 1)
    assert not nmi_halted([sysrq + stuck] * 3, 1) and not nmi_halted([], 1) and not nmi_halted([sysrq + dump], 0)
    asks = iter([sysrq + switch, sysrq + dump, sysrq + stuck])
    assert nmi_ask(lambda: next(asks), 1) == [sysrq + switch, sysrq + dump]       # stops once halted
    asks = iter([sysrq + stuck, sysrq + woken, sysrq + loop, sysrq + dump])
    assert len(nmi_ask(lambda: next(asks), 1)) == NMI_TRIES and next(asks) == sysrq + dump   # a 4th not asked
    row = "  25:          3          4   IO-APIC   17-fasteoi   virtio0, virtio4\n"
    assert shared_line(row) == 7 and shared_line("x\n" + row + "y\n") == 7
    assert shared_line(row.replace("virtio0, virtio4", "virtio4, virtio0")) == 7
    assert shared_line(row.replace(", virtio4", "")) is None and shared_line(row, 18) is None
    assert shared_line("  25: 3 4 IO-APIC 17-fasteoi virtio0\n  26: 1 1 IO-APIC 17-fasteoi virtio4\n") is None
    print("x86 parser self-test PASS")


# PCI passthrough (run_x86_dm_test.py): q35, for AMD-Vi (QEMU's pc has none), with an
# edu at 0:6.0 for a real-time VM2. q35 puts RAM past 2.75 GB above 4 GB; the
# board's layout ends below 2.5 GB. pt=off, intremap=on and dma_mask as
# test-x86's.
# MSI-X: and an e1000e at 0:7.0 for its MSI-X vectors (no option ROM).
# A second edu behind a PCIe root port at 0:8.0 (bus 1 by the firmware).
# An igb (SR-IOV, 8 VFs) behind a root port at 0:9.0 (bus 2), the
# hypervisor's own and no VM's: its capability is in the extended space,
# read through the MCFG's ECAM.
PT_MACHINE = ["-M", "q35", "-m", "2560M", "-device", "amd-iommu,pt=off,intremap=on",
              "-device", "edu,addr=6,dma_mask=0xffffffff", "-device", "e1000e,addr=7,romfile=",
              "-device", "pcie-root-port,id=rp8,addr=8,chassis=8",
              "-device", "edu,bus=rp8,dma_mask=0xffffffff",
              "-device", "pcie-root-port,id=rp9,addr=9,chassis=9",
              "-device", "igb,bus=rp9,romfile="]
# intremap=on needs QEMU's I/O APIC in user space under KVM.
VTD = {"q35": "q35,kernel-irqchip=split",
       "amd-iommu,pt=off,intremap=on": "intel-iommu,aw-bits=48,intremap=on"}


# VM2's /init line. A printk can land inside it ("x86 guest up: 4 [ 2.58]
# clocksource: ...", the rest on later lines): match the count only.
GUEST_UP = r"x86 guest up: (\d+)"
# QEMU's monitor, for the registers of a VM that never comes up.
MON = ROOT / "build/x86-qemu-mon.sock"


def monitor(command):
    """One HMP command's output, or why there is none."""
    out = b""
    try:
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(str(MON))
            s.settimeout(2)
            s.sendall(command.encode() + b"\n")
            while chunk := s.recv(65536):
                out += chunk
    except TimeoutError:
        pass                                    # QEMU keeps the connection open
    except OSError as e:
        return f"monitor: {e}\n"
    return re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", out.decode(errors="replace"))


def hv_sched(q, timeout=10):
    """The hv shell's `sched` dump, up to the prompt after it: the shell
    writes the whole dump before it prompts again."""
    q.enter_shell()
    mark = len(q.transcript)
    q.send("sched\n")
    end = time.monotonic() + timeout
    while not (m := re.search(r"^pCPU 0 [\s\S]*?hv> ", q.transcript[mark:], re.M)):
        if time.monotonic() >= end:
            raise TimeoutError(f"no sched dump; tail={q.transcript[mark:][-300:]!r}")
        q.read(0.2)
    return m.group(0)


def hang_dump(q, samples=2, gap=3):
    """For a VM that never comes up: `sched` and every LAPIC, `samples`
    times `gap` s apart (what moves between them tells a lost wake from a
    lost tick). Best effort: the caller's own failure is the gate's."""
    for k in range(samples):
        if k:
            time.sleep(gap)
        try:
            text = hv_sched(q)
        except Exception as e:                  # anything: never hide the caller's error
            text = f"no dump: {e!r}\n"
        try:                                    # the LAPICs even when sched did not answer
            lapics = "".join(f"[gate] info lapic {c}\n" + monitor(f"info lapic {c}") for c in range(4))
        except Exception as e:
            lapics = f"[gate] info lapic: no dump: {e!r}\n"
        q.log.write(f"\n[gate] hv sched, sample {k}\n{text}\n" + lapics)
        q.log.flush()


def guest_up(q, cpus, timeout=120, prefix=r"\[vm2\] ", mark=None):
    """VM2's /init line with `cpus` CPUs, already in the transcript past
    `mark` or waited for; on a timeout every CPU's registers, then
    hang_dump(), go in the log, and the timeout is raised."""
    m = re.search(prefix + GUEST_UP, q.transcript[mark:]) if mark is not None else None
    try:
        m = m or q.wait(prefix + GUEST_UP, timeout)
    except TimeoutError:
        q.log.write("\n[gate] VM2 not up: " + monitor("info registers -a"))
        q.log.flush()
        hang_dump(q)
        raise
    assert m.group(1) == str(cpus), m.group(0)
    return m


def qemu_argv(pt=False, vmx=False, off=()):
    cpu = ["-accel", "kvm", "-cpu", "host,-hypervisor" + "".join(f",-vmx-{o}" for o in off)] if vmx else \
        ["-accel", "tcg", "-cpu", "qemu64,+svm,+npt,-hypervisor,+xsave"]
    # VMX's IOMMU is VT-d (test-x86's vmx-pt options).
    pt_machine = [VTD.get(a, a) for a in PT_MACHINE] if vmx else PT_MACHINE
    argv = ["qemu-system-x86_64"] + cpu + [
            "-smp", "4", "-nodefaults", "-no-reboot", "-display", "none",
            "-serial", "stdio", "-monitor", f"unix:{MON},server=on,wait=off"] + \
        (pt_machine if pt else ["-m", "3G"])
    for vm, (bz, rd) in STAGE.items():
        for f, addr in ((os.environ["X86_LINUX_IMAGE"], bz), (os.environ["X86_LINUX_INITRD"], rd)):
            argv += ["-device", f"loader,file={f},addr={addr:#x},force-raw=on"]
    return argv + ["-kernel", os.environ["X86_HV_ELF"]]


def topology(q, vm1):
    """vm_list: VM0 and VM1 on pCPU0-1, post-launched VM2 on 2-3 (arm64's 2x2-on-2)."""
    q.enter_shell()
    q.send("vm_list\n")
    q.wait(r"^\s*0\s+0-1\s+on(?:\s+\*)?\n")
    q.wait(r"^\s*1\s+0-1\s+" + vm1 + r"(?:\s+\*)?\n")
    q.wait(r"^\s*2\s+2-3\s+halted(?:\s+\*)?\n")
    q.wait(r"hv> ")


# A hypervisor line: "[hv] ...", a VM without focus ("[vmN] ..."), or the
# launch printk, which has no "[hv] " prefix.
HV_LINE = r"(?:\[(?:hv|vm\d+)\] |(?:SVM|VMX): launching VMID=)"


def guest_lines(out, end=""):
    """A reply without hypervisor lines. One can land between the reply's
    lines, also in the middle of one: the hypervisor then ends the cut
    part, puts its own line and writes the cut part out again (print.c);
    the part is dropped here. Cut out of `end`, the line that ends the
    reply (not in it), the part is the reply's last before them."""
    out = re.sub(rf"^(.+)\n((?:{HV_LINE}.*\n)+)(?=\1)", r"\2", out, flags=re.M)
    out = re.sub(rf"^(.+)\n((?:{HV_LINE}.*\n)+)\Z", lambda m: m[2] if end.startswith(m[1]) else m[0], out,
                 flags=re.M)
    return "\n".join(l for l in out.splitlines() if not re.match(HV_LINE, l))


def cmd(q, command, timeout=20):
    out = q.command(command, timeout)
    return guest_lines(out, f"GATE_{q.seq}_END:0")      # Qemu.command's end marker


def shared_line(ints, gsi=17, devs=("virtio0", "virtio4")):
    """/proc/interrupts' count for the line two devices share, or None
    without that row (Linux names both handlers on it, in the order they
    were requested)."""
    a, b = devs
    row = re.search(rf"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+{gsi}-fasteoi\s+({a}, {b}|{b}, {a})$",
                    ints, re.M)
    return None if row is None else int(row.group(1)) + int(row.group(2))


def dm_launch(q, name, command):
    """Start the DM in the background and see VM2 launched: its printk can
    come before the command's end marker, inside the reply cmd() takes."""
    mark = len(q.transcript)
    cmd(q, command)
    launch = rf"{name}: launching VMID=3 entry=0x1000000\n"
    if not re.search(launch, q.transcript[mark:]):
        q.wait(launch, 30)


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
    # a kernel-mode VMMCALL; only the Service VM may query VM2.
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
    # 494 gate rounds counted 45 or more, one 44, its cause not known: one
    # of three rounds with IPI_MIN is enough, the time bound holds in each.
    for rnd in (1, 2, 3):
        out = cmd(q, "busybox grep RES /proc/interrupts; t0=$(busybox date +%s); i=0; "
                     f"while [ $i -lt {IPI_RUNS} ]; do busybox taskset -c 1 busybox true; i=$((i+1)); done; "
                     "t1=$(busybox date +%s); busybox grep RES /proc/interrupts; echo secs=$((t1-t0))",
                  timeout=IPI_SECS + 30)
        before, after = res_counts(out)
        secs = int(re.search(r"^secs=(\d+)$", out, re.M).group(1))
        print(f"VM{vm}: /init at {up:.1f} s; CPU1 RES {before[1]} -> {after[1]} "
              f"in {secs} s (round {rnd}); hcver {hcv.group(2)} query(vm2) rc={hcv.group(3)}", flush=True)
        assert secs <= IPI_SECS, (before, after, secs)
        if after[1] - before[1] >= IPI_MIN:
            break
    assert after[1] - before[1] >= IPI_MIN, (before, after, secs)
    return hcv.group(2)


def hotplug_ok(name, vm, log, cpu=1):
    """One round of CPU `cpu`'s offline and online in VM `vm`'s part of
    the log: one INIT line (the hypervisor parked the running vCPU), then
    one SIPI line (it started again). No ^: a hypervisor line can land
    inside a guest's."""
    init = [m.start() for m in re.finditer(rf"\[hv\] {name}: VM{vm} INIT vCPU{cpu}: waiting for SIPI\n", log)]
    sipi = [m.start() for m in re.finditer(rf"\[hv\] {name}: VM{vm} SIPI vCPU{cpu} at 0x[0-9a-f]+\n", log)]
    return len(init) == 1 and len(sipi) == 1 and init[0] < sipi[0]


def cpu_hotplug(q, name, vm, rounds=2, cpu=1, masks=("0", "0-1")):
    """VM `vm`'s CPU `cpu` offline -- Linux's play_dead: HLT with
    interrupts off, so its vCPU stays on -- and online again (INIT, SIPI),
    `rounds` times; the online mask reads masks[0], then masks[1]. After
    each, a task pinned to the CPU runs there."""
    q.focus(vm)
    prompt(q)
    online = f"/sys/devices/system/cpu/cpu{cpu}/online"
    for r in range(rounds):
        mark = len(q.transcript)
        down = cmd(q, f"echo 0 > {online}; cat /sys/devices/system/cpu/online", 30).strip()
        # Linux waits 10 s for the AP ("CPU1 failed to report alive state"), then EIO.
        up = cmd(q, f"echo 1 > {online}; cat /sys/devices/system/cpu/online", 60).strip()
        assert (down, up) == masks, (r, down, up)
        assert hotplug_ok(name, vm, q.transcript[mark:], cpu), q.transcript[mark:]
        on = cmd(q, f"busybox taskset -c {cpu} busybox awk '{{print $39}}' /proc/self/stat").strip()
        assert on == str(cpu), (r, on)
    print(f"VM{vm}: CPU{cpu} offline and online x{rounds} (INIT parks vCPU{cpu}, SIPI starts it), "
          f"a task on CPU{cpu} after each", flush=True)


def nmi_idle(log, cpu):
    """sysrq l's dmesg with `cpu` halted: its NMI came and found it in HLT
    (an NMI wakes a HLT whatever IF is). This kernel's idle HLT is not in
    __cpuidle text, so no "skipped: idling" line: the dump stops in the
    idle routine at its HLT instead, default_idle a frame of it (not a
    "?" one) and no <IRQ> section above it (an interrupt had woken it).
    Caught between HLTs it is not halted: see nmi_halted."""
    m = re.search(rf"^(\[[^]]*\] )?NMI backtrace for cpu {cpu}( skipped: idling at |\n)", log, re.M)
    if m is None:
        return False
    dump = log[m.end():].split("NMI backtrace for cpu", 1)[0]
    idle = re.search(r"^(\[[^]]*\] )? default_idle\+", dump, re.M)
    return m.group(2) != "\n" or idle is not None and "<IRQ>" not in dump[:idle.start()]


NMI_TRIES = 3


def nmi_halted(tries, cpu):
    """`cpu` halted in at least one of the sysrq l logs `tries`."""
    return any(nmi_idle(t, cpu) for t in tries)


def nmi_ask(ask, cpu):
    """The logs of `ask()` (one sysrq l each) until one shows `cpu` halted,
    at most NMI_TRIES: an idle CPU sits in HLT nearly all the time, so one
    caught on its way between HLTs (a timer interrupt, a switch to the
    idle task) is asked again, and one never seen halted is not idle."""
    tries = []
    while len(tries) < NMI_TRIES and not nmi_halted(tries, cpu):
        tries.append(ask())
    return tries


def nmi_backtraces(q, vm):
    """sysrq l's NMI IPIs in VM `vm`: CPU1 idle, then CPU0 inside
    pnmi_test's 2 s spin with interrupts off (an IPI handler) while CPU1
    asks for every CPU's backtrace. Only an NMI reaches either."""
    q.focus(vm)
    prompt(q)
    mark = len(q.transcript)
    # from CPU0, so CPU1 is the one asked (and halted); x86 waits 10 s for
    # a CPU that does not answer
    tries = nmi_ask(lambda: cmd(q, "busybox dmesg -c > /dev/null; busybox taskset -c 0 sh -c "
                                   "'echo l > /proc/sysrq-trigger'; busybox dmesg", 40), 1)
    assert nmi_halted(tries, 1), tries
    # From CPU1, so CPU0 spins: mdelay counts the spinning CPU's own
    # loops_per_jiffy, which CPU1 recalibrated when cpu_hotplug brought it
    # back (once on SVM, 2 s took 7 ms).
    cmd(q, "busybox taskset -c 1 busybox insmod /lib/pnmi_test.ko; busybox sleep 4; true", 40)
    log = cmd(q, "busybox dmesg | busybox sed -n '/pnmi_test: from/,$p'", 30)
    # a hypervisor printk can land between the dump's lines
    log = "".join(l for l in log.splitlines(True) if not l.startswith("[hv]"))
    cpu, inside = pnmi_backtrace(log)
    assert cpu == 0 and inside, log
    assert not re.search(FAILED, q.transcript[mark:]), q.transcript[mark:]
    print(f"VM{vm}: NMI backtraces: CPU1 halted (ask {len(tries)}); cpu{cpu} inside its masked spin", flush=True)


def wdt_bound(q):
    """the hypervisor's i6300ESB at 00:1e.0 (vwdt.c behind
    vm_x86.c's cfg_port) has Linux's driver and a /dev/watchdog0."""
    out = cmd(q, f"cat {WDT}/vendor {WDT}/device {WDT}/class {WDT}/resource | busybox head -n 4; "
                 f"busybox basename \"$(busybox readlink {WDT}/driver)\"; [ -c /dev/watchdog0 ] && echo dev-ok")
    assert out.split() == ["0x8086", "0x25ab", "0x088000", "0x00000000febff000",
                           "0x00000000febff00f", "0x0000000000040200", "i6300ESB", "timer", "dev-ok"], out


def wdt_expire(q, vm):
    """kicked every second against a 4 s timeout (2 s a stage)
    for 8 s, the VM runs on; with the kicks stopped (SIGKILL: no magic
    close) the hypervisor resets it. Seconds from the kill to the reset."""
    # Run under its own name: killall matches the command name, and a
    # "busybox watchdog" daemon is called busybox.
    cmd(q, "busybox ln -sf busybox /bin/watchdog && watchdog -T 4 -t 1 /dev/watchdog0 && "
           "busybox sleep 8", 30)
    assert f"vwdt: VM{vm} timed out" not in q.transcript and \
        f"hv.vm={vm}" in cmd(q, "cat /proc/cmdline").split()
    t0 = time.monotonic()
    q.send("busybox killall -9 watchdog\n")
    q.wait(rf"\[hv\] vwdt: VM{vm} timed out twice - reset\n", 30)     # may follow the prompt
    took = time.monotonic() - t0
    assert 1.0 <= took <= 10.0, took
    return took


def upcall_count(row):
    """The hsm-upcall row of /proc/interrupts (2 CPUs): its total count."""
    assert re.fullmatch(r"\d+:\s+\d+\s+\d+\s+IO-APIC\s+23-edge\s+hsm-upcall", row), row
    return sum(int(n) for n in row.split()[1:3])


def upcall_line(q):
    """VM0's hsm-upcall row: (total count, the row)."""
    row = cmd(q, "busybox grep hsm-upcall /proc/interrupts").strip()
    return upcall_count(row), row


def hsm_checks(q):
    """The Service VM's HSM; its upcall count."""
    # the Service VM's HSM loads (HC_VERSION's major
    # matches), finds its upcall line in the DSDT (the event fd needs
    # it) and queries through VMMCALL.
    q.focus(0)
    cmd(q, "busybox insmod /lib/hsm.ko")
    assert re.search(r"^hsm ", cmd(q, "cat /proc/modules"), re.M), "hsm not loaded"
    # Trace and log on x86: the HSM registered a trace and a log buffer on
    # each of the hypervisor's pCPUs (VM0 has two vCPUs; it probes).
    bufs = cmd(q, f"busybox dmesg | busybox grep -c 'hsm: trace/log buffers on {PCPUS} pCPUs'; "
                  "busybox ls /dev | busybox grep -E '^acrn_(trace|hvlog)_' | busybox sort").split()
    assert bufs == ["1"] + [f"acrn_hvlog_{c}" for c in range(PCPUS)] + \
        [f"acrn_trace_{c}" for c in range(PCPUS)], bufs
    ev = cmd(q, "/hsm_test 0 evfd").strip()
    assert ev == "HSM: vm0 evfd range -22 none -22 set 0 again -16 other -1 drop 0", ev
    # On x86, as on arm64: the ioeventfd / irqfd refusals on VM 3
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
    print("ioeventfd: " + "; ".join(l[len("HSM: vm0 "):] for l in iofd) +
          "; the close dropped 7 ioeventfds and the irqfd", flush=True)
    # the HSM's default checks (as on arm64) end by starting
    # the io_req consumer on VM1's io_req page, which the Service VM
    # now reaches at BOARD_IO_REQ_IPA; VM1 is static, so none of its
    # ports is forwarded (only a DM-launched VM's are).
    out = cmd(q, "/hsm_test 0").strip()
    assert out == (f"HSM: vm0 version {ABI}\nHSM: vm0 query self ok\n"
                   "HSM: vm0 query peer ok\nHSM: vm0 pause/resume ok\n"
                   "HSM: vm0 negative ok\nHSM: vm0 io_req start"), out
    assert cmd(q, "/hsm_test 0 stop").strip() == "HSM: vm0 io_req handled 0"
    return upcall_line(q)[0]


def run(log, vmx=False, off=()):
    name = "VMX" if vmx else "SVM"
    on = apicv_layers(off)
    q = Qemu(log, qemu_argv(vmx=vmx, off=off), dict(os.environ))
    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 30)
        # pc: no MCFG, so no extended configuration space
        assert "x86: PCI ECAM: none (no MCFG)" in q.transcript, "no ECAM line"
        # the image, the trampoline, VM0's and VM1's RAM and VM1's boot copy
        assert re.search(r"^x86: memory map: \d+ entries, all 5 fixed ranges are RAM$", q.transcript, re.M), \
            "no memory map check"
        assert apicv_on(name, q.transcript, on), f"VMX on: not exactly {on}"
        topology(q, "on")
        ver = check_vm(q, 0)
        check_vm(q, 1, ver)              # the same ABI version word in both
        # VM1's own MCFG (its ECAM window, e820-reserved): Linux takes it
        ecam = cmd(q, "busybox dmesg | busybox grep ECAM")
        assert "ECAM [mem 0xbff00000-0xbfffffff] reserved as E820 entry" in ecam, ecam
        for vm in (0, 1):
            # No ^: a hypervisor line can land inside a guest's line.
            assert re.search(rf"\[hv\] {name}: VM{vm} SIPI vCPU1 at 0x", q.transcript), vm
        cpu_hotplug(q, name, 1)
        nmi_backtraces(q, 1)
        up0 = hsm_checks(q)
        # the static VM1's watchdog, the hypervisor's PCI
        # function on VM1's own PCI0: the second stage resets VM1 and the
        # hypervisor boots it again, as on its own reboot.
        q.focus(1)
        prompt(q)
        wdt_bound(q)
        took = wdt_expire(q, 1)
        q.wait(r"\[hv\] VM1 rebooted from its boot image \(0\)\n", 30)
        prompt(q)
        cmd(q, "busybox dmesg -n 1")
        assert "hv.vm=1" in cmd(q, "cat /proc/cmdline").split()
        print(f"static VM1: 'i6300ESB timer' bound to 00:1e.0, /dev/watchdog0; kicked 8 s "
              f"against 4 s, no reset; kicks stopped -> hypervisor reset in {took:.1f} s, "
              f"rebooted from its boot image, shell back", flush=True)
        # Linux's reboot writes the FADT's RESET_REG (port 0xCF9): VM1
        # stops, VM0 keeps running. The hypervisor puts VM1's
        # staged images back and reboots it to a shell of its own.
        q.focus(1)
        t0 = time.monotonic()
        q.send("busybox reboot -f\n")
        q.wait(rf"\[hv\] {name}: VM1 reset \(port 0xcf9\) - stopping all vCPUs\n", 30)
        q.wait(r"\[hv\] VM1 rebooted from its boot image \(0\)\n", 30)
        prompt(q)
        cmd(q, "busybox dmesg -n 1")     # as check_vm: no kernel lines in replies
        assert "hv.vm=1" in cmd(q, "cat /proc/cmdline").split()
        bad = cmd(q, f"busybox dmesg | busybox grep -E '{FORBIDDEN}'; true").strip()
        assert bad == "", bad            # the second boot is as clean as the first
        print(f"VM1 reboot -> reloaded by the hypervisor, shell back in "
              f"{time.monotonic() - t0:.1f} s", flush=True)
        topology(q, "on")
        rates = idle_wfx(q, "busybox ")
        shown = ", ".join(f"VM{k[0]} vCPU{k[1]} {r:.0f}" for k, r in sorted(rates.items())) if rates else rates
        assert rates is not None and all(r < IDLE_WFX_MAX for r in rates.values()), \
            f"idle HLT exits per second, not all below {IDLE_WFX_MAX}: {shown}"
        print(f"VM0 and VM1 idle on pCPUs 0-1 after 4 s busy on both: HLT exits per second {shown}",
              flush=True)
        q.focus(0)
        assert "hv.vm=0" in cmd(q, "cat /proc/cmdline").split()
        # VM1's reset posted a lifeline event: an edge on VM0's GSI 23.
        up1, row = upcall_line(q)
        assert up1 > up0, (up0, row)
        print(f"VM0: hsm loaded; upcalls {up0} -> {up1} on VM1's reset", flush=True)
        up2, _ = upcall_line(q)
        # VM0's DM boots Linux in the post-launched VM2 -- the
        # same bzImage and the image's initramfs without /guest, laid out
        # by x86_boot_build in the DM's 128 MB -- at the kernel's 16 MB, and
        # VM2's /init runs on both CPUs (its shell and checks: run_x86_dm_test.py).
        # with a virtio-pci console (slot 1) and a 64-sector
        # disk (slot 2) whose first sector starts HYPRDISK.
        cmd(q, "{ printf HYPRDISK; busybox head -c 32760 /dev/zero; } > /tmp/vda.img")
        # the log collector runs through VM2's life (checked after
        # its power-off). VM2's ivshmem memory is this VM's 1 MiB
        # /dev/shm/hyper-shm, there before the DM opens it, starting HYPERSHM.
        cmd(q, "busybox mkdir -p /tmp/hvlog && "
               "(hyper-trace 0 /tmp/hvlog /dev/acrn_hvlog_* > /tmp/hvlog.err 2>&1 &)")
        shm = cmd(q, "busybox mkdir -p /dev/shm && busybox mount -t tmpfs shm /dev/shm && "
                     f"busybox dd if=/dev/zero of={SHM} bs=4096 count=256 2>/dev/null && "
                     f"printf HYPERSHM | busybox dd of={SHM} conv=notrunc 2>/dev/null && echo shm-ok")
        assert shm.strip() == "shm-ok", shm
        # vCPU affinity, as on arm64 (VM0 and static VM1 on pCPU0-1, VM2's
        # own 2-3): refused before VM_CREATE, past the last pCPU, real-time
        # on one pCPU twice, real-time or not on the Service VM's, and for a
        # static VM.
        aff = cmd(q, "/hsm_test 0 affinity 2 3,2; /hsm_test 0 vmop create 2; "
                     "/hsm_test 0 affinity 2 2,4 2,2rt 1,2rt 0,3 2,3 3,2rt; "
                     "/hsm_test 0 affinity 1 2,3; /hsm_test 0 vmop destroy 2").splitlines()
        aff = [l for l in aff if l.startswith("HSM: ")]
        assert aff == ["HSM: vm0 affinity 3,2=-22", "HSM: vm0 create rc 0",
                       "HSM: vm0 affinity 2,4=-22 2,2rt=-22 1,2rt=-16 0,3=-16 2,3=0:rt0 3,2rt=0:rt1",
                       "HSM: vm0 affinity 2,3=-1", "HSM: vm0 destroy rc 0"], aff
        # The PCI window, as on arm64 with this board's PCI hole (0xc0000000 up to
        # the IOAPIC at 0xfec00000) and VM2's RAM below 128 MB.
        seg = ["map@0xc0000000=-22", "win@0xc0000000+0x3ec00000=0", "map@0xc0000000=0",
               "map@0xc0001000=-16", "map@0xfebff000=-22", "map@0xfebfe000=0",
               "map@0x8000000=-22", "map@0xfec00000=-22", "unmap@0xc0001000=-22",
               "unmap@0xc0000000=0", "map@0xc0001000=0", "map@0xd0000000=0",
               "map@0xe0000000=0", "map@0xf0000000=-16"]
        got = cmd(q, "/hsm_test 0 vmop create 2; /hsm_test 0 memseg 2 " +
                     " ".join(a.split("=")[0] for a in seg) +
                     "; /hsm_test 0 memseg 1 win@0xc0000000+0x1000; /hsm_test 0 vmop destroy 2")
        got = [l for l in got.splitlines() if l.startswith("HSM: ")]
        assert got == ["HSM: vm0 create rc 0", "HSM: vm0 memseg " + " ".join(seg),
                       "HSM: vm0 memseg win@0xc0000000+0x1000=-1", "HSM: vm0 destroy rc 0"], got
        print(f"MAP into created VM2 only inside its declared PCI window: {got[1][16:]}",
              flush=True)
        # VM2 with vCPU0 on pCPU3 and vCPU1 on pCPU2; not real-time: the DM
        # refuses emulated devices to a real-time VM (its launch is below).
        # Its virtio devices on INTx: the rng's level line is VMX's
        # EOI-induced exits' source below.
        dm_launch(q, name, "hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
                           "--vcon --vblk /tmp/vda.img --vrnd --ivshmem hyper-shm,0x100000 "
                           "--cpu_affinity 3,2 --virtio-intx > /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
        guest_up(q, 2)
        assert re.search(r"\[vm2\] .*Linux version", q.transcript), "no kernel log from VM2"
        # VM2's tables (PCI0, _S5, the sleep registers) parse.
        vm2 = "\n".join(re.findall(r"^\[vm2\] .*$", q.transcript, re.M))
        assert not re.search(FORBIDDEN, vm2), "VM2's kernel log"
        assert re.search(r"root bus resource \[mem 0xc0000000-0xfebfffff window\]", vm2), \
            "VM2's PCI0 window"
        # VM2's ports the hypervisor does not claim reach the DM
        # as io_reqs (each an upcall edge on VM0's GSI 23): Linux finds
        # configuration mechanism #1 at CF8 / CFC and the DM's host bridge.
        assert "PCI: Using configuration type 1 for base access" in vm2, "VM2's CF8 probe"
        assert re.search(r"pci 0000:00:00\.0: \[1275:1275\] type 00 class 0x060000", vm2), \
            "VM2's host bridge"
        # the DM's devices at slots 1 and 2, modern virtio-pci
        # (device 0x1040 + ID) whose BAR is forwarded MMIO in the PCI hole,
        # INTA routed by PCI0's _PRT: slot 1 -> GSI 17, slot 2 -> GSI 18.
        assert re.search(r"pci 0000:00:01\.0: \[1af4:1043\] type 00 class 0x078000", vm2), \
            "VM2's virtio console"
        assert re.search(r"pci 0000:00:02\.0: \[1af4:1042\] type 00 class 0x018000", vm2), \
            "VM2's virtio disk"
        assert re.search(r"virtio_blk virtio1: \[vda\] 64 512-byte logical blocks", vm2), \
            "VM2's vda"
        # On x86: virtio-rng at slot 3 (QEMU's class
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
        # wait: reap children before the end marker (run_linux_xvm_test.py).
        hvc = cmd(q, "{ busybox stty raw -echo; (busybox sleep 1; echo hvc-echo-ok > /dev/hvc0) & "
                     "busybox timeout 10 busybox head -n1; wait $!; } < /dev/hvc0").strip()
        assert hvc == "hvc-echo-ok", hvc
        disk = cmd(q, "busybox head -c 8 /dev/vda; echo; printf WRITEOK | "
                      "busybox dd of=/dev/vda bs=512 seek=1 conv=fsync 2>/dev/null; echo rc=$?")
        assert disk.split() == ["HYPRDISK", "rc=0"], disk
        # On x86: VM2's hwrng (built in) is the DM's virtio-rng, fed
        # from the Service VM's /dev/urandom. Two 4 KiB reads: full length,
        # different, and most of the 256 byte values (a fill has one).
        rng = cmd(q, "cat /sys/class/misc/hw_random/rng_current && "
                     "busybox head -c 4096 /dev/hwrng > /tmp/r1 && busybox head -c 4096 /dev/hwrng > /tmp/r2 && "
                     "busybox wc -c < /tmp/r1 && { busybox cmp -s /tmp/r1 /tmp/r2 && echo same || echo differ; } && "
                     "busybox od -An -tx1 -v /tmp/r1 | busybox tr -s ' ' '\\n' | busybox sort -u | "
                     "busybox grep -c .", 30).split()
        assert len(rng) == 4 and re.fullmatch(r"virtio_rng\.\d+", rng[0]) and \
            rng[1:3] == ["4096", "differ"] and int(rng[3]) >= 200, rng
        # where VM2 has the rng's BAR4 -- its doorbells.
        bar4 = cmd(q, f"busybox sed -n 5p {RNG}/resource").split()
        assert len(bar4) == 3 and int(bar4[0], 16) > 0, bar4
        doorbell = int(bar4[0], 16) + VIRTIO_PCI_NOTIFY
        # On x86: ivshmem -- 1af4:1110, class 0500, BAR0 the
        # 256-byte registers, BAR1 the doorbell's 4 KiB MSI-X table and PBA,
        # BAR2 the 1 MiB 64-bit memory -- reached from
        # user space through sysfs; BAR0 is trapped to the DM, BAR2
        # is the shared memory mapped into VM2. resource_peek does one MOV,
        # a form the MMIO decoder emulates.
        dev = IVSHMEM
        ids = cmd(q, f"echo 1 > {dev}/enable && cat {dev}/vendor {dev}/device {dev}/class && "
                     f"busybox head -3 {dev}/resource").split()
        bars = [int(v, 16) for v in ids[3:]]
        assert ids[:3] == ["0x1af4", "0x1110", "0x050000"] and bars[1] - bars[0] + 1 == 0x100 and \
            bars[4] - bars[3] + 1 == 0x1000 and bars[7] - bars[6] + 1 == 0x100000 and \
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
        # BAR2 does not trap -- 64 reads add (almost) nothing to the
        # hsm-upcall count, 64 of the trapped BAR0 at least 48.
        loop = "i=0; while [ $i -lt 64 ]; do {} > /dev/null; i=$((i+1)); done; echo loop-ok"
        u0, _ = upcall_line(q)
        q.focus(2)
        assert cmd(q, loop.format(f"{r2} 4 0x80000")).split()[-1] == "loop-ok"
        q.focus(0)
        u1, _ = upcall_line(q)
        q.focus(2)
        assert cmd(q, loop.format(f"/resource_peek {dev}/resource0 4 0")).split()[-1] == "loop-ok"
        q.focus(0)
        u2, _ = upcall_line(q)
        assert u1 - u0 < 16 and u2 - u1 >= 48, (u0, u1, u2)
        # The guest moves BAR2 behind its kernel's back (one 4-byte write of
        # the low dword; the DM ignores a BAR's bytes): its old place, where
        # sysfs still maps it, is gone -- all ones, a DM miss. Then back.
        q.focus(2)

        def bar2_to(addr):
            b = "".join(f"\\{(addr >> (8 * i)) & 0xFF:03o}" for i in range(4))
            cmd(q, f"printf '{b}' | busybox dd of={dev}/config bs=4 seek=6 count=1 "
                   "conv=notrunc 2>/dev/null")

        # The new place is in VM2's PCI window (PCI0's _CRS, checked above:
        # 0xc0000000-0xfebfffff) and clear of every other BAR. VM2 reaches
        # it through /dev/mem (busybox devmem; STRICT_DEVMEM lets a page no
        # driver claims and that is not RAM through): the shared memory both
        # ways, the Service VM reading the write. Back, sysfs sees it too.
        new2 = 0xf0000000
        res = cmd(q, "busybox cat /sys/bus/pci/devices/*/resource").split()
        spans = [(int(lo, 16), int(hi, 16)) for lo, hi, _ in zip(res[::3], res[1::3], res[2::3])
                 if int(lo, 16) != 0]
        assert 0xc0000000 <= new2 and new2 + 0x100000 - 1 <= 0xfebfffff and \
            not [sp for sp in spans if sp != (bars[6], bars[7]) and sp[0] <= new2 + 0xfffff and
                 sp[1] >= new2], spans
        bar2_to(new2)
        gone = cmd(q, f"{r2} 4 0").split()
        at = cmd(q, f"busybox devmem {new2:#x} 32 && busybox devmem {new2 + 0x200:#x} 32 0x600df00d").split()
        q.focus(0)
        took = cmd(q, f"busybox od -An -tx4 -j512 -N4 {SHM}").split()
        q.focus(2)
        bar2_to(bars[6])
        back = cmd(q, f"{r2} 4 0 && {r2} 4 0x200").split()
        assert (gone, [int(v, 16) for v in at], took, back) == \
            (["0xffffffff"], [0x45505948], ["600df00d"], ["0x45505948", "0x600df00d"]), \
            (gone, at, took, back)
        print(f"hsm-upcalls over 64 BAR2 reads +{u1 - u0}, over 64 BAR0 reads "
              f"+{u2 - u1}; BAR2 moved 0x{bars[6]:x} -> 0x{new2:x}: its old place read all ones, "
              f"the new one HYPE and took a write the Service VM read; back: HYPE and the write "
              f"again", flush=True)
        # The doorbell's MSI-X vector, as on arm64: ivshmem_msix.ko takes it
        # (a PCI-MSIX row) and counts it. Each doorbell write (BAR0 0x0C,
        # peer 0 vector 0) is an io_req to the DM, which sends the table
        # entry's message (HC_VM_INJECT_MSI) as it stands; the hypervisor's
        # vLAPICs take it as the message says (vlapic_msi).
        r1 = f"/resource_peek {dev}/resource1"
        cmd(q, "busybox insmod /lib/ivshmem_msix.ko")

        def msis():
            row = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+(\S+)\s+0-edge\s+ivshmem-msix$",
                            cmd(q, "busybox grep ivshmem-msix /proc/interrupts; true"), re.M)
            return (int(row[1]) + int(row[2]), row[3]) if row else (None, None)

        def ring(n=1):
            out = cmd(q, f"i=0; while [ $i -lt {n} ]; do /resource_peek {dev}/resource0 4 12 0; "
                         "i=$((i+1)); done; busybox sleep 1; echo ring-ok")
            assert out.split()[-1] == "ring-ok", out

        def tbl(off, val=None):
            """BAR1's dword at `off` (the entry: address, high, data, control;
            the PBA at 0x800), written first when `val` is given."""
            w = "" if val is None else f"{r1} 4 {off} {val:#x} && "
            return int(cmd(q, f"{w}{r1} 4 {off}").split()[-1], 16)

        n0, chip = msis()
        ent = [tbl(o) for o in (0, 4, 8, 12)]
        assert n0 == 0 and chip == "PCI-MSIX-0000:00:04.0" and ent[0] >> 20 == 0xFEE and \
            ent[1] == 0 and ent[2] & 0x700 == 0 and ent[3] == 0, (n0, chip, ent)
        ring(8)
        n1 = msis()[0]
        # Masked (the entry's Vector Control, behind Linux's back), a
        # doorbell waits in the PBA; unmasked, it is sent once.
        tbl(12, 1)
        ring()
        held, pba = msis()[0], tbl(0x800)
        tbl(12, 0)
        n2, pba2 = msis()[0], tbl(0x800)
        assert (n1, held, pba, n2, pba2) == (8, 8, 1, 9, 0), (n1, held, pba, n2, pba2)
        # Negative, the entry rewritten: an address outside 0xFEExxxxx and an
        # SMI delivery mode -- refused by the hypervisor (the DM counts them),
        # then a destination APIC ID no vCPU has (0x40, nobody in physical
        # or flat logical mode) -- sent and taken by none. Restored, it works.
        dest = (ent[0] & ~0xFF000) | 0x40 << 12
        for off, bad in ((0, 0xFED00000), (8, ent[2] | 0x200), (0, dest)):
            tbl(off, bad)
            ring()
            tbl(off, ent[off // 4])
        n3 = msis()[0]
        ring()
        n4 = msis()[0]
        assert (n3, n4) == (9, 10), (n3, n4)
        # rmmod turns MSI-X off: a doorbell is neither sent nor refused.
        # Bound again (the sysfs enable from above dropped first, as on
        # arm64), it works.
        cmd(q, "busybox rmmod ivshmem_msix")
        gone = msis()[0]
        ring()
        cmd(q, f"echo 0 > {dev}/enable && busybox insmod /lib/ivshmem_msix.ko")
        ring()
        n5 = msis()[0]
        assert gone is None and n5 == 1, (gone, n5)
        msix_sent, msix_refused = 8 + 1 + 1 + 1 + 1, 2      # the DM's counts, checked at its exit
        print(f"VM2 ivshmem-msix on {chip}, entry 0x{ent[0]:x}/0x{ent[2]:x}: 8 doorbells -> 8 MSIs; "
              f"masked: pending (PBA 0x{pba:x}), unmasked: sent once; address 0xfed00000 and SMI "
              f"mode refused, APIC ID 0x40 taken by none; after rmmod nothing sent; rebound: "
              f"1 doorbell -> 1 MSI", flush=True)
        ints = cmd(q, "busybox grep virtio /proc/interrupts")
        for gsi, dev in ((17, "virtio0"), (18, "virtio1"), (19, "virtio2")):
            # Linux's IRQ number is its own; "17-fasteoi" is the IO-APIC pin.
            row = re.search(rf"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+{gsi}-fasteoi\s+{dev}$",
                            ints, re.M)
            assert row and int(row.group(1)) + int(row.group(2)) > 0, ints
        # A spin on each vCPU keeps its timer going through the window below
        # (the power-off ends them).
        cmd(q, "for c in 1 2; do (busybox taskset $c sh -c 'while :; do :; done' &); done")
        # On VMX nothing else in the window is sure to give an EOI-induced
        # exit (0x2d) or an APIC write (0x38): VM2's hwrng (virtio2, level
        # IO-APIC 19-fasteoi) read on vCPU 1 with its line on vCPU 0. Each
        # completion is a level EOI the EOI-exit bitmap exits on, and wakes
        # the reader on the other vCPU through an IPI, an ICR write. It runs
        # for the trace window only, so the counters below stay comparable.
        rng_irq = fasteoi_irq(ints, 19, "virtio2")
        assert rng_irq is not None, ints
        cmd(q, f"echo 1 > /proc/irq/{rng_irq}/smp_affinity && (busybox taskset 2 sh -c "
               "'while [ ! -e /tmp/rng.stop ]; do busybox dd if=/dev/hwrng of=/dev/null bs=64 count=64 "
               "2>/dev/null; done; echo rng-load-stopped > /tmp/rng.load' &)")
        # VM1 at its shell can sleep through the window (NO_HZ idle, its
        # CPU0 with no timer queued, HLT blocking its vCPU0 until one): a
        # task waking each second on its CPU0 has vCPU0 picked in it. It
        # ends by itself 20 s on; no later step looks at VM1.
        q.focus(1)
        cmd(q, "(busybox taskset 1 sh -c 'i=0; while [ $i -lt 20 ]; do busybox sleep 1; i=$((i+1)); done' &)")
        q.focus(0)
        up3, row = upcall_line(q)
        assert up3 > up2, (up2, row)
        # On x86: the collector reads every pCPU's trace buffer for
        # 2 s, one reader each, while VM1 and VM2 sit at their shells. The
        # first and last 64 records of each file go through the formatting
        # script's parser (known events, the file's pCPU, timestamps never
        # going back); the whole file's distinct (event, e) pairs hold all three
        # x86 events, the physical-interrupt exit among the exit codes.
        tr = cmd(q, "busybox mkdir -p /tmp/trace && hyper-trace 2 /tmp/trace /dev/acrn_trace_* 2>&1", 60)
        q.focus(2)
        load = cmd(q, ": > /tmp/rng.stop; i=0; while [ ! -e /tmp/rng.load ] && [ $i -lt 10 ]; do "
                      "busybox sleep 1; i=$((i+1)); done; cat /tmp/rng.load")
        assert load == "rng-load-stopped", load
        q.focus(0)
        took = sorted(re.findall(r"^hyper-trace: acrn_trace_(\d+): (\d+) entries, found full \d+ times$",
                                 tr, re.M), key=lambda t: int(t[0]))
        assert [int(c) for c, _ in took] == list(range(PCPUS)) and \
            all(int(n) > 0 for _, n in took), tr
        pairs = set()
        for c in range(PCPUS):
            f = f"/tmp/trace/acrn_trace_{c}"
            size = int(cmd(q, f"busybox wc -c < {f}").split()[-1])
            n = min(size, 2048)
            head = trace_format.parse(od_read(q, f"busybox od -Ad -tx1 -v -N 2048 {f}", n), c)
            tail = trace_format.parse(od_read(q, f"busybox tail -c 2048 {f} | busybox od -Ad -tx1 -v", n), c)
            assert size % 32 == 0 and len(head) == len(tail) == 64 and \
                (size < 4096 or head[-1][0] <= tail[0][0]), (c, size)
            # od -tx8: two lines per record, (tsc, header) then (e, f).
            pairs |= trace_pairs(cmd(q, f"busybox od -An -tx8 -v {f} | busybox awk "
                                        "'NR%2==1{h=$2} NR%2==0{print substr(h,5) \":\" $1}' | busybox sort -u"))
        events = {ev for ev, _ in pairs}
        codes = {e for ev, e in pairs if ev == 0x10}
        assert events == TRACE_EVENTS and exits_ok(name, codes) and \
            all(e < 3 for ev, e in pairs if ev == 0x10012), sorted(pairs)
        assert vid_exits_ok(name, codes, on), sorted(codes)
        # pCPU0 runs VM0's and VM1's vCPU0, both picked there (they halt
        # and wake); pCPUs 2-3 enter only VM2's own vCPU, preempted or not.
        pk = {c: sched_picks(cmd(q, SCHED_PICKS.format(bb="busybox ", f=f"/tmp/trace/acrn_trace_{c}")))
              for c in (0, 2, 3)}
        assert {(c, e, f & ~SCHED_PREEMPTED) for c, e, f in pk[0]} == {(0, 0, 0), (0, 1, 0)}, pk[0]
        assert {(c, e, f & ~SCHED_PREEMPTED) for c, e, f in pk[3]} <= {(3, 2, 0)} and \
            {(c, e, f & ~SCHED_PREEMPTED) for c, e, f in pk[2]} <= {(2, 2, 1)}, pk
        print("vCPU affinity: control pCPU0 in 2 s: " +
              ", ".join(f"vm{e} vcpu 0x{f:x} x{n}" for (_, e, f), n in sorted(pk[0].items())), flush=True)
        print("HSM trace " + ", ".join(f"pCPU{c} {n}" for c, n in took) +
              f" entries in 2 s; first/last 64 per pCPU well-formed, monotonic; events "
              f"{' '.join(hex(e) for e in sorted(events))}, exit codes "
              f"{' '.join(hex(e) for e in sorted(codes))}", flush=True)
        # Its power-off writes SLP_TYP 5 to SLEEP_CONTROL_REG: the hypervisor
        # stops it, the DM sees GUEST_OFF, destroys it and exits 0 -- the
        # shell that started the DM waits for it.
        q.focus(2)
        prompt(q)
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        ipis = ipi_counts(name, q.transcript, APICV[2] in on)
        assert ipis, "no IPI counters" + (", no notification sent or most taken in the host"
                                          if name == "VMX" and APICV[2] in on else "")
        posted = name != "VMX" or APICV[2] in on      # VMX without PI: no posted columns
        print(f"IPIs per pCPU ({'kicks, ticks, posted sent, host' if posted else 'kicks, ticks'}): " +
              ", ".join(f"pCPU{c} {v if posted else v[:2]}" for c, v in sorted(ipis.items())), flush=True)
        q.focus(0)
        dm = cmd(q, "p=$(cat /tmp/dm2.pid); wait $p; echo rc=$?; cat /tmp/dm2.log", 30)
        assert re.search(r"^dm: vm2 started, kernel \d+ bytes \(\d+ in memory\), "
                         r"ramdisk \d+ bytes$", dm, re.M), dm
        assert "dm: vm2 powered off" in dm and "dm: vm2 destroyed" in dm, dm
        assert dm.startswith("rc=0\n"), dm
        assert re.findall(r"^dm: vm2 affinity .*$", dm, re.M) == ["dm: vm2 affinity 3,2"], dm
        # On x86: VM2's power-off message reached a log buffer with
        # ACRN's prefix, and every reader stopped cleanly on SIGTERM.
        err = cmd(q, "busybox killall -TERM hyper-trace; while busybox pidof hyper-trace > /dev/null; "
                     "do busybox sleep 1; done; cat /tmp/hvlog.err")
        logs = re.findall(r"^hyper-trace: acrn_hvlog_(\d+): (\d+) entries, found full \d+ times$",
                          err, re.M)
        assert sorted(int(c) for c, _ in logs) == list(range(PCPUS)), err
        off = re.search(r"^\[(\d+)us\]\[cpu=(\d+)\]\[sev=5\]\[seq=(\d+)\]:"
                        rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs$",
                        cmd(q, "busybox grep -h 'VM2 power-off' /tmp/hvlog/acrn_hvlog_*"), re.M)
        assert off is not None and int(off.group(2)) in (2, 3), err    # VM2's pCPUs
        print(f"HSM log {off.group(0)}", flush=True)
        # at least the two reads. No BAR2 access reached the
        # DM; it followed every decode change and BAR2 is mapped at the end;
        # the DM saw BAR2 where VM2's sysfs has it.
        rnd = re.search(r"^dm: vm2 rng bytes (\d+) refused 0$", dm, re.M)
        assert rnd and int(rnd.group(1)) >= 2 * 4096, dm
        shm = re.search(rf"^dm: vm2 ivshmem maps (\d+) unmaps (\d+) trapped 0 "
                        rf"msix sent {msix_sent} refused {msix_refused}$", dm, re.M)
        assert shm and int(shm.group(1)) == int(shm.group(2)) + 1 and int(shm.group(2)) >= 2, dm
        assert f"dm: vm2 unhandled read 0x{bars[6]:x} size 4" in dm, dm
        moved = re.findall(r"^dm: ivshmem-pci-4 BAR2 at .*$", dm, re.M)
        assert moved and moved[-1] == f"dm: ivshmem-pci-4 BAR2 at 0x{bars[6]:x}", (moved, bars)
        print(f"VM2 hwrng {rng[0]} (virtio-pci 00:03.0, GSI 19), two 4 KiB reads "
              f"differ, {rng[3]} distinct byte values; {rnd.group(0)[4:]}", flush=True)
        print(f"VM2 ivshmem 00:04.0 1af4:1110 class 0500, BAR0 256 B, BAR1 MSI-X, BAR2 1 MiB "
              f"64-bit at 0x{bars[6]:x}; registers 0/0/0, doorbell all ones; read HYPERSHM "
              f"(4 and 8 bytes) and a live LIVE; its 4- and 8-byte replies read back in {SHM}; "
              f"{shm.group(0)[4:]}", flush=True)
        # The echo went out and came back; the disk saw reads and the write.
        con = re.search(r"^dm: vm2 hvc0 tx (\d+) rx (\d+)$", dm, re.M)
        assert con and int(con.group(1)) >= 12 and con.group(2) == con.group(1), dm
        blk = re.search(r"^dm: vm2 vda reads (\d+) writes (\d+) flushes \d+ errors 0$", dm, re.M)
        assert blk and int(blk.group(1)) > 0 and int(blk.group(2)) > 0, dm
        assert cmd(q, "busybox dd if=/tmp/vda.img bs=1 skip=512 count=7 2>/dev/null; echo").strip() == "WRITEOK"
        # every rng doorbell (2 bytes of queue 0 at BAR4 +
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
        # of it but BAR2's old place, read once while it was moved;
        # the HSM's count also has the doorbells it completed itself.
        io = re.search(r"^dm: vm2 stopped, io_req (\d+) unhandled 1 hsm (\d+)$", dm, re.M)
        assert io and int(io.group(1)) > 0 and int(io.group(2)) == int(io.group(1)) + sig, dm
        print(f"VM2's rng doorbells ({doorbell:#x}) all through the ioeventfd, "
              f"GSI 19 through the LEVEL irqfd -- {kick.group(0)[4:]}; HSM signalled {sig} "
              f"({len(iofds)} registrations), injected {inj[0]}; {io.group(0)[4:]} "
              f"(hsm = io_req + {sig} kernel-handled)", flush=True)
        # The DM's own stop: a second VM2 in the slot, SIGINT while it runs.
        # virtio-input, -i2c and -gpio on x86 ride on it, after a console and
        # an rng: five INTx devices (--virtio-intx) on four lines, so the
        # console (slot 1) and GPIO (slot 5) share GSI 17.
        # The Service VM's sources, as on arm64: a uinput device /vinput
        # creates and drives, the regchip adapter on i2c-0 (chips at 0x50 and
        # 0x51, one register set in each) and gpio-mockup's 8 lines.
        src = cmd(q, "(/vinput src 'hyper vinput' > /tmp/vsrc.log 2>&1 & echo $! > /tmp/vsrc.pid) && "
                     "busybox sleep 1 && cat /tmp/vsrc.log")
        assert len(re.findall(r"^/dev/input/event\d+$", src, re.M)) == 1, src
        evdev0 = re.search(r"^/dev/input/event\d+$", src, re.M).group(0)
        sys0 = cmd(q, INPUT_SYSFS.format(i=f"/sys/class/input/{evdev0[11:]}/device")).splitlines()
        i2c0 = cmd(q, "busybox insmod /lib/i2c_regchip.ko && cat /sys/bus/i2c/devices/i2c-0/name && "
                      "busybox i2cset -y 0 0x50 0x10 0x5a && busybox i2cset -y 0 0x51 0x00 0x33 && "
                      "busybox i2cget -y 0 0x51 0x00").splitlines()
        assert i2c0 == ["hyper i2c regchip", "0x33"], i2c0
        gpio0 = cmd(q, "busybox insmod /lib/gpio-mockup.ko gpio_mockup_ranges=-1,8 && "
                       "busybox mount -t debugfs none /sys/kernel/debug && "
                       f"echo /dev/gpiochip* && busybox ls {MOCK} | busybox wc -l").split()
        assert gpio0 == ["/dev/gpiochip0", "8"], gpio0
        mark = len(q.transcript)
        cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
               f"--vcon --vrnd --vinput {evdev0},hyper-vinput-01 --vi2c 0:50 --vgpio 0:1,3 --virtio-intx "
               "> /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
        # A device the DM cannot place ends it before VM2 starts; VM2 can
        # be up within the wait.
        alive = cmd(q, "busybox sleep 2; kill -0 $(cat /tmp/dm2.pid) && echo alive || cat /tmp/dm2.log")
        assert alive.strip().endswith("alive") and "dm: " not in alive, alive
        guest_up(q, 2, mark=mark)
        # Virtio-pci 1af4:1040 + ID: console (3), rng (4), input (18, ACRN's
        # and QEMU's class 0x098000), I2C (34) and GPIO (41) at slots 1-5.
        for slot, dev, cls in ((1, 0x1043, 0x078000), (2, 0x1044, 0xff0000), (3, 0x1052, 0x098000),
                               (4, 0x1062, 0xff0000), (5, 0x1069, 0xff0000)):
            assert re.search(rf"^\[vm2\] .*pci 0000:00:0{slot}\.0: \[1af4:{dev:x}\] type 00 class "
                             rf"{cls:#08x}", q.transcript, re.M), (slot, dev)
        q.focus(2)
        prompt(q)
        cmd(q, "busybox dmesg -n 1")
        # VM2's input device is the DM's virtio-input on virtio2:
        # the Service VM device's name, ids, properties and capabilities, the
        # DM's serial, ABS_X's info; nine events in order while a Service VM
        # reader sees none (grabbed); VM2's CAPSL reaches the source.
        vin = "/sys/bus/virtio/devices/virtio2/input/input*"
        inp = cmd(q, f"busybox ls {vin}/ | busybox grep '^event' && cat {vin}/uniq {vin}/phys").split()
        assert len(inp) == 3 and re.fullmatch(r"event\d+", inp[0]) and \
            inp[1:] == ["hyper-vinput-01", "virtio2/input0"], inp
        evdev2 = f"/dev/input/{inp[0]}"
        sys2 = cmd(q, INPUT_SYSFS.format(i=f"/sys/class/input/{inp[0]}/device")).splitlines()
        assert len(sys0) == 11 and sys2 == sys0 and sys2[0] == "hyper vinput", (sys0, sys2)
        abs2 = cmd(q, f"busybox timeout 30 /vinput dump {evdev2} 9 > /tmp/ev.txt 2>&1 & echo $! > /tmp/ev.pid; "
                      "busybox sleep 1 && cat /tmp/ev.txt").strip()
        assert abs2 == "abs -100 1023 4 8 10", abs2
        q.focus(0)
        grab = cmd(q, f"busybox timeout 4 cat {evdev0} > /tmp/sos.ev & c=$!; busybox sleep 1 && "
                      "kill -USR1 $(cat /tmp/vsrc.pid) && wait $c; busybox wc -c < /tmp/sos.ev && "
                      "busybox tail -1 /tmp/vsrc.log", 30).split()
        # wait reports the reader timeout killed (ash: "Terminated").
        grab = [w for w in grab if w != "Terminated"]
        assert grab == ["0", "sent", "9"], grab
        q.focus(2)
        ev2 = [l for l in cmd(q, "wait $(cat /tmp/ev.pid); cat /tmp/ev.txt").splitlines() if l.startswith("ev ")]
        assert ev2 == [f"ev {t} {c} {v}" for t, c, v in
                       ((1, 30, 1), (0, 0, 0), (1, 30, 0), (0, 0, 0), (2, 0, 5), (2, 1, -3), (0, 0, 0),
                        (3, 0, 512), (0, 0, 0))], ev2
        cmd(q, f"/vinput led {evdev2} 1 1")
        q.focus(0)
        led = cmd(q, "busybox sleep 1; busybox tail -1 /tmp/vsrc.log").strip()
        assert led == "led 1 1", led
        # VM2's i2c-0 is the DM's virtio-i2c on virtio3, with
        # only 0x50 allowed: it reads the register VM0 set, writes one and
        # three bytes, reads two back; every access to 0x51 fails in VM2
        # and no message reaches VM0's chips.
        q.focus(2)
        i2c2 = cmd(q, "cat /sys/bus/i2c/devices/i2c-0/name && busybox i2cget -y 0 0x50 0x10 && "
                      "busybox i2cset -y 0 0x50 0x11 0xa5 && busybox i2ctransfer -y 0 w3@0x50 0x20 0xc0 0xde && "
                      "busybox i2ctransfer -y 0 w1@0x50 0x10 r2", 30).splitlines()
        assert i2c2 == ["i2c_virtio at virtio bus 3", "0x5a", "0x5a 0xa5"], i2c2
        q.focus(0)
        x0 = cmd(q, XFERS).split()
        q.focus(2)
        deny = cmd(q, "busybox i2cget -y 0 0x51 0x00; echo rc=$?; busybox i2cset -y 0 0x51 0x00 0x77; "
                      "echo rc=$?; busybox i2ctransfer -y 0 w1@0x51 0x00 r1; echo rc=$?")
        # busybox's i2ctransfer exits 0 on a short transfer; it says so instead.
        assert re.findall(r"^rc=(\d+)$", deny, re.M) == ["1", "1", "0"] and \
            "i2ctransfer: warning: only 0/2 messages sent" in deny, deny
        q.focus(0)
        vm0 = cmd(q, f"{XFERS} && busybox i2cget -y 0 0x51 0x00 && busybox i2cget -y 0 0x50 0x11 && "
                     "busybox i2ctransfer -y 0 w1@0x50 0x20 r2").split()
        assert vm0 == x0 + ["0x33", "0xa5", "0xc0", "0xde"], (x0, vm0)
        # VM2's gpiochip0 is the DM's virtio-gpio on virtio4,
        # the Service VM's lines 1 and 3 at their own offsets (4 lines). VM2
        # reads 3, drives 1 high and waits for an edge on 3; VM0 sees 1
        # high, both held by the DM, and raises 3; VM2 gets the rising edge.
        # Lines 0 and 2 are off the list: VM2's requests fail.
        q.focus(2)
        g2 = cmd(q, "/vgpio /dev/gpiochip0 info && /vgpio /dev/gpiochip0 in 3 && "
                    "{ /vgpio /dev/gpiochip0 edge 3 30 > /tmp/edge.txt 2>&1 & echo $! > /tmp/edge.pid; "
                    "/vgpio /dev/gpiochip0 out 1 1 30 > /tmp/out.txt 2>&1 & echo $! > /tmp/out.pid; "
                    "busybox sleep 1; } && cat /tmp/out.txt").splitlines()
        assert g2 == ["virtio4 4", "0", "out 1 1"], g2
        q.focus(0)
        g0 = cmd(q, f"cat {MOCK}/1 && busybox grep hyper-dm /sys/kernel/debug/gpio && "
                    f"echo 1 > {MOCK}/3 && busybox grep -c '^ gpio-' /sys/kernel/debug/gpio")
        g0 = [l.split() for l in g0.splitlines()]
        assert len(g0) == 4 and g0[0] == ["1"] and g0[3] == ["2"] and \
            g0[1][-2:] == ["out", "hi"] and g0[2][-2:] == ["in", "lo"] and \
            all("hyper-dm" in " ".join(l) for l in g0[1:3]), g0
        q.focus(2)
        g3 = cmd(q, "wait $(cat /tmp/edge.pid); cat /tmp/edge.txt; kill $(cat /tmp/out.pid); "
                    "wait $(cat /tmp/out.pid); /vgpio /dev/gpiochip0 in 2; echo rc=$?; "
                    "/vgpio /dev/gpiochip0 out 0 1 0; echo rc=$?")
        assert "edge 3 rising value 1" in g3 and re.findall(r"^rc=(\d+)$", g3, re.M) == ["1", "1"], g3
        # GSI 17 is the console's and GPIO's: I/O on both at once completes
        # on it (200 lines echoed through hvc0 while GPIO reads line 3 over
        # and over), the row grows, and nothing on it goes unhandled. One
        # device lowering the line under the other would strand the echo.
        before = shared_line(cmd(q, "busybox grep virtio /proc/interrupts"))
        hvc = cmd(q, "busybox rm -f /tmp/hdone; (while [ ! -f /tmp/hdone ]; do /vgpio /dev/gpiochip0 in 3 "
                     "|| break; done) > /tmp/g.txt & g=$!; { busybox stty raw -echo; (busybox sleep 1; "
                     "busybox seq 1 200 > /dev/hvc0) & busybox timeout 20 busybox head -n 200 | "
                     "busybox tail -n 1; wait $!; } < /dev/hvc0; : > /tmp/hdone; wait $g; "
                     "busybox sort -u /tmp/g.txt; busybox wc -l < /tmp/g.txt", 60).split()
        assert len(hvc) == 3 and hvc[:2] == ["200", "1"] and int(hvc[2]) > 0, hvc
        # Each device's INTA: slots 1-5 on GSI 17, 18, 19, 16, 17.
        ints = cmd(q, "busybox grep virtio /proc/interrupts")
        after = shared_line(ints)
        assert before is not None and after is not None and after > before, (before, ints)
        irqs = []
        for gsi, dev in ((18, "virtio1"), (19, "virtio2"), (16, "virtio3")):
            row = re.search(rf"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+{gsi}-fasteoi\s+{dev}$", ints, re.M)
            assert row and int(row.group(1)) + int(row.group(2)) > 0, ints
            irqs.append(int(row.group(1)) + int(row.group(2)))
        bad = cmd(q, "busybox dmesg | busybox grep -i -e 'nobody cared' -e spurious; true")
        assert bad.strip() == "", bad
        q.focus(0)
        dm = cmd(q, "p=$(cat /tmp/dm2.pid); kill -INT $p; wait $p; echo rc=$?; cat /tmp/dm2.log", 30)
        assert dm.startswith("rc=0\n") and "dm: vm2 started" in dm and "dm: vm2 destroyed" in dm, dm
        cmd(q, "kill $(cat /tmp/vsrc.pid)")     # the source, after the DM let go
        # The counts, as on arm64: nine events and one LED; six requests to
        # 0x50 through, 0x51 denied three times and the read halves of the
        # two write-then-read groups failed; 16 GPIO requests on lines 1
        # and 3 (4 more for each of the shared line's reads), 8 refused on 0 and 2,
        # one edge. Nothing refused or lost.
        counts = re.findall(r"^dm: vm2 (?:input|i2c|gpio|stopped)\b.*$", dm, re.M)
        assert counts[:3] == ["dm: vm2 input events 9 status 1 refused 0",
                              "dm: vm2 i2c ok 6 failed 2 denied 3 refused 0",
                              f"dm: vm2 gpio ok {17 + 4 * int(hvc[2])} failed 0 refused 8 malformed 0 events 1"] and \
            len(counts) == 4, dm
        # the HSM's count also has the rng's doorbells it completed itself
        io = re.fullmatch(r"dm: vm2 stopped, io_req (\d+) unhandled 0 hsm (\d+)", counts[3])
        rng = re.search(r"^dm: vm2 rng notify io_req 0 ioeventfd (\d+) irqfd \d+$", dm, re.M)
        assert io and rng and int(io.group(2)) == int(io.group(1)) + int(rng.group(1)), dm
        print(f"VM2 {evdev2} (virtio-pci 00:03.0, GSI 19) is the Service VM's {evdev0} "
              f"'{sys2[0]}' (ids, properties, capabilities equal), serial {inp[1]}, ABS_X {abs2[4:]}; "
              f"key, rel, abs events arrived in order; a Service VM reader saw {grab[0]} bytes "
              f"(grabbed); VM2's CAPSL reached the source as '{led}'; virtio2 interrupts {irqs[1]}; "
              f"{counts[0][4:]}", flush=True)
        print(f"VM2 i2c-0 over virtio-i2c (virtio-pci 00:04.0, GSI 16), virtio3 "
              f"interrupts {irqs[2]}: read 0x5a, wrote 0x11 and 0x20-0x21, write-then-read ok, "
              f"VM0 sees them; 0x51 failed x3 in VM2, VM0's chips got {x0[0]} -> {vm0[0]} "
              f"messages, 0x51 still 0x33; {counts[1][4:]}", flush=True)
        print(f"VM2 GSI 17 shared by its console (00:01.0, virtio0) and GPIO (00:05.0, virtio4): "
              f"200 hvc0 lines echoed during {hvc[2]} GPIO reads, the row {before} -> {after}, nothing "
              f"unhandled; the rng (virtio1, GSI 18) {irqs[0]} interrupts", flush=True)
        print(f"VM2 gpiochip0 over virtio-gpio (virtio-pci 00:05.0, GSI 17), virtio4: "
              f"line 1 set out high (VM0 reads 1, held by hyper-dm), line 3 "
              f"read 0 then VM0's rising edge reached VM2 as an interrupt (value 1); lines 0 and 2 "
              f"refused in VM2, free in VM0; {counts[2][4:]}", flush=True)
        # As on arm64: --rtvm with an emulated device is refused
        # before the DM opens the HSM. Then VM2 real-time on pCPUs 3 and 2
        # with no device of the DM's -- a static VM's tables and line (no
        # PCI0, pci=off), no io_req client. A collector holds its pCPUs'
        # trace buffers (the earlier VM2s' records drained) to its shell.
        ref = cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --vcon --cpu_affinity 3,2 --rtvm; "
                     "echo rc=$?").splitlines()
        assert ref == ["dm: vm2 real-time: --vcon refused, the device model would emulate it",
                       "rc=1"], ref
        cmd(q, "busybox mkdir -p /tmp/drain /tmp/sched && hyper-trace 1 /tmp/drain /dev/acrn_trace_2 "
               "/dev/acrn_trace_3 > /dev/null 2>&1; "
               "(hyper-trace 0 /tmp/sched /dev/acrn_trace_2 /dev/acrn_trace_3 > /tmp/sched.err 2>&1 &)")
        cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
               "--cpu_affinity 3,2 --rtvm > /tmp/dm3.log 2>&1 & echo $! > /tmp/dm3.pid")
        guest_up(q, 2)
        q.focus(2)
        prompt(q)
        cmd(q, "busybox dmesg -n 1")
        cl = cmd(q, "cat /proc/cmdline").split()
        assert "hv.vm=2" in cl and "pci=off" in cl, cl
        assert cmd(q, "busybox ls /sys/bus/pci/devices 2>/dev/null | busybox wc -l").strip() == "0"
        # No quantum: a spin on each vCPU keeps its timer exits going. Jobs,
        # not orphans: the pkill below waits for them.
        cmd(q, "for c in 1 2; do busybox taskset $c sh -c 'while :; do :; done' & done")
        q.focus(0)
        # every pick on pCPUs 2-3 since before VM2 existed was
        # VM2's own vCPU of that pCPU, none after a preemption; then fixed.
        st = cmd(q, "busybox pkill -TERM -f 'hyper-trace 0 /tmp/sched'; "
                    "while busybox pgrep -f 'hyper-trace 0 /tmp/sched' > /dev/null; do busybox sleep 1; done; "
                    "cat /tmp/sched.err")
        st = sorted(re.findall(r"^hyper-trace: acrn_trace_(\d+): (\d+) entries, found full 0 times$",
                               st, re.M))
        assert [c for c, _ in st] == ["2", "3"], st
        rt = {c: sched_picks(cmd(q, SCHED_PICKS.format(bb="busybox ", f=f"/tmp/sched/acrn_trace_{c}")))
              for c in (2, 3)}
        assert set(rt[3]) == {(3, 2, 0)} and set(rt[2]) == {(2, 2, 1)}, rt
        late = cmd(q, "/hsm_test 0 affinity 2 2,3").strip()
        assert late == "HSM: vm0 affinity 2,3=-22", late
        print(f"real-time VM2 up; picks on pCPU3 only vm2 vCPU0 ({rt[3][(3, 2, 0)]}), "
              f"on pCPU2 only vm2 vCPU1 ({rt[2][(2, 2, 1)]}), none preempted, in "
              f"{', '.join(f'pCPU{c} {n}' for c, n in st)} entries; refusals "
              f"{' '.join(aff[2].split()[3:8])}, {aff[0].split()[-1]} before create, "
              f"{aff[3].split()[-1]} static, {late.split()[-1]} started", flush=True)
        # its DM stopped (SIGSTOP), VM2 runs on: over 2 s its
        # pCPUs record its exits -- a pick still its own vCPU, never
        # preempted -- and in VM2 both CPUs' local timer counts grow.
        state = PROC_STATE.format(bb="busybox ", pid="/tmp/dm3.pid")
        # The sleep takes dm3's SIGCHLD: ash (PID 1) installs it without
        # SA_RESTART, so landing on the END printf's write it drops END.
        cmd(q, "kill -STOP $(cat /tmp/dm3.pid) && busybox sleep 1")
        assert cmd(q, state).strip() == "T"
        # Drained first: the spins refill the rings in the seconds since the
        # collector stopped, and the window must start on empty ones.
        win = cmd(q, "busybox mkdir -p /tmp/rt /tmp/drain2 && "
                     "hyper-trace 1 /tmp/drain2 /dev/acrn_trace_2 /dev/acrn_trace_3 2>/dev/null; "
                     "hyper-trace 2 /tmp/rt /dev/acrn_trace_2 /dev/acrn_trace_3 2>&1", 60)
        got = dict(re.findall(r"^hyper-trace: acrn_trace_(\d+): (\d+) entries, found full 0 times$",
                              win, re.M))
        assert sorted(got) == ["2", "3"] and all(int(n) >= 64 for n in got.values()), win
        pk = {c: sched_picks(cmd(q, SCHED_PICKS.format(bb="busybox ", f=f"/tmp/rt/acrn_trace_{c}")))
              for c in (2, 3)}
        assert set(pk[3]) <= {(3, 2, 0)} and set(pk[2]) <= {(2, 2, 1)}, pk
        q.focus(2)
        t0 = loc_counts(cmd(q, "busybox grep LOC /proc/interrupts"))
        t1 = loc_counts(cmd(q, "busybox sleep 2; busybox grep LOC /proc/interrupts"))
        assert all(b > a for a, b in zip(t0, t1)), (t0, t1)
        q.focus(0)
        assert cmd(q, state).strip() == "T"
        # As in ACRN, a DM does not destroy a running RTVM: SIGTERM
        # ends the DM, not VM2.
        dm3 = cmd(q, "kill -CONT $(cat /tmp/dm3.pid) && busybox sleep 1; kill -TERM $(cat /tmp/dm3.pid); "
                     "wait $(cat /tmp/dm3.pid); echo rc=$?; cat /tmp/dm3.log", 30).splitlines()
        assert len(dm3) == 5 and dm3[0] == "rc=0" and \
            re.fullmatch(r"dm: vm2 created, 128 MB at 0x0", dm3[1]) and \
            dm3[2] == "dm: vm2 affinity 3,2, real-time" and dm3[3].startswith("dm: vm2 started, kernel ") and \
            dm3[4] == "dm: vm2 real-time, left running", dm3
        q.focus(2)
        prompt(q)
        t2 = loc_counts(cmd(q, "busybox sleep 1; busybox grep LOC /proc/interrupts"))
        assert all(b > a for a, b in zip(t1, t2)), (t1, t2)
        # Its own power-off stops it; nobody manages it now, so the Service
        # VM pauses and destroys it.
        cmd(q, "busybox pkill -f 'while :; do :; done'; wait")
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        gone = [l for l in cmd(q, "/hsm_test 0 vmop pause 2; busybox sleep 1; /hsm_test 0 vmop destroy 2")
                .splitlines() if l.startswith("HSM: ")]
        assert gone == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], gone
        # Every collector and DM is gone: unload unregisters every buffer
        # (none stopped on a corrupt ring) and drops the devices; loading
        # again registers afresh (nothing left to replace) and the collector
        # reads again. The kernel may echo these lines on the console: sets.
        un = cmd(q, "busybox rmmod hsm && echo DEVICES $(busybox ls /dev | busybox grep -c '^acrn_') && "
                    "busybox dmesg | busybox grep -E 'hsm: pCPU[0-9]+ (trace|hvlog) '")
        unreg = set(re.findall(r"hsm: pCPU(\d+) (trace|hvlog) unregistered, (\d+) dropped$", un, re.M))
        assert sorted((int(c), t) for c, t, _ in unreg) == \
            sorted((c, t) for c in range(PCPUS) for t in ("trace", "hvlog")) and \
            re.search(r"^DEVICES 0$", un, re.M) and \
            not re.search(r"stopped|failed|replaced", un), un
        # The load line counted across insmod alone: the boot's may have left the ring.
        loads = f"$(busybox dmesg | busybox grep -c 'hsm: trace/log buffers on {PCPUS} pCPUs')"
        re_in = cmd(q, f"L0={loads}; busybox insmod /lib/hsm.ko && echo LOADS $(({loads} - L0)) "
                       "REPLACED $(busybox dmesg | busybox grep -c 'replaced a registration') && "
                       "busybox mkdir -p /tmp/trace2 && hyper-trace 1 /tmp/trace2 /dev/acrn_trace_0 2>&1", 30)
        assert re.search(r"^LOADS 1 REPLACED 0$", re_in, re.M) and \
            re.search(r"^hyper-trace: acrn_trace_0: [1-9]\d* entries", re_in, re.M), re_in
        print("HSM unload unregistered " + ", ".join(f"pCPU{c} {t} {n} dropped"
                                                          for c, t, n in sorted(unreg)) +
              "; reload registered again, collector read pCPU0", flush=True)
        print(f"--rtvm with --vcon refused; real-time VM2 with pci=off and no PCI0; "
              f"its DM stopped: pCPU2 {got['2']}, pCPU3 {got['3']} trace entries in 2 s, picks "
              f"{sum(pk[2].values())}/{sum(pk[3].values())} its own, none preempted, LOC "
              f"{t0} -> {t1}; SIGTERM: {dm3[4][4:]}, LOC -> {t2}; powered off, paused and "
              f"destroyed by the Service VM", flush=True)
        mark = len(q.transcript)
        topology(q, "on")                # VM1 rebooted above; "destroyed" is VM2's real check
        # nothing typed into any VM was dropped -- every line the
        # gate typed fitted its VM's ring, however late the drain ran.
        assert "console input dropped" not in q.transcript[mark:], q.transcript[mark:]
        print("no console input dropped", flush=True)
        print(f"VM0: the DM booted VM2 to its /init (PCI host bridge over CF8/CFC; "
              f"virtio-pci hvc0 echo and vda read/write, INTx on GSI 17/18; "
              f"io_req {io.group(1)}, upcalls {up2} -> {up3}); "
              "its power-off ended it; a second one, with input, I2C and GPIO, stopped on SIGINT",
              flush=True)
        assert not re.search(FAILED, q.transcript), "failure in log"
        print(f"x86 Linux PASS ({name})", flush=True)
    finally:
        q.close()
        MON.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--vmx", action="store_true")
    parser.add_argument("--vmx-off", default="", metavar="LIST",
                        help="with --vmx: QEMU vmx-<name> features to clear, comma-separated: " + ",".join(VMX_OFF))
    parser.add_argument("--log", default="build/x86-linux-gate.log")
    args = parser.parse_args()
    off = tuple(o for o in args.vmx_off.split(",") if o)
    if any(o not in VMX_OFF for o in off) or (off and not args.vmx):
        parser.error(f"--vmx-off: with --vmx, from {','.join(VMX_OFF)}")
    if args.self_test:
        self_test()
    else:
        run(args.log, args.vmx, off)
