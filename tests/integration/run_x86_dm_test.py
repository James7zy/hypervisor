#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""AMD-DM exit gate: the x86 Service VM's DM boots VM2 to a shell.

VM0's hyper-dm creates VM2 through the HSM, loads the bzImage, gives it a
virtio-pci console, an ext2 disk and a NIC on the Service VM's tap0, and
handles its reboot and power-off; then once more with the NIC on the
Service VM's vhost-net, its NIC and socket device moved to INTx at the end.
The checks: two CPUs, /proc/iomem against the DM's x86 layout, lspci,
each virtio device's MSI-X counts growing, ext2 data surviving a reboot,
ping and TCP both ways over the NIC, its doorbells through the HSM's
ioeventfds,
the DM's reset-and-reload, its destroy on power-off, and console focus
moving between VM0 and VM2. It reports VM2's boot time under TCG. Real-time
VM2s are given the host's edu, an e1000e and an edu behind a PCIe root
port; edu's INTx and MSI, and each of two e1000e MSI-X vectors on its
own, follow VM2's CPU affinity and CPU1's offline and online.

--vmx: the VMX backend under KVM (nested VMX), the same checks;
on q35 with intel-iommu instead of AMD-Vi.
"""
import argparse
import base64
import os
import re
import subprocess
import sys
import time

sys.dont_write_bytecode = True
from run_x86_linux_test import Qemu, qemu_argv, cmd, dm_launch, prompt, wdt_bound, wdt_expire, FORBIDDEN  # noqa: E402
from run_x86_linux_test import apicv_on, cpu_hotplug, hotplug_ok, ipi_counts, guest_up, MON  # noqa: E402
from run_x86_linux_test import APICV, VMX_OFF, apicv_layers, monitor  # noqa: E402
from run_x86_linux_test import hv_sched, topology  # noqa: E402
from run_linux_xvm_test import MSIX_CMD, MSIX_OK, msix_check, msix_rows_ok, trace_lpis  # noqa: E402
from run_linux_xvm_test import blocked_io, dm_says  # noqa: E402

# MSI-X, the DM's default: the console, the disk and the NIC (on eventfds).
DM = ("hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
      "--vcon --vblk /tmp/vda.img --vnet tap0 > /tmp/dm2.log 2>&1 & echo $! > /tmp/dm2.pid")
# the same VM2 with its NIC on the Service VM's vhost-net (same slots)
# and a socket device, CID 3, on its vhost-vsock (slot 4).
DM_VHOST = DM.replace("--vnet tap0", "--vnet tap0,vhost --vsock 3").replace("dm2", "dm3")
# and with two disks, slots 2 and 3; the second is 1 MB larger
DM_DISKS = DM.replace("--vnet tap0", "--vblk /tmp/vdb.img").replace("dm2", "dm10")
# RAM to 128 MB in two e820 ranges, the PCI hole up to the
# vIOAPIC, the console's BARs first in it, the disk's next, the NIC's
# (a 16 KB BAR4 and the 4 KB MSI-X BAR1 each).
IOMEM = [r"^\s*00001000-0009fbff : System RAM$", r"^0009fc00-000fffff : Reserved$",
         r"^\s*00100000-07ffffff : System RAM$",
         r"^c0000000-febfffff : PCI Bus 0000:00$", r"^\s+c0000000-c0003fff : 0000:00:01\.0$",
         r"^\s+c0004000-c0004fff : 0000:00:01\.0$", r"^\s+c0008000-c000bfff : 0000:00:02\.0$",
         r"^\s+c000c000-c000cfff : 0000:00:02\.0$", r"^\s+c0010000-c0013fff : 0000:00:03\.0$",
         r"^\s+c0014000-c0014fff : 0000:00:03\.0$",
         r"^fec00000-fec003ff : IOAPIC 0$",
         r"^\s+febff000-febff00f : 0000:00:1e\.0$"]     # the hypervisor's
LSPCI = ["00:00.0 Class 0600: 1275:1275", "00:01.0 Class 0780: 1af4:1043 virtio-pci",
         "00:02.0 Class 0180: 1af4:1042 virtio-pci", "00:03.0 Class 0200: 1af4:1041 virtio-pci",
         "00:1e.0 Class 0880: 8086:25ab i6300ESB timer"]
# a real-time VM2 given the host's edu (0:6.0, PT_MACHINE): no
# PCI bus of the DM's; the hypervisor's two functions on its PCI0.
RT_DM = ("hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
         "--cpu_affinity 3,2 --rtvm --pt 0x30 > /tmp/dm4.log 2>&1 & echo $! > /tmp/dm4.pid")
RT_LSPCI = ["00:06.0 Class 00ff: 1234:11e8", "00:1e.0 Class 0880: 8086:25ab i6300ESB timer"]
# VM2 with four vCPUs, two on each of pCPUs 2 and 3 (arm64's 2,3,2,3).
SHARE_DM = ("hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
            "--cpu_affinity 2,3,2,3 > /tmp/dm9.log 2>&1 & echo $! > /tmp/dm9.pid")
# One checker per CPU, pinned: copy its own 1 MiB of random bytes and
# compare the copy's md5 for `secs` seconds. Each is busybox at the same
# addresses (static), so a vCPU reading through its sibling's stale
# translations would see the other's data. Run as: sh /tmp/memchk CPU SECS.
MEMCHK = """c=$1
busybox dd if=/dev/urandom of=/tmp/m$c bs=64k count=16 2>/dev/null
s=$(busybox md5sum < /tmp/m$c)
n=0; b=0; e=$(($(busybox date +%s) + $2))
while [ $(busybox date +%s) -lt $e ]; do
    busybox cp /tmp/m$c /tmp/n$c
    [ "$(busybox md5sum < /tmp/n$c)" = "$s" ] || b=$((b + 1))
    n=$((n + 1))
done
set -- $(cat /proc/self/stat)
echo "mem cpu$c on ${39} runs $n bad $b"
"""
# MSI-X: another real-time VM2, given the e1000e (0:7.0).
RT_DM_MSIX = RT_DM.replace("--pt 0x30", "--pt 0x38").replace("dm4", "dm5")
# behind a root port: a real-time VM2 given the edu at 1:0.0 (the port is
# 0:8.0), which it sees at the port's slot, 0:8.0, MSI only.
RT_DM_PORT = RT_DM.replace("--pt 0x30", "--pt 0x100").replace("dm4", "dm6")
EDU_PORT = "/sys/bus/pci/devices/0000:00:08.0"
RT_PORT_LSPCI = ["00:08.0 Class 00ff: 1234:11e8", "00:1e.0 Class 0880: 8086:25ab i6300ESB timer"]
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


def edu_cpus(text):
    """The CPU0 and CPU1 counts of edu_dma's /proc/interrupts row (MSI or INTx)."""
    m = re.search(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+(?:PCI-MSI\S*\s+\S+-edge|IO-APIC\s+\d+-fasteoi)\s+edu_dma$",
                  text, re.M)
    assert m is not None, text
    return int(m[1]), int(m[2])


# edu raises its interrupt: a write to its interrupt-raise register (0x60).
EDU_RAISE = f"/resource_peek {EDU}/resource0 4 0x60 1"
EDU_ROW = "busybox grep edu_dma /proc/interrupts"
# The hypervisor's trace of a pCPU: the physical interrupts it took
# (TRACE_VMEXIT_EXTERNAL_INTERRUPT, e = host vector) on the MSI slots'
# vectors (X86_VEC_MSI 0x48 + k, k < 64), as {vector: records}.
TRACE_MSIS = ("busybox od -An -tx4 -v {f} | busybox awk 'NR%2==1{{id=$3}} NR%2==0&&id==\"00010001\"&&"
              "$1>=\"00000048\"&&$1<\"00000088\"{{print $1}}' | busybox sort | busybox uniq -c")


def edu_move(q, irq, cpu, n):
    """VM2 moves edu's interrupt `irq` to CPU `cpu` (smp_affinity), raises
    it once, then `n` times. Linux on x86 without interrupt remapping (VM2
    has no vIOMMU) moves an interrupt at its next arrival, on the old CPU
    (GENERIC_PENDING_IRQ): so the first raise. Its effective affinity then,
    and the CPU0/CPU1 deltas of the first raise and of the `n`."""
    a = edu_cpus(cmd(q, EDU_ROW))
    out = cmd(q, f"echo {1 << cpu} > /proc/irq/{irq}/smp_affinity && {EDU_RAISE} && busybox sleep 1 && "
                 f"cat /proc/irq/{irq}/effective_affinity_list && {EDU_ROW}")
    b = edu_cpus(out)
    c = edu_cpus(cmd(q, "".join(f"{EDU_RAISE} && " for _ in range(n)) + f"busybox sleep 1 && {EDU_ROW}"))
    return out.split()[0], (b[0] - a[0], b[1] - a[1]), (c[0] - b[0], c[1] - b[1])


def edu_move_traced(q, irq, cpu, n):
    """edu_move from VM2's focus under the hypervisor's trace of pCPUs 2-3,
    drained first: (edu_move's result, {pCPU: {host vector: records}})."""
    return traced(q, lambda: edu_move(q, irq, cpu, n))


def traced(q, run):
    """run() from VM2's focus under the hypervisor's trace of pCPUs 2-3,
    drained first: (its result, {pCPU: {host vector: records}})."""
    q.focus(0)
    prompt(q)
    mtr = "/dev/acrn_trace_2 /dev/acrn_trace_3"
    cmd(q, f"busybox mkdir -p /tmp/mt0 /tmp/mt && hyper-trace 1 /tmp/mt0 {mtr} 2>/dev/null", 30)
    cmd(q, f"hyper-trace 0 /tmp/mt {mtr} 2>/dev/null & echo $! > /tmp/mt.pid")
    q.focus(2)
    prompt(q)
    move = run()
    q.focus(0)
    prompt(q)
    # every reader its own process: all of them told, all of them gone
    cmd(q, "busybox killall -TERM hyper-trace; wait $(cat /tmp/mt.pid); "
           "while busybox pidof hyper-trace > /dev/null; do busybox sleep 1; done", 30)
    msis = {c: trace_lpis(cmd(q, TRACE_MSIS.format(f=f"/tmp/mt/acrn_trace_{c}"))) for c in (2, 3)}
    q.focus(2)
    prompt(q)
    return move, msis


E1000E = "/sys/bus/pci/devices/0000:00:07.0"
MSIX_ROW = "busybox grep e1000e_msix /proc/interrupts"


# MSIX_RAISE CAUSE N: e1000e_msix's cause raised N times from user space,
# as its probe does: enabled in IMS (EIAC took it out), set in ICS. A
# script in VM2's /tmp: ash takes no command line past 1024 bytes.
MSIX_RAISE = f"""d={E1000E}/resource0 i=0
while [ $i -lt $2 ]; do /resource_peek $d 4 0xd0 $1 && /resource_peek $d 4 0xc8 $1 || exit 1; i=$((i+1)); done
"""


def msix_raise(i, n=1):
    """Cause i -- vector i (IVAR) -- raised n times (MSIX_RAISE in /tmp/mr).
    QEMU's e1000e sends it again when its throttling timer expires: one or
    two messages a raise."""
    return f"sh /tmp/mr {0x100000 << i:#x} {n}"


def msix_cpus(text):
    """{MSI-X index: (Linux IRQ, CPU0 count, CPU1 count)} of e1000e_msix's rows."""
    rows = re.findall(r"^\s*(\d+):\s+(\d+)\s+(\d+)\s+PCI-MSIX\S*\s+(\d+)-edge\s+e1000e_msix$", text, re.M)
    return {int(i): (int(n), int(a), int(b)) for n, a, b, i in rows}


def msix_move(q, to):
    """VM2 moves e1000e's MSI-X vectors, {index: CPU} (smp_affinity), and
    raises each once: Linux moves it then, from its old CPU (edu_move).
    Their effective affinities after, {index: CPU}."""
    irqs = msix_cpus(cmd(q, MSIX_ROW))
    out = cmd(q, "".join(f"echo {1 << c} > /proc/irq/{irqs[i][0]}/smp_affinity && {msix_raise(i)} && "
                         for i, c in to.items()) + "busybox sleep 1" +
              "".join(f" && cat /proc/irq/{irqs[i][0]}/effective_affinity_list" for i in to))
    return dict(zip(to, (int(x) for x in out.split())))


def msix_raises(q, idx, n, pre="", post=""):
    """Each of e1000e's MSI-X vectors `idx` raised `n` times, between `pre`
    and `post` (commands ending in " && ", or nothing): every vector's
    CPU0/CPU1 deltas."""
    a = msix_cpus(cmd(q, MSIX_ROW))
    b = msix_cpus(cmd(q, pre + "".join(f"{msix_raise(i, n)} && " for i in idx) +
                      f"busybox sleep 1 && {post}{MSIX_ROW}", 60))
    return {i: (b[i][1] - a[i][1], b[i][2] - a[i][2]) for i in sorted(b)}


def edu_offline(q, name):
    """VM2's CPU1 offline (Linux moves its interrupts to CPU0 at once, from
    CPU1), edu raised once, CPU1 online again: the CPU0/CPU1 delta. The
    hypervisor saw one INIT and one SIPI of vCPU1."""
    online = "/sys/devices/system/cpu/cpu1/online"
    mark = len(q.transcript)
    a = edu_cpus(cmd(q, EDU_ROW))
    b = edu_cpus(cmd(q, f"echo 0 > {online} && {EDU_RAISE} && busybox sleep 1 && echo 1 > {online} && "
                        f"busybox sleep 1 && {EDU_ROW}", 60))
    assert hotplug_ok(name, 2, q.transcript[mark:]), q.transcript[mark:]
    return b[0] - a[0], b[1] - a[1]


def irq_counts(text):
    """{(pin, device): total} for the virtio rows of /proc/interrupts (2 CPUs)."""
    rows = re.findall(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+IO-APIC\s+(1[6-9])-fasteoi\s+(virtio\d)$",
                      text, re.M)
    return {(int(p), d): int(a) + int(b) for a, b, p, d in rows}


def msix_counts(text):
    """{device: (its vectors' names, total of all but -config)} for the
    virtio rows of /proc/interrupts on MSI-X (2 CPUs); a device's rows must
    all be on its own function, 00:0s.0 for virtio<s - 1>."""
    rows = re.findall(r"^\s*\d+:\s+(\d+)\s+(\d+)\s+PCI-MSIX-0000:00:0(\d)\.0\s+\d+-edge\s+(virtio\d)-(\S+)$",
                      text, re.M)
    out = {}
    for a, b, slot, dev, vec in rows:
        if int(slot) != int(dev[6:]) + 1:
            return None
        names, n = out.get(dev, (set(), 0))
        out[dev] = (names | {vec}, n + (0 if vec == "config" else int(a) + int(b)))
    return out


def msix_vec(text, dev, vec):
    """The count (both CPUs) of `dev`'s MSI-X vector named `vec`, 0 if absent."""
    return sum(int(a) + int(b) for a, b in re.findall(
        rf"^\s*\d+:\s+(\d+)\s+(\d+)\s+PCI-MSIX-\S+\s+\d+-edge\s+{dev}-{re.escape(vec)}$", text, re.M))


# VM2's virtio devices: the console, the disk, the NIC.
VM2_VIRTIO = {"virtio0", "virtio1", "virtio2"}


def msix_ok(m, devs=VM2_VIRTIO):
    """Each of `devs` on a config vector and one of its own per queue at
    least, and nothing else on MSI-X."""
    return m is not None and set(m) == devs and \
        all("config" in m[d][0] and len(m[d][0]) >= 2 for d in m)


def vhost_msix(text):
    """msix_counts of the VM2 on vhost (the socket device too), or None
    unless each of its virtio devices is on MSI-X and none on the IO-APIC."""
    m = msix_counts(text)
    return m if irq_counts(text) == {} and msix_ok(m, VM2_VIRTIO | {"virtio3"}) else None


# the NIC's (00:03.0, BAR c0010000) queue doorbells: NOTIFY + 4q, data q.
NIC_DOORBELLS = {("0xc0013000/2", "0x0"), ("0xc0013004/2", "0x1")}
# the socket device's (00:04.0, BAR c0018000, past the NIC's MSI-X BAR):
# rx, tx, event.
VSOCK_DOORBELLS = {("0xc001b000/2", "0x0"), ("0xc001b004/2", "0x1"), ("0xc001b008/2", "0x2")}


def hsm_eventfds(text):
    """VM2's eventfds in the HSM's log: {(addr/len, data)}, signalled in all,
    [injected] of the irqfds on GSI 19. An ioeventfd line comes at each
    deassign (each decode-off of the BAR) and at the destroy."""
    hits = re.findall(r"hsm: vm2 ioeventfd (0x[0-9a-f]+/\d+) data (0x[0-9a-f]+) signalled (\d+)$",
                      text, re.M)
    inj = re.findall(r"hsm: vm2 irqfd line 19 injected (\d+)$", text, re.M)
    return {(a, d) for a, d, _ in hits}, sum(int(n) for _, _, n in hits), [int(n) for n in inj]


def vm2_eventfds(q, dm, vhost, doorbells=NIC_DOORBELLS, intx=False):
    """The NIC (and a socket device) are on eventfds (the disk's are arm64's). The HSM
    completes each of its doorbell writes itself: in the HSM's total, never
    an io_req of the DM. Without vhost the DM takes the signals later (some
    may be unread at the stop); with vhost they are vhost's, the DM reads
    none. Either way its interrupts are MSI-X messages: the LEVEL irqfd on
    GSI 19, there for INTx, injects nothing -- unless `intx`, the NIC on
    INTx for a while: the DM wrote the irqfd, the HSM injected as much or
    less (coalesced). Clears VM0's ring: a later VM2's lines are its own.
    -> (stop line, notify line, signals)."""
    return eventfds_check(dm, cmd(q, "busybox dmesg -c | busybox grep -E 'hsm: vm2 (ioeventfd|irqfd) '"),
                          vhost, doorbells, intx)


def eventfds_check(dm, k, vhost, doorbells=NIC_DOORBELLS, intx=False):
    """vm2_eventfds on the DM's log and the HSM's lines `k`; `doorbells`:
    every ioeventfd VM2 had."""
    io = re.search(r"^dm: vm2 stopped, io_req (\d+) unhandled 0 hsm (\d+)$", dm, re.M)
    kick = re.search(r"^dm: vm2 net notify io_req 0 ioeventfd (\d+) irqfd (\d+)$", dm, re.M)
    keys, sig, inj = hsm_eventfds(k)
    assert io and kick and "doorbell ioeventfds" not in dm and keys == doorbells and sig > 0 and \
        (int(kick.group(1)) == 0 if vhost else 0 < int(kick.group(1)) <= sig) and len(inj) == 1 and \
        (0 < inj[0] <= int(kick.group(2)) if intx else inj[0] == int(kick.group(2)) == 0) and \
        int(io.group(2)) == int(io.group(1)) + sig, (dm, k)
    return io, kick, sig


def iomem_ok(text):
    """Every expected range present; no RAM past 128 MB."""
    ram = re.findall(r"^\s*([0-9a-f]+)-([0-9a-f]+) : System RAM$", text, re.M)
    return all(re.search(p, text, re.M) for p in IOMEM) and \
        all(int(end, 16) < 0x08000000 for _, end in ram)


# The igb's VF BAR arrays (SeaBIOS places none; the hypervisor does): VF
# BAR0 and VF BAR3, 8 x 16 KB each, inside 0:9.0's window, at or above
# what it already held (the igb's own BARs), apart.
VF_BAR = re.compile(r"PCI: 2:0\.0 VF BAR(\d) (0x[0-9a-f]+), (\d+) x (0x[0-9a-f]+), "
                    r"in 0:9\.0's window (0x[0-9a-f]+)-(0x[0-9a-f]+) used to (0x[0-9a-f]+): placed\n")


def vf_bars(text):
    """{VF BAR: (base, VFs, size, window low, window high, used top)}, placed ones."""
    return {int(m[0]): tuple(int(v, 0) for v in m[1:]) for m in VF_BAR.findall(text)}


def vf_bars_ok(vf):
    arr = sorted((b, b + n * sz) for b, n, sz, _, _, _ in vf.values())
    return all(n == 8 and sz == 0x4000 and b % sz == 0 and lo < top <= b and b + n * sz - 1 <= hi
               for b, n, sz, lo, hi, top in vf.values()) and \
        all(arr[i][1] <= arr[i + 1][0] for i in range(len(arr) - 1))


# VM1 holds the igb PF (make test-x86-dm builds X86_PF_HOLDER=1), seen at
# 00:09.0 behind its ECAM window (the MCFG's, e820-reserved).
VM1_IGB = "/sys/bus/pci/devices/0000:00:09.0"
VM1_ECAM = 0xbff00000
PCI_SLOT_PF = 0x48          # 00:09.0's devfn


def pf_view_ok(ecam_log, lspci, words, vf):
    """VM1's Linux took the MCFG's ECAM window, e820-reserved (`ecam_log`:
    its dmesg's ECAM lines), lists the igb at 00:09.0, and `words` (vm1_pf's
    reads) are: config 4096 bytes; at 0x100 a header leading to 0x160 (ID 0,
    next 0x160); there SR-IOV, the last; TotalVFs 8; VF BAR0-5 as the
    hypervisor placed BAR0 and BAR3 (`vf`: vf_bars), 64-bit prefetchable."""
    want = ["4096", "16000000", "00010010", "0008", f"{vf[0][0] | 0xc:08x}", "00000000",
            "00000000", f"{vf[3][0] | 0xc:08x}", "00000000", "00000000"]
    return f"ECAM [mem {VM1_ECAM:#010x}-{VM1_ECAM + 0xfffff:#010x}] reserved as E820 entry" in ecam_log \
        and re.search(r"^00:09\.0 Class 0200: 8086:10c9$", lspci, re.M) is not None and words == want


def cfg16(q, config, off, v):
    """Write 16-bit `v` at `off` of a sysfs config file, as the guest's
    kernel passes it on (two bytes, one access)."""
    cmd(q, f"busybox printf '\\{v & 0xff:03o}\\{v >> 8:03o}' | "
           f"busybox dd of={config} bs=2 seek={off // 2} count=1 conv=notrunc 2>/dev/null; true")


# A VF lent to a real-time VM2: VF 0 of VM1's igb (2:0.0 + First VF
# Offset 0x80 = 2:10.0), seen at function 0 of the root port's slot.
VF0 = 0x280
RT_DM_VF = RT_DM.replace("--pt 0x30", f"--pt {VF0:#x}").replace("dm4", "dm7")
VF_LSPCI = ["00:09.0 Class 0200: 8086:10ca", "00:1e.0 Class 0880: 8086:25ab i6300ESB timer"]
VF_LENT = re.compile(r"x86: PCI 2:10\.0 8086:10ca -> VM2\n((?:x86:   BAR\d mem 0x[0-9a-f]+ \+0x[0-9a-f]+\n)*)"
                     r"x86:   seen by VM2 at 0:9\.0\n")


def vf_lent(text):
    """[(BAR, base, size)] of each assignment of VF 0 to VM2 the hypervisor logged."""
    return [[(int(b), int(base, 16), int(size, 16))
             for b, base, size in re.findall(r"BAR(\d) mem (0x[0-9a-f]+) \+(0x[0-9a-f]+)", m)]
            for m in VF_LENT.findall(text)]


def vf_lent_ok(lent, vf):
    """VF 0 lent once, with its slices of the PF's VF BAR0 and BAR3 as
    placed (`vf`: vf_bars): VF 0's are the arrays' first."""
    return lent == [[(0, vf[0][0], vf[0][2]), (3, vf[3][0], vf[3][2])]]


def vf_slots(pf, offset, stride, n):
    """The VF stubs a rescan finds on VM1's bus 0: the n VFs at devfn `pf` +
    First VF Offset + i x VF Stride, function 0 of each slot only (a VF's
    header is single-function, so Linux probes no other)."""
    fns = [pf + offset + i * stride for i in range(n)]
    return [f"00:{f >> 3:02x}.0" for f in fns if f & 7 == 0 and f < 0x100]


def vf_seen(lspci):
    """The igb VFs (8086:10ca) busybox lspci lists, by BDF."""
    return re.findall(r"^(00:[0-9a-f]{2}\.[0-7]) Class 0200: 8086:10ca", lspci, re.M)


def vm1_pf(q, vf):
    """VM1 sees its igb PF's SR-IOV capability through the ECAM window
    (pf_view_ok); NumVFs 8 and VF Enable written through sysfs reach the
    device (pci_sriov_ctl) and read back; a bus rescan then finds the VF
    stubs where First VF Offset and VF Stride put them (vf_slots); with VF
    Enable off again they read all ones, and removed, a rescan finds none."""
    c = f"{VM1_IGB}/config"

    def put16(off, v):
        cfg16(q, c, off, v)

    q.focus(1)
    prompt(q)
    cmd(q, "busybox dmesg -n 1")
    log = cmd(q, "busybox dmesg | busybox grep ECAM")
    lspci = cmd(q, "busybox lspci")
    words = cmd(q, f"busybox stat -c %s {c}; busybox od -An -tx4 -j256 -N4 {c}; "
                   f"busybox od -An -tx4 -j352 -N4 {c}; busybox od -An -tx2 -j366 -N2 {c}; "
                   f"busybox od -An -tx4 -j388 -N24 {c}").split()
    assert pf_view_ok(log, lspci, words, vf), (log, lspci, words, vf)
    assert vf_seen(lspci) == [], lspci
    mark = len(q.transcript)
    put16(0x170, 8)
    put16(0x168, 0x9)                   # VF Enable, VF Memory Space Enable
    on = cmd(q, f"busybox od -An -tx2 -j368 -N2 {c}; busybox od -An -tx2 -j360 -N2 {c}").split()
    # First VF Offset, VF Stride; rescan after the 100 ms a VF may not be read
    rid = [int(w, 16) for w in cmd(q, f"busybox od -An -tx2 -j372 -N4 {c}").split()]
    want = vf_slots(PCI_SLOT_PF, rid[0], rid[1], 8) if len(rid) == 2 else []
    seen = vf_seen(cmd(q, "busybox usleep 100000; echo 1 > /sys/bus/pci/rescan; busybox lspci"))
    put16(0x168, 0)
    off = cmd(q, f"busybox od -An -tx2 -j360 -N2 {c}").split()
    # Control as the device holds it; ARI Capable Hierarchy (0x10) is its own
    assert len(on) == 2 and on[0] == "0008" and int(on[1], 16) & ~0x10 == 0x9 and \
        len(off) == 1 and int(off[0], 16) & ~0x10 == 0, (on, off)
    assert "VFs refused" not in q.transcript[mark:], "VF Enable refused"
    assert want and seen == want, (rid, want, seen)
    gone = cmd(q, "; ".join(f"busybox od -An -tx4 -N4 /sys/bus/pci/devices/0000:{b}/config" for b in want)).split()
    assert gone == ["ffffffff"] * len(want), gone
    left = cmd(q, "; ".join(f"echo 1 > /sys/bus/pci/devices/0000:{b}/remove" for b in want) +
               "; echo 1 > /sys/bus/pci/rescan; busybox lspci")
    assert vf_seen(left) == [] and re.search(r"^00:09\.0 Class 0200: 8086:10c9", left, re.M), left
    q.focus(0)
    return (f"VM1 holds igb 2:0.0 at 00:09.0: MCFG ECAM, config 4096, SR-IOV at 0x160, 8 VFs; VF Enable: "
            f"rescan finds VF stubs at {', '.join(want)}; off: all ones, then none")


def vf_round(q, name, vf):
    """VF 0 of VM1's igb lent to a real-time VM2 (--pt 2:10.0) once VM1
    turned the VFs on: VM2 lists it at 00:09.0, its BAR0 the placed slice
    (GPA = HPA), and reads a register through it; meanwhile VM1 cannot turn
    the VFs off or change NumVFs, and a rescan finds that VF's stub no more.
    VM2's destroy gives it back, and VM1's VF Enable off, asked meanwhile,
    takes effect then. Then by hand (hsm_test): lent, refused a second time,
    given back at deassign; refused while the VFs are off. Returns a summary."""
    c = f"{VM1_IGB}/config"
    ctl = f"busybox od -An -tx2 -j360 -N2 {c}; busybox od -An -tx2 -j368 -N2 {c}"

    def vm1(*cmds):
        q.focus(1)
        prompt(q)
        out = [cmd(q, x) for x in cmds]
        q.focus(0)
        prompt(q)
        return out

    def hsm(cmds):
        return [l for l in cmd(q, "; ".join(cmds)).splitlines() if l.startswith("HSM: ")]

    q.focus(1)
    prompt(q)
    cfg16(q, c, 0x170, 8)
    cfg16(q, c, 0x168, 0x9)             # VF Enable, VF Memory Space Enable
    cmd(q, "busybox usleep 100000")     # no VF is read in the 100 ms after
    q.focus(0)
    prompt(q)
    t = time.monotonic()
    cmd(q, RT_DM_VF)
    boot = vm2_shell(q, t, "[vm2] ")
    assert vf_lent_ok(vf_lent(q.transcript), vf), vf_lent(q.transcript)
    lspci = sorted(cmd(q, "busybox lspci -k").strip().splitlines())
    assert lspci == VF_LSPCI, lspci
    v = "/sys/bus/pci/devices/0000:00:09.0"
    bar0 = cmd(q, f"busybox od -An -tx4 -j16 -N8 {v}/config; busybox head -n1 {v}/resource").split()
    assert bar0[:2] == [f"{vf[0][0] | 0xc:08x}", "00000000"] and int(bar0[2], 16) == vf[0][0] and \
        int(bar0[3], 16) == vf[0][0] + vf[0][2] - 1, bar0                 # GPA = HPA
    # VTSTATUS (0x8), through the VF's BAR0 as VM2 maps it; all ones: the
    # BAR is not mapped or the VF does not decode
    reg = cmd(q, f"busybox devmem {vf[0][0] + 8:#x} 32").strip()
    assert re.fullmatch(r"0x[0-9A-F]{8}", reg) and reg != "0xFFFFFFFF", reg
    q.focus(0)
    prompt(q)
    dm7 = cmd(q, "p=$(cat /tmp/dm7.pid); kill $p; wait $p; echo rc=$?; cat /tmp/dm7.log", 30)
    dm7 = [l for l in dm7.splitlines() if l.startswith("dm: ") or l.startswith("rc=")]
    assert dm7[0] == "rc=0" and dm7[2:5] == [
        "dm: vm2 affinity 3,2, real-time", f"dm: vm2 device {VF0:#x} assigned",
        f"dm: vm2 device {VF0:#x} INTx: refused (Invalid argument), MSI only"] and \
        dm7[-1] == "dm: vm2 real-time, left running", dm7
    # VM1, while VF 0 is VM2's: VF Enable off and NumVFs 4 are not taken; its
    # stub (00:19.0) is gone from a rescan, VF 4's (00:1a.0) is not
    q.focus(1)
    prompt(q)
    cfg16(q, c, 0x168, 0)
    cfg16(q, c, 0x170, 4)
    held = cmd(q, ctl).split()
    seen = vf_seen(cmd(q, "echo 1 > /sys/bus/pci/rescan; busybox lspci"))
    assert len(held) == 2 and int(held[0], 16) & ~0x10 == 0x9 and held[1] == "0008", held
    assert seen == ["00:1a.0"], seen
    q.focus(2)
    prompt(q)
    q.send("busybox poweroff -f\n")
    q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
    q.focus(0)
    prompt(q)
    gone = hsm(["/hsm_test 0 vmop pause 2", "busybox sleep 1", "/hsm_test 0 vmop destroy 2"])
    assert gone == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], gone
    assert re.search(rf"\[hv\] {name}: VM2: PCI 2:10\.0 quiesced\n", q.transcript), "2:10.0 not quiesced"
    # given back: the VF Enable off VM1 asked for is done now
    off, stub, _ = vm1(ctl, "busybox od -An -tx4 -N4 /sys/bus/pci/devices/0000:00:1a.0/config",
                       "echo 1 > /sys/bus/pci/devices/0000:00:1a.0/remove")
    assert int(off.split()[0], 16) & ~0x10 == 0 and stub.split() == ["ffffffff"], (off, stub)
    # by hand: lent again, refused a second time, given back at deassign;
    # VM1 turns the VFs off itself then; a VF that is off is refused
    q.focus(1)
    prompt(q)
    cfg16(q, c, 0x170, 8)
    cfg16(q, c, 0x168, 0x9)
    cmd(q, "busybox usleep 100000")
    q.focus(0)
    prompt(q)
    by_hand = hsm(["/hsm_test 0 vmop create 2", f"/hsm_test 0 dev assign 2 {VF0:#x}",
                   f"/hsm_test 0 dev assign 2 {VF0:#x}", f"/hsm_test 0 dev deassign 2 {VF0:#x}"])
    q.focus(1)
    prompt(q)
    cfg16(q, c, 0x168, 0)
    off2 = cmd(q, ctl).split()
    q.focus(0)
    prompt(q)
    by_hand += hsm([f"/hsm_test 0 dev assign 2 {VF0:#x}", "/hsm_test 0 vmop destroy 2"])
    assert by_hand == ["HSM: vm0 create rc 0", f"HSM: vm0 assign 2 {VF0:#x} rc 0",
                       f"HSM: vm0 assign 2 {VF0:#x} rc -16", f"HSM: vm0 deassign 2 {VF0:#x} rc 0",
                       f"HSM: vm0 assign 2 {VF0:#x} rc -16", "HSM: vm0 destroy rc 0"], by_hand
    assert int(off2[0], 16) & ~0x10 == 0, off2
    return (f"VF 0 (2:10.0) lent to real-time VM2, /init in {boot:.0f} s: lspci 00:09.0 8086:10ca, BAR0 "
            f"{vf[0][0]:#x} (GPA = HPA), VTSTATUS {reg}; VM1 meanwhile: VF Enable off and NumVFs 4 not "
            f"taken, its stub gone from a rescan; destroyed: given back, VM1's off done; by hand: assign 0 / "
            f"EBUSY / deassign 0, then off: EBUSY")


# The SR-IOV round with the drivers: VM1 binds igb to its PF and turns 2
# VFs on through sriov_numvfs; both are lent to one real-time VM2: VF 1
# (2:10.2, function 2) seen at 00:09.0 (function 0), VF 0 (2:10.0), which
# would be seen there too, at the next slot VM2 has free, 00:0a.0; igbvf
# binds both.
VF1 = 0x282
RT_DM_IGBVF = RT_DM.replace("--pt 0x30", f"--pt {VF1:#x} --pt {VF0:#x}").replace("dm4", "dm8")
VM1_VF1 = "/sys/bus/pci/devices/0000:00:19.2"       # 00:09.0 + 0x80 + 2
VM1_VF0 = "/sys/bus/pci/devices/0000:00:19.0"
# where VM2 sees each VF, as the hypervisor logs its assignment
VF_AT = {VF1: "0:9.0", VF0: "0:a.0"}
VM2_VFS = {VF1: ("/sys/bus/pci/devices/0000:00:09.0", "10.99.0", "PCI-MSIX-0000:00:09.0"),
           VF0: ("/sys/bus/pci/devices/0000:00:0a.0", "10.98.0", "PCI-MSIX-0000:00:0a.0")}
LINK_UP = ("n=$(busybox ls {d}/net) && busybox ip link set $n up && i=0; "
           "while [ \"$(cat /sys/class/net/$n/carrier 2>/dev/null)\" != 1 ] && [ $i -lt 10 ]; do "
           "busybox sleep 1; i=$((i+1)); done; echo carrier=$(cat /sys/class/net/$n/carrier) dev=$n")


def msix_irqs(text, chip):
    """(rows, interrupts) of `chip`'s rows in /proc/interrupts: the counts
    of every CPU column, summed."""
    rows = [l.split(":", 1)[1].split(chip)[0].split() for l in text.splitlines() if chip in l]
    return len(rows), sum(int(n) for r in rows for n in r if n.isdigit())


def ping_got(text):
    """(transmitted, received) of busybox ping's summary, or None."""
    m = re.search(r"^(\d+) packets transmitted, (\d+) packets received", text, re.M)
    return (int(m[1]), int(m[2])) if m else None


def vfs_lent_at(text):
    """{host BDF: where VM2 sees it} of each VF assignment to VM2 the
    hypervisor logged in `text`, in order (a VF lent twice: the last)."""
    return {int(b, 16) << 8 | int(d, 16) << 3 | int(f): at for b, d, f, at in re.findall(
        r"x86: PCI ([0-9a-f]+):([0-9a-f]+)\.([0-7]) 8086:10ca -> VM2\n(?:x86:   BAR.*\n)*"
        r"x86:   seen by VM2 at (0:[0-9a-f]+\.[0-7])\n", text)}


# What the hypervisor logs of a request its IOMMU blocked: a DMA fault
# (iommu_fault, both backends), a VT-d interrupt fault, an AMD-Vi event
# other than a page fault, and either unit's one-time overflow notice.
# Each names its requester ("dev 0x..") and who holds it: "VMn",
# "released" (it was assigned) or "unassigned" (never). The hypervisor
# throttles each requester's reports of a kind on their own, but those of
# every requester never assigned on one count (iommu_fault_count).
IOMMU_BLOCKED = {"dma": r"\[hv\] IOMMU: DMA blocked: .*", "intr": r"\[hv\] VT-d: interrupt blocked: .*",
                 "event": r"\[hv\] AMD-Vi: event \d+ dev .*",
                 "ovf": r"\[hv\] (?:VT-d: fault records|AMD-Vi: event log) overflowed.*"}
IOMMU_LOUD = 8      # common/mm/iommu.c IOMMU_FAULT_LOUD, per requester and kind


def iommu_blocked(log):
    """The lines of `log` that report a request the IOMMU blocked."""
    return re.findall("|".join(IOMMU_BLOCKED.values()), log)


def iommu_budget_ok(log, devs):
    """True while every kind of report from the requesters `devs` still
    prints: fewer than IOMMU_LOUD of each kind in `log` (a count prints its
    first IOMMU_LOUD, then one in 1024) from them, held or released, and
    from the requesters never assigned (one count they would fall back on
    once forgotten, and where a misnumbered RID lands), and no overflow
    notice (printed once a run, for all). A count starts over only for a
    new owner, so counting the whole log can only fail early."""
    def counted(line):
        return "(unassigned" in line or int(re.search(r"dev (0x[0-9a-f]+)", line)[1], 16) in devs
    n = [sum(map(counted, re.findall(IOMMU_BLOCKED[k], log))) for k in ("dma", "intr", "event")]
    return re.search(IOMMU_BLOCKED["ovf"], log) is None and max(n) < IOMMU_LOUD


def sriov_round(q, name, vf):
    """VM1's Linux drives its igb PF: link up, then 2 VFs through
    sriov_numvfs (pci_iov: our ECAM, ext_write, pci_sriov_ctl). Both VFs
    go to one VM2: by hand first (lent, VF 0 at the next free slot, given
    back at the destroy); then the DM lends both to a real-time VM2, which
    binds igbvf to each, at 00:09.0 and 00:0a.0: link up (the PF's answer
    over the device's mailbox), 3 MSI-X vectors each delivered (remapped:
    AMD-Vi, or VT-d IRTEs, by each VF's own RID), and a ping to VM1's PF
    from each over the igb's VF-to-PF switch. Meanwhile VM1 reads both VFs
    as absent. VM2's destroy gives both back, and they are lent again by
    hand; VM1 then turns the VFs off (sriov_numvfs 0: SR-IOV Control
    clear) and unloads igb cleanly. No DMA or interrupt of the PF's or the
    VFs' is blocked on the way. Returns a summary."""
    iommu = "VT-d" if name == "VMX" else "AMD-Vi"
    start = len(q.transcript)
    # an empty window below proves nothing once these requesters' prints
    # are used up (another's, an earlier round's probe, hide none of theirs)
    assert iommu_budget_ok(q.transcript[:start], {0x200, VF0, VF1}), iommu_blocked(q.transcript[:start])
    c = f"{VM1_IGB}/config"
    ctl = f"echo ctl=$(busybox od -An -tx2 -j360 -N2 {c} | busybox tr -d ' ')"
    ids = "; ".join(f"echo id=$(busybox od -An -tx4 -N4 {d}/config | busybox tr -d ' ')" for d in (VM1_VF1, VM1_VF0))

    def lend_both():
        """Both VFs to a VM2 that never runs, by hand, and back at its
        destroy: where VM2 saw each, and the HSM lines."""
        mark = len(q.transcript)
        got = [l for l in cmd(q, f"/hsm_test 0 vmop create 2; /hsm_test 0 dev assign 2 {VF1:#x}; "
                                 f"/hsm_test 0 dev assign 2 {VF0:#x}; /hsm_test 0 vmop destroy 2").splitlines()
               if l.startswith("HSM: ")]
        return vfs_lent_at(q.transcript[mark:]), got

    both = ["HSM: vm0 create rc 0", f"HSM: vm0 assign 2 {VF1:#x} rc 0", f"HSM: vm0 assign 2 {VF0:#x} rc 0",
            "HSM: vm0 destroy rc 0"]
    q.focus(1)
    prompt(q)
    cmd(q, "busybox dmesg -c > /dev/null")
    # the PF's link first: igbvf's reset waits on a PF that is up; one
    # subnet towards each VF
    on = cmd(q, "busybox insmod /lib/i2c-algo-bit.ko && busybox insmod /lib/igb.ko && " +
             LINK_UP.format(d=VM1_IGB) + " && busybox ip addr add 10.99.0.1/24 dev $n && "
             "busybox ip addr add 10.98.0.1/24 dev $n && "
             f"echo 0 > {VM1_IGB}/sriov_drivers_autoprobe && echo 2 > {VM1_IGB}/sriov_numvfs && "
             f"echo vfs=$(cat {VM1_IGB}/sriov_numvfs) id=$(busybox od -An -tx4 -N4 {VM1_VF1}/config | "
             f"busybox tr -d ' '); {ctl}", 60)
    m = re.search(r"^ctl=([0-9a-f]{4})$", on, re.M)
    assert re.search(r"^carrier=1 dev=\S+$", on, re.M) and re.search(r"^vfs=2 id=10ca8086$", on, re.M) and \
        m and int(m[1], 16) & 9 == 9, on
    q.focus(0)
    prompt(q)
    at, got = lend_both()
    assert got == both and at == VF_AT, (got, at)
    mark = len(q.transcript)
    t = time.monotonic()
    cmd(q, RT_DM_IGBVF)
    boot = vm2_shell(q, t, "[vm2] ")
    assert vfs_lent_at(q.transcript[mark:]) == VF_AT, q.transcript[mark:]
    q.focus(0)
    prompt(q)
    dm8 = cmd(q, "p=$(cat /tmp/dm8.pid); kill $p; wait $p; echo rc=$?; cat /tmp/dm8.log", 30)
    assert "rc=0" in dm8.splitlines() and "dm: vm2 real-time, left running" in dm8 and \
        all(f"dm: vm2 device {d:#x} assigned" in dm8 and
            f"dm: vm2 device {d:#x} INTx: refused (Invalid argument), MSI only" in dm8 for d in VF_AT), dm8
    q.focus(2)
    prompt(q)
    lspci = cmd(q, "busybox lspci")
    assert vf_seen(lspci) == ["00:09.0", "00:0a.0"], lspci
    vf2 = cmd(q, "busybox insmod /lib/igbvf.ko; " + "; ".join(
        LINK_UP.format(d=d) + f" && busybox ip addr add {net}.2/24 dev $n && busybox ping -c 3 -W 2 {net}.1"
        for d, net, _ in VM2_VFS.values()) + "; busybox sleep 3; busybox grep PCI-MSIX /proc/interrupts; true", 90)
    links = re.findall(r"^carrier=1 dev=(\S+)$", vf2, re.M)
    pings = [(int(a), int(b)) for a, b in re.findall(r"^(\d+) packets transmitted, (\d+) packets received", vf2, re.M)]
    irqs = [msix_irqs(vf2, chip) for _, _, chip in VM2_VFS.values()]
    assert len(set(links)) == 2 and all(r == 3 and n > 0 for r, n in irqs), vf2
    assert len(pings) == 2 and all(p[0] == 3 and p[1] >= 1 for p in pings), vf2
    # VM2 resets VF 1 (sysfs reset: FLR), igbvf bound: the device's MSI-X
    # table is cleared, and Linux's restore (pci_restore_msi_state) writes
    # the messages back -- the only writes of them; igbvf's reset_prepare /
    # reset_done take the interface down and up around it (rings, interrupt
    # enables), no message. The interrupts go on, and traffic once the PF
    # answers the VF's reset (its link may take more than the 10 s waited).
    d, net, chip = VM2_VFS[VF1]
    before = msix_irqs(cmd(q, f"busybox grep {chip} /proc/interrupts; true"), chip)[1]
    rst = cmd(q, f"echo rm=$(cat {d}/reset_method); echo 1 > {d}/reset; echo reset=$?; {LINK_UP.format(d=d)}; "
                 f"busybox ping -c 5 -W 2 {net}.1; busybox sleep 3; busybox grep {chip} /proc/interrupts; true", 90)
    after, pong = msix_irqs(rst, chip)[1], ping_got(rst)
    assert re.search(r"^rm=flr$", rst, re.M) and re.search(r"^reset=0$", rst, re.M) and \
        after > before and pong and pong[1] >= 1, rst
    q.focus(1)
    prompt(q)
    held = cmd(q, ids)
    assert re.findall(r"^id=(\S+)$", held, re.M) == ["ffffffff"] * 2, held
    q.focus(2)
    prompt(q)
    q.send("busybox poweroff -f\n")
    q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
    q.focus(0)
    prompt(q)
    gone = [l for l in cmd(q, "/hsm_test 0 vmop pause 2; busybox sleep 1; /hsm_test 0 vmop destroy 2")
            .splitlines() if l.startswith("HSM: ")]
    assert gone == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], gone
    for d in ("2:10\\.2", "2:10\\.0"):
        assert re.search(rf"\[hv\] {name}: VM2: PCI {d} quiesced\n", q.transcript[mark:]), f"{d} not quiesced"
    # given back: lent again, both, by hand
    at, got = lend_both()
    assert got == both and at == VF_AT, (got, at)
    # VM1 turns the VFs off and unloads igb
    q.focus(1)
    prompt(q)
    off = cmd(q, f"{ids}; echo 0 > {VM1_IGB}/sriov_numvfs; echo vfs=$(cat {VM1_IGB}/sriov_numvfs); {ctl}; "
                 f"busybox ls -d {VM1_VF1} 2>/dev/null; busybox rmmod igb; echo rmmod=$?; "
                 f"busybox ls {VM1_IGB}/driver 2>/dev/null; echo end", 60)
    m = re.search(r"^ctl=([0-9a-f]{4})$", off, re.M)
    assert re.findall(r"^id=(\S+)$", off, re.M) == ["10ca8086"] * 2 and re.search(r"^vfs=0$", off, re.M) and m and \
        int(m[1], 16) & 9 == 0 and VM1_VF1 not in off and re.search(r"^rmmod=0\nend$", off, re.M), off
    bad = cmd(q, f"busybox dmesg | busybox grep -E '{FORBIDDEN}|WARNING:|BUG:|igb.*(error|fail)'; true").strip()
    assert bad == "", bad
    # VT-d and AMD-Vi log what they block (fault_drain, the AMD-Vi event
    # log); QEMU's AMD-Vi records no DMA fault (ADR-0043), only other events
    assert iommu_blocked(q.transcript[start:]) == [], iommu_blocked(q.transcript[start:])
    q.focus(0)
    prompt(q)
    return (f"SR-IOV with drivers: VM1's igb link up, sriov_numvfs 2; both VFs to one VM2 by hand: 2:10.2 at 0:9.0, "
            f"2:10.0 at 0:a.0; both lent to real-time VM2, /init in {boot:.0f} s: igbvf at 00:09.0 and 00:0a.0 link "
            f"up, 3 MSI-X vectors each ({irqs[0][1]} / {irqs[1][1]} interrupts, {iommu}), ping VM1's PF "
            f"{pings[0][1]}/{pings[0][0]} and {pings[1][1]}/{pings[1][0]}; reset by VM2 (FLR): 00:09.0 interrupts "
            f"{before} -> {after}, ping {pong[1]}/{pong[0]}; VM1 reads both all-ones meanwhile; "
            f"destroyed: quiesced, given back, lent again by hand; VM1 sriov_numvfs 0 (SR-IOV Control clear), "
            f"igb unloaded cleanly")


def self_test():
    ints = (" 25:          1          0   IO-APIC  17-fasteoi   virtio0\n"
            " 26:          0          5   IO-APIC  18-fasteoi   virtio1\n"
            " 27:          4          2   IO-APIC  19-fasteoi   virtio2\n"
            " 24:          3          1   IO-APIC  23-edge      hsm-upcall\n")
    vf = {0: (0xfe244000,), 3: (0xfe264000,)}
    vfa = {0: (0xfe244000, 8, 0x4000), 3: (0xfe264000, 8, 0x4000)}
    lent = ("x86: PCI 2:10.0 8086:10ca -> VM2\nx86:   BAR0 mem 0xfe244000 +0x4000\n"
            "x86:   BAR3 mem 0xfe264000 +0x4000\nx86:   seen by VM2 at 0:9.0\n")
    vfi = (" 24:          5          2  PCI-MSIX-0000:00:09.0    0-edge      eth0-rx-0\n"
            " 25:          0          7  PCI-MSIX-0000:00:09.0    1-edge      eth0-tx-0\n"
            " 26:          1          0  PCI-MSIX-0000:00:09.0    2-edge      eth0\n"
            " 27:          9          9  PCI-MSIX-0000:00:07.0    0-edge      e1000e_msix\n")
    assert msix_irqs(vfi, "PCI-MSIX-0000:00:09.0") == (3, 15)
    assert msix_cpus(vfi) == {0: (27, 9, 9)} and msix_cpus(vfi.replace("eth0-tx-0", "e1000e_msix")) == \
        {0: (27, 9, 9), 1: (25, 0, 7)}
    assert msix_cpus(vfi.replace("eth0-tx-0", "e1000e_msix").replace("1-edge", "1-level")) == {0: (27, 9, 9)}
    assert msix_raise(3) == "sh /tmp/mr 0x800000 1" and msix_raise(1, 3) == "sh /tmp/mr 0x200000 3"
    assert msix_irqs("", "PCI-MSIX-0000:00:09.0") == (0, 0)
    flt = ("[hv] VMX: VM2 power-off (S5) - stopping all vCPUs\n"
           "[hv] IOMMU: DMA blocked: dev 0x282 (VM2) write 0x7f000 (fault 3)\n"
           "[hv] VT-d: interrupt blocked: dev 0x248 handle 0x12 reason 0x22 (VM2, fault 1)\n")
    flt += ("[hv] IOMMU: DMA blocked: dev 0x283 (unassigned) read 0x1000 (fault 4)\n"
            "[hv] VT-d: fault records overflowed; some faults not reported\n"
            "[hv] AMD-Vi: event 2 dev 0x282 addr 0xfee00000 (unassigned, event 1)\n"
            "[hv] AMD-Vi: event log overflowed; later faults are not reported\n")
    assert iommu_blocked(flt) == flt.splitlines()[1:] and iommu_blocked(flt.splitlines()[0]) == []
    assert iommu_blocked("x86: AMD-Vi at 0xfed80000 (itself 0:1.0): on, every requester blocked\n") == []
    dma = "".join(f"[hv] IOMMU: DMA blocked: dev 0x30 (VM2) read 0x41000000 (fault {i})\n" for i in range(1, 8))
    dma8 = dma + "[hv] IOMMU: DMA blocked: dev 0x30 (VM2) read 0x41000000 (fault 8)\n"
    vfs = {0x200, VF0, VF1}
    assert iommu_budget_ok("", vfs) and iommu_budget_ok(dma, {0x30}) and \
        iommu_budget_ok(flt.split("[hv] VT-d: fault")[0], vfs | {0x248})
    # another requester's prints used up, held or released: these still print
    assert iommu_budget_ok(dma8, vfs) and iommu_budget_ok(dma8.replace("0x30 (VM2)", "0x30 (released)"), vfs)
    # one of these used up its own: held, released, or of another kind
    assert not iommu_budget_ok(dma8, {0x30}) and not iommu_budget_ok(dma8.replace("0x30", "0x280"), vfs)
    assert not iommu_budget_ok(dma8.replace("0x30 (VM2)", "0x282 (released)"), vfs)
    # the count of the requesters never assigned used up (QEMU 11.1.4 numbers
    # a root port's edu 0x0): fails, of any kind
    assert iommu_budget_ok(dma.replace("0x30 (VM2)", "0x0 (unassigned)"), vfs)
    assert not iommu_budget_ok(dma8.replace("0x30 (VM2)", "0x0 (unassigned)"), vfs)
    intr = "".join(f"[hv] VT-d: interrupt blocked: dev 0x282 handle 0x12 reason 0x22 (VM2, fault {i})\n"
                   for i in range(1, 9))
    assert not iommu_budget_ok(intr, vfs) and iommu_budget_ok(intr.replace("0x282", "0x248"), vfs)
    assert not iommu_budget_ok(intr.replace("0x282", "0x248").replace("(VM2,", "(unassigned,"), vfs)
    assert not iommu_budget_ok(dma.replace("IOMMU: DMA", "VT-d: interrupt") + flt.splitlines()[2] + "\n",
                               {0x30, 0x248})
    assert not iommu_budget_ok(intr.replace("VT-d: interrupt blocked: dev 0x282 handle 0x12 reason 0x22 (VM2,",
                                            "AMD-Vi: event 2 dev 0x200 addr 0xfee00000 (VM1,"), vfs)
    assert not iommu_budget_ok("[hv] VT-d: fault records overflowed; some faults not reported\n", vfs)
    assert not iommu_budget_ok("[hv] AMD-Vi: event log overflowed; later faults are not reported\n", set())
    pg = "PING 10.99.0.1 (10.99.0.1): 56 data bytes\n\n--- 10.99.0.1 ping statistics ---\n" \
         "3 packets transmitted, 2 packets received, 33% packet loss\n"
    assert ping_got(pg) == (3, 2) and ping_got("ping: sendto: Network unreachable\n") is None
    assert RT_DM_IGBVF.count("--pt 0x282") == 1 and RT_DM_IGBVF.count("--pt 0x280") == 1 and "dm8" in RT_DM_IGBVF
    two = (lent + lent.replace("2:10.0", "2:10.2").replace("BAR0 mem 0xfe244000", "BAR0 mem 0xfe248000")
           .replace("0:9.0", "0:a.0"))
    assert vfs_lent_at(two) == {0x280: "0:9.0", 0x282: "0:a.0"} and vfs_lent_at("") == {}
    assert vfs_lent_at(lent + lent.replace("0:9.0", "0:a.0")) == {0x280: "0:a.0"}      # the last
    assert vf_lent_ok(vf_lent(lent), vfa)
    assert not vf_lent_ok(vf_lent(lent + lent), vfa)                  # twice
    assert not vf_lent_ok(vf_lent(lent.replace("0:9.0", "0:9.2")), vfa)    # not function 0
    assert not vf_lent_ok(vf_lent(lent.replace("0xfe264000", "0xfe268000")), vfa)
    assert not vf_lent_ok(vf_lent(lent.replace("x86:   BAR3 mem 0xfe264000 +0x4000\n", "")), vfa)
    assert not vf_lent_ok(vf_lent(lent.replace("2:10.0", "2:10.2")), vfa)
    e = "[0.1] PCI: ECAM [mem 0xbff00000-0xbfffffff] reserved as E820 entry\n"
    ls = "00:09.0 Class 0200: 8086:10c9\n00:1e.0 Class 0880: 8086:25ab i6300ESB timer\n"
    w = "4096 16000000 00010010 0008 fe24400c 00000000 00000000 fe26400c 00000000 00000000".split()
    assert pf_view_ok(e, ls, w, vf)
    assert not pf_view_ok(e.replace("E820 entry", "ACPI motherboard resource"), ls, w, vf)
    assert not pf_view_ok(e.replace("bff", "b0f"), ls, w, vf)
    assert not pf_view_ok(e, ls.replace("00:09.0", "00:0a.0"), w, vf)
    assert not pf_view_ok(e, ls, ["256"] + w[1:], vf)                  # no extended space
    assert not pf_view_ok(e, ls, w[:1] + ["ffffffff"] + w[2:], vf)
    assert not pf_view_ok(e, ls, w[:3] + ["0007"] + w[4:], vf)
    assert not pf_view_ok(e, ls, w, {0: (0xfe248000,), 3: (0xfe264000,)})
    assert vf_slots(PCI_SLOT_PF, 0x80, 2, 8) == ["00:19.0", "00:1a.0"]
    assert vf_slots(PCI_SLOT_PF, 0x80, 1, 8) == ["00:19.0"]
    assert vf_slots(0xF8, 0x80, 2, 8) == []                          # past bus 0's devfns
    assert vf_seen(ls) == []
    assert vf_seen(ls + "00:19.0 Class 0200: 8086:10ca\n00:1a.0 Class 0200: 8086:10ca\n") == \
        ["00:19.0", "00:1a.0"]
    assert irq_counts(ints) == {(17, "virtio0"): 1, (18, "virtio1"): 5, (19, "virtio2"): 6}
    mx = (" 25:          0          0  PCI-MSIX-0000:00:01.0    0-edge      virtio0-config\n"
          " 26:          3          1  PCI-MSIX-0000:00:01.0    1-edge      virtio0-input\n"
          " 27:          2          0  PCI-MSIX-0000:00:01.0    2-edge      virtio0-output\n"
          " 28:          0          0  PCI-MSIX-0000:00:02.0    0-edge      virtio1-config\n"
          " 29:          7          9  PCI-MSIX-0000:00:02.0    1-edge      virtio1-req.0\n"
          " 30:          0          0  PCI-MSIX-0000:00:03.0    0-edge      virtio2-config\n"
          " 31:          4          0  PCI-MSIX-0000:00:03.0    1-edge      virtio2-input.0\n"
          " 32:          0          2  PCI-MSIX-0000:00:03.0    2-edge      virtio2-output.0\n")
    assert msix_counts(mx) == {"virtio0": ({"config", "input", "output"}, 6),
                               "virtio1": ({"config", "req.0"}, 16),
                               "virtio2": ({"config", "input.0", "output.0"}, 6)} and msix_ok(msix_counts(mx))
    assert irq_counts(mx) == {} and msix_counts(ints) == {} and not msix_ok({})
    assert msix_counts(mx.replace("00:02.0", "00:03.0", 1)) is None          # virtio1 off its slot
    assert not msix_ok(msix_counts(mx.replace("virtio1-req.0", "virtio1-config")))
    assert not msix_ok(msix_counts(mx.replace(" 29:          7          9  PCI-MSIX-0000:00:02.0", "")))
    assert not msix_ok(msix_counts(mx + " 33: 1 1 PCI-MSIX-0000:00:04.0 0-edge virtio3-config\n"))
    # the NIC on INTx: not all three on MSI-X
    mxi = mx.split(" 30:")[0] + " 30:          4          2   IO-APIC  19-fasteoi   virtio2\n"
    assert not msix_ok(msix_counts(mxi)) and irq_counts(mxi) == {(19, "virtio2"): 6}
    vs = (" 33:          0          0  PCI-MSIX-0000:00:04.0    0-edge      virtio3-config\n"
          " 34:          5          1  PCI-MSIX-0000:00:04.0    1-edge      virtio3-rx\n"
          " 35:          3          0  PCI-MSIX-0000:00:04.0    2-edge      virtio3-tx\n"
          " 36:          1          0  PCI-MSIX-0000:00:04.0    3-edge      virtio3-event\n")
    assert vhost_msix(mx + vs)["virtio3"] == ({"config", "rx", "tx", "event"}, 10)
    assert vhost_msix(mx) is None and vhost_msix(mxi + vs) is None
    assert msix_vec(mx + vs, "virtio2", "output.0") == 2 and msix_vec(mx + vs, "virtio3", "tx") == 3
    # every completion on queue 0's vector: the totals grow, tx's own stays 0
    q0 = mx.replace(" 32:          0          2", " 32:          0          0")
    assert msix_vec(q0, "virtio2", "output.0") == 0 and msix_vec(mx, "virtio2", "input") == 0
    assert vhost_msix(mx + vs.replace("PCI-MSIX-0000:00:04.0    3-edge      virtio3-event",
                                      "PCI-MSIX-0000:00:04.0    3-edge      virtio4-event")) is None
    assert all("--virtio-" not in d for d in (DM, DM_VHOST, SHARE_DM))      # MSI-X: the default
    good = ("00000000-00000fff : Reserved\n00001000-0009fbff : System RAM\n"
            "0009fc00-000fffff : Reserved\n"
            "00100000-07ffffff : System RAM\n  01000000-01ffffff : Kernel code\n"
            "c0000000-febfffff : PCI Bus 0000:00\n  c0000000-c0003fff : 0000:00:01.0\n"
            "    c0000000-c0003fff : virtio-pci-modern\n  c0004000-c0004fff : 0000:00:01.0\n"
            "  c0008000-c000bfff : 0000:00:02.0\n  c000c000-c000cfff : 0000:00:02.0\n"
            "  c0010000-c0013fff : 0000:00:03.0\n  c0014000-c0014fff : 0000:00:03.0\n"
            "  febff000-febff00f : 0000:00:1e.0\n    febff000-febff00f : i6300ESB timer\n"
            "fec00000-fec003ff : IOAPIC 0\n")
    assert iomem_ok(good)
    assert not iomem_ok(good + "08000000-0fffffff : System RAM\n")
    assert not iomem_ok(good.replace("PCI Bus 0000:00", "PCI Bus 0000:01"))
    assert not iomem_ok(good.replace("0009fc00-000fffff : Reserved", "0009fc00-000fffff : System RAM"))
    assert not iomem_ok(good.replace("  c0004000-c0004fff : 0000:00:01.0\n", ""))   # no MSI-X BAR
    assert not iomem_ok(good.replace("  c000c000-c000cfff : 0000:00:02.0\n", ""))
    assert not iomem_ok(good.replace("  c0010000-c0013fff : 0000:00:03.0\n", ""))
    assert not iomem_ok(good.replace("  c0014000-c0014fff : 0000:00:03.0\n", ""))   # NIC: no MSI-X BAR
    k = ("[   20.1] hsm: vm2 ioeventfd 0xc0013000/2 data 0x0 signalled 0\n"
         "[   20.1] hsm: vm2 ioeventfd 0xc0013004/2 data 0x1 signalled 3\n"
         "[   70.7] hsm: vm2 ioeventfd 0xc0013000/2 data 0x0 signalled 12\n"
         "[   70.7] hsm: vm2 ioeventfd 0xc0013004/2 data 0x1 signalled 19\n"
         "[   70.7] hsm: vm2 irqfd line 19 injected 0\n")
    assert hsm_eventfds(k) == (NIC_DOORBELLS, 34, [0])
    assert hsm_eventfds(k.replace("0xc0013004/2 data 0x1", "0xc0013004/2 data 0x0"))[0] != NIC_DOORBELLS
    # user space: the DM read 25 of the 34 signals; vhost: none, vhost's;
    # either way no interrupt on the irqfd (MSI-X).
    dm_us = "dm: vm2 net notify io_req 0 ioeventfd 25 irqfd 0\ndm: vm2 stopped, io_req 6273 unhandled 0 hsm 6307\n"
    dm_vh = "dm: vm2 net notify io_req 0 ioeventfd 0 irqfd 0\ndm: vm2 stopped, io_req 6273 unhandled 0 hsm 6307\n"
    assert eventfds_check(dm_us, k, False)[2] == 34 and eventfds_check(dm_vh, k, True)[2] == 34

    def refused(dm, kk, vhost):
        try:
            eventfds_check(dm, kk, vhost)
        except AssertionError:
            return True
        return False
    assert refused(dm_us, k, True)                                      # the DM read kicks: not vhost's
    assert refused(dm_vh, k, False)                                     # nothing read without vhost
    assert refused(dm_us.replace("ioeventfd 25", "ioeventfd 35"), k, False)    # more than signalled
    assert refused(dm_vh, k.replace("injected 0", "injected 37"), True)        # the line, not MSI-X
    assert refused(dm_vh.replace("irqfd 0", "irqfd 37"), k, True)
    assert refused(dm_vh, k.replace("[   70.7] hsm: vm2 irqfd line 19 injected 0\n", ""), True)   # no irqfd
    assert refused(dm_vh.replace("hsm 6307", "hsm 6308"), k, True)             # hsm != io_req + 34
    assert refused(dm_vh, k.replace("signalled 19", "signalled 20"), True)
    # the NIC on INTx for a while: the DM wrote the irqfd 37 times, the HSM
    # injected 30 (coalesced); MSI-X alone refuses that, INTx wants it.
    k_ix, dm_ix = k.replace("injected 0", "injected 30"), dm_vh.replace("irqfd 0", "irqfd 37")

    def refused_ix(dm, kk):
        try:
            eventfds_check(dm, kk, True, intx=True)
        except AssertionError:
            return True
        return False
    assert eventfds_check(dm_ix, k_ix, True, intx=True)[2] == 34 and refused(dm_ix, k_ix, True)
    assert refused_ix(dm_vh, k)                                         # no INTx at all
    assert refused_ix(dm_ix, k)                                         # nothing injected
    assert refused_ix(dm_ix, k.replace("injected 0", "injected 38"))    # injected > irqfd
    assert refused_ix(dm_ix, k_ix.replace("[   70.7] hsm: vm2 irqfd line 19 injected 30\n", ""))
    # with the socket device its three doorbells are VM2's too
    kv = k + "".join(f"[   70.7] hsm: vm2 ioeventfd {a} data {d} signalled 0\n" for a, d in sorted(VSOCK_DOORBELLS))
    assert refused(dm_vh, kv, True) and eventfds_check(dm_vh, kv, True, NIC_DOORBELLS | VSOCK_DOORBELLS)[2] == 34
    assert refused(dm_vh + "dm: virtio-net doorbell ioeventfds on at 0xc0010000: No space left\n", k, True)
    assert refused(dm_vh, k.replace("0xc0013004/2 data 0x1", "0xc0013004/2 data 0x0"), True)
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
    assert edu_cpus(dma) == (3, 1) and edu_cpus(msi) == (0, 4)
    try:
        edu_cpus(dma.replace("fasteoi", "edge"))
    except AssertionError:
        pass
    else:
        raise AssertionError("edu_cpus took an edge IO-APIC row")
    line = ("[hv] PCI: 2:0.0 VF BAR{} {}, 8 x 0x4000, in 0:9.0's window 0xfe200000-0xfe3fffff "
            "used to 0xfe234000: {}\n")
    vf = vf_bars(line.format(0, "0xfe240000", "placed") + line.format(3, "0xfe260000", "placed"))
    assert vf == {0: (0xfe240000, 8, 0x4000, 0xfe200000, 0xfe3fffff, 0xfe234000),
                  3: (0xfe260000, 8, 0x4000, 0xfe200000, 0xfe3fffff, 0xfe234000)} and vf_bars_ok(vf), vf
    for b0, b3 in (("0xfe240000", "0xfe250000"),      # overlapping
                   ("0xfe3f0000", "0xfe260000"),      # past the window
                   ("0xfe242000", "0xfe260000"),      # unaligned
                   ("0xfe230000", "0xfe260000")):     # below what the window held
        assert not vf_bars_ok(vf_bars(line.format(0, b0, "placed") + line.format(3, b3, "placed"))), (b0, b3)
    # a kept one (the firmware's) is not matched: the gate wants both placed
    assert sorted(vf_bars(line.format(0, "0xfe240000", "kept") + line.format(3, "0xfe260000", "placed"))) == [3]
    mem = "".join(f"mem cpu{c} on {c} runs 12 bad 0\n" for c in range(4))
    assert mem_ok("x\n" + mem, 4) == {0: 12, 1: 12, 2: 12, 3: 12}
    assert mem_ok(mem.replace("runs 12 bad 0\nmem cpu3", "runs 12 bad 1\nmem cpu3"), 4) is None
    assert mem_ok(mem.replace("cpu3 on 3", "cpu3 on 1"), 4) is None         # not where pinned
    assert mem_ok(mem.replace("mem cpu3 on 3 runs 12", "mem cpu3 on 3 runs 1"), 4) is None
    assert mem_ok(mem.replace("mem cpu3 on 3 runs 12 bad 0\n", ""), 4) is None
    assert mem_ok(mem, 3) is None
    print("x86 DM parser self-test PASS")


def edu_rw(q, val, edu=EDU):
    """VM2 reads the edu's ID through configuration space, then its BAR0: the
    identification register and the liveness one (it answers ~val)."""
    out = cmd(q, f"busybox od -An -tx4 -N4 {edu}/config; /resource_peek {edu}/resource0 4 0; "
                 f"/resource_peek {edu}/resource0 4 4 {val:#x}; /resource_peek {edu}/resource0 4 4").split()
    assert out == ["11e81234", "0x10000ed", f"{~val & 0xffffffff:#x}"], out
    return out


def vm2_shell(q, t0, prefix, cpus=2):
    """Wait for VM2's /init (with `cpus` CPUs), take the focus, quiet its
    printk; seconds to /init.

    `prefix` is "[vm2] " unless VM2 already has the focus (its reboot)."""
    guest_up(q, cpus, 180, re.escape(prefix))
    secs = time.monotonic() - t0
    q.focus(2)
    prompt(q)
    cmd(q, "busybox dmesg -n 1")
    # The focus is VM2's; the DM gave it its own id and kept PCI on.
    cl = cmd(q, "cat /proc/cmdline").split()
    assert "hv.vm=2" in cl and "pci=off" not in cl, cl
    return secs


def mem_ok(text, cpus):
    """The checkers' lines (MEMCHK): each CPU's, run on it, two copies at
    least, none bad. The per-CPU runs."""
    got = re.findall(r"^mem cpu(\d+) on (\d+) runs (\d+) bad (\d+)$", text, re.M)
    want = [str(c) for c in range(cpus)]
    if sorted(c for c, *_ in got) != want or any(c != on or b != "0" or int(n) < 2
                                                  for c, on, n, b in got):
        return None
    return {int(c): int(n) for c, _, n, _ in got}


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


def vm2_net(q, kib=256, tap=True):
    """VM2's eth0, the DM's virtio-net on slot 3 (INTA, GSI 19), and the
    Service VM's tap0, as on arm64: each pings the other, then `kib` KiB go
    each way over TCP (busybox nc) and arrive whole. tap=False: tap0 is up
    already (VM2 rebooted, the DM kept it)."""
    q.focus(0)
    if tap:
        up0 = cmd(q, "busybox ip link set tap0 up && busybox ip addr add 10.0.2.1/24 dev tap0 "
                     "&& echo tap0-ok || cat /tmp/dm2.log")
        assert "tap0-ok" in up0, up0
    q.focus(2)
    png2 = cmd(q, "busybox ip addr add 10.0.2.2/24 dev eth0 && busybox ip link set eth0 up && "
                  "busybox ping -c 3 -W 3 10.0.2.1", 40)
    assert "3 packets transmitted, 3 packets received" in png2, png2
    q.focus(0)
    png0 = cmd(q, "busybox ping -c 3 -W 3 10.0.2.2", 40)
    assert "3 packets transmitted, 3 packets received" in png0, png0
    # VM2 -> VM0: random bytes; the listener's stdin is empty,
    # so each side half-closes and both nc exit at the sender's EOF.
    cmd(q, "busybox nc -l -p 5001 < /dev/null > /tmp/from2 & echo $! > /tmp/nc0.pid")
    q.focus(2)
    up = cmd(q, f"busybox dd if=/dev/urandom of=/tmp/to0 bs=1024 count={kib} 2>/dev/null && "
                "busybox nc -w 10 10.0.2.1 5001 < /tmp/to0; echo rc=$?; busybox md5sum /tmp/to0", 60).split()
    assert up[0] == "rc=0", up      # else the listener never ends: no wait on it
    q.focus(0)
    got0 = cmd(q, "wait $(cat /tmp/nc0.pid); busybox md5sum /tmp/from2; busybox wc -c < /tmp/from2", 30).split()
    # VM0 -> VM2, the same the other way.
    q.focus(2)
    cmd(q, "busybox nc -l -p 5002 < /dev/null > /tmp/from0 & echo $! > /tmp/nc2.pid")
    q.focus(0)
    down = cmd(q, f"busybox dd if=/dev/urandom of=/tmp/to2 bs=1024 count={kib} 2>/dev/null && "
                  "busybox nc -w 10 10.0.2.2 5002 < /tmp/to2; echo rc=$?; busybox md5sum /tmp/to2", 60).split()
    assert down[0] == "rc=0", down
    q.focus(2)
    got2 = cmd(q, "wait $(cat /tmp/nc2.pid); busybox md5sum /tmp/from0; busybox wc -c < /tmp/from0", 30).split()
    assert got0[0] == up[1] and got0[2] == str(kib * 1024), (up, got0)
    assert got2[0] == down[1] and got2[2] == str(kib * 1024), (down, got2)
    return f"ping 3/3 both ways over virtio-net (00:03.0) and tap0; {kib} KiB each way by nc, md5 {up[1][:8]} / {down[1][:8]}"


def two_disks(q, name, intx):
    """VM2 with two disks, on MSI-X or INTx: both written at once, one's
    driver unbound and bound while the other works, a reboot."""
    def ints():
        text = cmd(q, "cat /proc/interrupts")
        m = {d: n for (_, d), n in irq_counts(text).items()} if intx else \
            {d: n for d, (_, n) in msix_counts(text).items()}
        assert set(m) == VM2_VIRTIO and (msix_counts(text) if intx else irq_counts(text)) == {}, text
        return m

    def sums(files):
        out = cmd(q, f"echo 3 > /proc/sys/vm/drop_caches; busybox md5sum {files}", 60)
        return [l.split()[0] for l in out.splitlines()]

    mount = ("busybox mkdir -p /mnt /b && busybox mount -t ext2 /dev/vda /mnt && "
             "busybox mount -t ext2 /dev/vdb /b")
    out = cmd(q, "for d in a:4096 b:5120; do f=/tmp/vd${d%:*}.img; "
                 "busybox dd if=/dev/zero of=$f bs=1024 count=${d#*:} 2>/dev/null && "
                 "busybox mke2fs -F $f >/dev/null 2>&1; echo rc=$?; done")
    assert out.split() == ["rc=0"] * 2, out
    dm = DM_DISKS.replace("--vcon", "--vcon --virtio-intx") if intx else DM_DISKS
    t0 = time.monotonic()
    try:
        dm_launch(q, name, dm)
    except TimeoutError:
        raise AssertionError(cmd(q, "cat /tmp/dm10.log")) from None
    vm2_shell(q, t0, "[vm2] ")
    ids = cmd(q, "for d in a b; do cat /sys/block/vd$d/size /sys/block/vd$d/serial; echo; done").split()
    assert ids == ["8192", "hyper-vblk", "10240", "hyper-vblk1"], ids
    before = ints()
    cmd(q, f"{mount} && for d in a b; do busybox dd if=/dev/urandom of=/tmp/f$d bs=1024 count=1024 2>/dev/null; "
           "echo hyper-disk-$d > /tmp/who$d; done; "
           "(busybox cp /tmp/fa /tmp/whoa /mnt/ && busybox fsync /mnt/fa) & "
           "(busybox cp /tmp/fb /tmp/whob /b/ && busybox fsync /b/fb) & wait; busybox sync", 60)
    want = sums("/tmp/fa /tmp/fb")
    assert want[0] != want[1] and sums("/mnt/fa /b/fb") == want, want
    after = ints()
    assert all(after[d] > before[d] for d in ("virtio1", "virtio2")), (before, after)
    # disk B's driver unbound and bound, disk A copied and compared meanwhile
    cmd(q, "( (n=0; while [ ! -e /tmp/stop ]; do busybox cp /tmp/fa /mnt/n && busybox fsync /mnt/n && "
           "echo 3 > /proc/sys/vm/drop_caches && busybox cmp /tmp/fa /mnt/n || echo bad; n=$((n+1)); "
           "echo $n; done; echo end) > /tmp/io 2>&1 &)")
    for _ in range(3):
        n = len(cmd(q, "cat /tmp/io").split())
        cmd(q, "busybox umount /b && cd /sys/bus/virtio/drivers/virtio_blk && echo virtio2 > unbind && "
               "[ ! -e /sys/block/vdb ] && echo virtio2 > bind && cd / && busybox mount -t ext2 /dev/vdb /b && "
               "busybox cmp /tmp/fb /b/fb", 60)
        end = time.monotonic() + 60
        while len(cmd(q, "cat /tmp/io").split()) < n + 2:
            assert time.monotonic() < end, "disk A stopped with disk B's driver"
    io = cmd(q, "busybox touch /tmp/stop; while ! busybox grep -q end /tmp/io; do busybox sleep 1; done; cat /tmp/io", 60)
    assert "bad" not in io and len(io.split()) > 6, io
    cmd(q, "busybox umount /mnt /b")
    t1 = time.monotonic()
    q.send("busybox reboot -f\n")
    q.wait(rf"\[hv\] {name}: VM2 reset \(port 0xcf9\) - stopping all vCPUs\n", 30)
    vm2_shell(q, t1, "")
    cmd(q, mount)
    assert sums("/mnt/fa /b/fb") == want, "the disks after a reboot"
    cmd(q, "busybox umount /mnt /b")
    q.send("busybox poweroff -f\n")
    q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
    q.focus(0)
    prompt(q)
    log = cmd(q, "p=$(cat /tmp/dm10.pid); wait $p; echo rc=$?; cat /tmp/dm10.log; "
                 "for d in a b; do for w in a b; do busybox grep -q hyper-disk-$w /tmp/vd$d.img && echo own $d $w; done; done; true", 30)
    vd = re.findall(r"^dm: vm2 vd([ab]) reads ([1-9]\d*) writes ([1-9]\d*) flushes ([1-9]\d*) errors 0$", log, re.M)
    assert log.startswith("rc=0") and [v[0] for v in vd] == ["a", "b"] and \
        re.findall(r"^own (.*)$", log, re.M) == ["a a", "b b"], log
    # one file as both disks: refused before VM2 starts, and VM2 is gone
    twice = dm_says(cmd(q, "hyper-dm --vmid 2 --kernel /guest/bzImage --vblk /tmp/vda.img --vblk /tmp/vda.img; echo rc=$?"))
    assert "dm: vm2 disk /tmp/vda.img: Device or resource busy" in twice and twice[-1] == "rc=1", twice
    topology(q, "on")
    q.focus(0)
    prompt(q)
    print(f"VM2 with two disks ({'INTx' if intx else 'MSI-X'}): sizes, serials and data each its own; interrupts "
          f"{after['virtio1'] - before['virtio1']} and {after['virtio2'] - before['virtio2']}; B's driver unbound 3 "
          f"times, A did {len(io.split()) - 1} copies; intact after a reboot; one file as both refused", flush=True)


def pi_sent():
    """The hypervisor's count of posted-interrupt notifications sent, per pCPU,
    from its memory: with posted interrupts off it prints none."""
    nm = subprocess.run(["nm", os.environ["X86_HV_ELF"]], capture_output=True, text=True, check=True).stdout
    addr = re.search(r"^([0-9a-f]+) \w x86_pi_sent$", nm, re.M)[1]
    out = monitor(f"xp /4wd 0x{addr}")
    sent = [int(x) for line in re.findall(rf"^0*{addr.lstrip('0')}:(.*)$", out, re.M) for x in line.split()]
    assert len(sent) == 4, out
    return sent


def run(log, vmx=False, off=()):
    name = "VMX" if vmx else "SVM"
    on = apicv_layers(off)
    posted = vmx and APICV[2] in on
    q = Qemu(log, qemu_argv(pt=True, vmx=vmx, off=off), dict(os.environ))
    try:
        q.wait(r"^\[hv\] vuart: .* registered\n", 30)
        # q35's MCFG: the igb's SR-IOV capability (0x160) read through the
        # ECAM; the igb is VM1's
        assert "x86: PCI ECAM at 0xb0000000, buses 0-255\n" in q.transcript, "no ECAM"
        assert apicv_on(name, q.transcript, on), f"VMX on: not exactly {on}"
        assert re.search(r"PCI: 2:0\.0 SR-IOV, 8 VFs\n", q.transcript), "igb's SR-IOV not found"
        vf = vf_bars(q.transcript)
        assert sorted(vf) == [0, 3] and vf_bars_ok(vf), vf
        pf = vm1_pf(q, vf)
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
        # VM2's vCPU1 has pCPU3 to itself: offline, it blocks, and only the
        # INIT's wake brings it to its park (VM1's shares pCPU1 with VM0's).
        cpu_hotplug(q, name, 2)
        iomem = cmd(q, "cat /proc/iomem")
        assert iomem_ok(iomem), iomem
        lspci = sorted(cmd(q, "busybox lspci -k").strip().splitlines())   # sysfs order
        assert lspci == LSPCI, lspci
        bad = cmd(q, f"busybox dmesg | busybox grep -E '{FORBIDDEN}'; true").strip()
        assert bad == "", bad
        rtc = vm2_rtc(q)
        init = re.search(r"\[\s*([\d.]+)\] Run /init", cmd(q, "busybox dmesg | busybox grep 'Run /init'"))
        assert init, "no 'Run /init' in VM2's dmesg"
        # MSI-X at run time: the console's, the disk's and the NIC's
        # vectors count up while they work; no virtio line on the IO-APIC.
        ints = cmd(q, "cat /proc/interrupts")
        before, mbefore = irq_counts(ints), msix_counts(ints)
        assert before == {} and msix_ok(mbefore), ints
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
        net = vm2_net(q)
        ints = cmd(q, "cat /proc/interrupts")
        after, mafter = irq_counts(ints), msix_counts(ints)
        assert after == {} and msix_ok(mafter) and \
            all(mafter[d][1] > mbefore[d][1] for d in mbefore), (mbefore, ints)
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
        ints = msix_counts(cmd(q, "cat /proc/interrupts"))
        assert msix_ok(ints) and ints["virtio0"][1] > 0 and ints["virtio1"][1] > 0, ints
        # poweroff: the DM destroys VM2 and exits 0.
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        ipis = ipi_counts(name, q.transcript, posted)
        assert ipis, "no IPI counters" + (", no notification sent or most taken in the host"
                                          if posted else ", or posted interrupts counted" if vmx else "")
        print("IPIs per pCPU (kicks, ticks, posted sent, host): " +
              ", ".join(f"pCPU{c} {v}" for c, v in sorted(ipis.items())), flush=True)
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
             "virtio-console: ring features indirect_desc 1 event_idx 1",
             "virtio-net: ring features indirect_desc 1 event_idx 1"}, dm
        # frames both ways through the DM: three pings each way, at least.
        nic = re.search(r"^dm: vm2 net tx (\d+) rx (\d+) dropped 0$", dm, re.M)
        assert nic and int(nic.group(1)) >= 6 and int(nic.group(2)) >= 6, dm
        io, kick, sig = vm2_eventfds(q, dm, vhost=False)
        print(f"VM2: /init {boot1:.0f} s after the DM's start ({'KVM' if vmx else 'TCG'}), at "
              f"{float(init.group(1)):.1f} s on its clock; 2 CPUs; /proc/iomem as the DM's layout; "
              f"lspci host bridge + virtio console, disk, NIC; {rtc}", flush=True)
        print(f"VM2: MSI-X console/disk/NIC {mbefore['virtio0'][1]}/{mbefore['virtio1'][1]}/"
              f"{mbefore['virtio2'][1]} -> {mafter['virtio0'][1]}/{mafter['virtio1'][1]}/{mafter['virtio2'][1]} "
              f"({'; '.join(', '.join(sorted(mafter[d][0])) for d in sorted(VM2_VIRTIO))}); "
              f"hvc0 echo; ext2 copy intact "
              f"after remount and reboot; {vda.group(0)[4:]}", flush=True)
        print(f"VM2: {net}; {nic.group(0)[4:]}", flush=True)
        print(f"VM2: 'i6300ESB timer' bound to the hypervisor's 00:1e.0 (BAR febff000), "
              f"/dev/watchdog0; kicked 8 s against 4 s, no reset; kicks stopped -> hypervisor "
              f"reset in {took:.1f} s, DM reset and reloaded it, /init again in {boot_wd:.0f} s",
              flush=True)
        print(f"VM2: reboot -> DM reset, reloaded, /init again in {boot2:.0f} s; poweroff -> "
              f"destroyed, DM exit 0; {io.group(0)[4:]} ({sig} NIC doorbells in the HSM); "
              f"{kick.group(0)[4:]}", flush=True)
        # As on arm64: a SIGKILLed DM leaves VM2 running on its pinned RAM;
        # a port access of VM2's (CF8, the dead DM's PCI bus) then blocks
        # its vCPU, and `--reclaim` serves it and destroys VM2.
        t6 = time.monotonic()
        dm_launch(q, name, "hyper-dm --vmid 2 --kernel /guest/bzImage --ramdisk /guest/initramfs.cpio.gz "
                           "> /tmp/dmr.log 2>&1 & echo $! > /tmp/dmr.pid")
        vm2_shell(q, t6, "[vm2] ")
        q.focus(0)
        prompt(q)
        busy = dm_says(cmd(q, "hyper-dm --vmid 2 --reclaim; echo rc=$?"))
        assert busy == ["dm: vm2 reclaim: its device model is still running", "rc=1"], busy

        def mem_free():
            return int(re.search(r"^MemFree:\s+(\d+) kB$", cmd(q, "cat /proc/meminfo"), re.M).group(1))
        kill = dm_says(cmd(q, "kill -9 $(cat /tmp/dmr.pid); wait $(cat /tmp/dmr.pid); echo rc=$?"))
        assert kill == ["rc=137"], kill
        killed = mem_free()
        q.focus(2)
        prompt(q)
        q.send("busybox od -An -tx4 -N4 /sys/bus/pci/devices/0000:00:00.0/config &\n")
        end = time.monotonic() + 15
        while not blocked_io(sched := hv_sched(q)):
            assert time.monotonic() < end, sched
            time.sleep(1)
        q.focus(0)
        prompt(q)
        rec = dm_says(cmd(q, "hyper-dm --vmid 2 --reclaim; echo rc=$?", 60))
        assert rec[0].startswith("dm: vm2 attached, ABI ") and \
            any(re.fullmatch(r"dm: vm2 unhandled (?:read|write) port 0xcf[8c] size 4", l) for l in rec) and \
            "dm: vm2 destroyed" in rec and rec[-1] == "rc=0", rec
        back = mem_free() - killed
        assert back >= 120 * 1024, f"VM2's RAM not back: MemFree +{back} kB"
        topology(q, "on")               # VM2 EMPTY again; the next launch below reuses it
        q.focus(0)
        prompt(q)
        print(f"SIGKILLed DM: vCPU 2.{blocked_io(sched)[0]} BLOCKED_IO on a CF8/CFC access; --reclaim "
              f"refused with the DM alive, then served it and destroyed VM2: MemFree +{back // 1024} MB",
              flush=True)
        for intx in (False, True):
            two_disks(q, name, intx)
        # vhost-net: VM2 again, its NIC on the Service VM's vhost-net. The
        # frames are vhost's, and so are the kicks (the HSM's ioeventfds);
        # the DM only turns each ring's completions into that ring's MSI-X
        # vector.
        t5 = time.monotonic()
        try:
            dm_launch(q, name, DM_VHOST)
        except TimeoutError:
            raise AssertionError(cmd(q, "cat /tmp/dm3.log")) from None
        boot_vh = vm2_shell(q, t5, "[vm2] ")
        nic0 = vhost_msix(cmd(q, "cat /proc/interrupts"))
        net_vh = vm2_net(q)
        pi = cmd(q, "cat /proc/interrupts")
        nic1 = vhost_msix(pi)
        # vhost's tx completions on the NIC's own tx vector, not only on rx
        assert nic0 and nic1 and nic1["virtio2"][1] > nic0["virtio2"][1] and \
            msix_vec(pi, "virtio2", "output.0") > 0, (nic0, nic1, pi)
        # The socket device: 64 KiB echoed each way between the Service VM
        # (CID 2) and VM2 (CID 3), as on arm64, a vector for its
        # configuration and each of its three queues.
        q.focus(0)
        cmd(q, "(/vsock_echo listen 5000 > /tmp/vse0 2>&1 &)")
        q.focus(2)
        vs2 = cmd(q, "busybox sleep 1; /vsock_echo send 2 5000 65536", 60)
        assert vs2.strip().endswith("vsock_echo: 65536 bytes echoed"), vs2
        cmd(q, "(/vsock_echo listen 5001 > /tmp/vse2 2>&1 &)")
        q.focus(0)
        vs0 = cmd(q, "busybox sleep 1; /vsock_echo send 3 5001 65536", 60)
        assert vs0.strip().endswith("vsock_echo: 65536 bytes echoed"), vs0
        q.focus(2)
        pi = cmd(q, "cat /proc/interrupts")
        vsm = vhost_msix(pi)
        assert vsm and vsm["virtio3"][0] == {"config", "rx", "tx", "event"} and \
            vsm["virtio3"][1] > nic1["virtio3"][1] and msix_vec(pi, "virtio3", "tx") > 0, (nic1, vsm, pi)
        vsi = vsm["virtio3"][1]
        # a reset with vhost running: the DM stops vhost and resets the
        # rings (virtio_reset_all), VM2's driver starts it again; the
        # NIC and its vectors work after the reboot.
        t6 = time.monotonic()
        q.send("busybox reboot -f\n")
        q.wait(rf"\[hv\] {name}: VM2 reset \(port 0xcf9\) - stopping all vCPUs\n", 30)
        boot_vh2 = vm2_shell(q, t6, "")
        nic2 = vhost_msix(cmd(q, "cat /proc/interrupts"))
        net_vh2 = vm2_net(q, kib=64, tap=False)
        nic3 = vhost_msix(cmd(q, "cat /proc/interrupts"))
        assert nic2 and nic3 and nic3["virtio2"][1] > nic2["virtio2"][1], (nic2, nic3)
        # INTx with vhost: the NIC's and the socket device's next driver
        # without MSI or MSI-X (msi_bus 0), so Linux falls back to INTA --
        # vhost's ring calls raising the line through the DM's LEVEL irqfd.
        flip = cmd(q, "for d in 0000:00:03.0 0000:00:04.0; do "
                      "echo $d > /sys/bus/pci/drivers/virtio-pci/unbind && "
                      "echo 0 > /sys/bus/pci/devices/$d/msi_bus && "
                      "echo $d > /sys/bus/pci/drivers/virtio-pci/bind; done; "
                      "busybox sleep 2; cat /proc/interrupts", 60)
        ix0 = irq_counts(flip)
        assert set(ix0) == {(19, "virtio2"), (16, "virtio3")} and \
            msix_ok(msix_counts(flip), {"virtio0", "virtio1"}), flip
        png = cmd(q, "busybox ip addr add 10.0.2.2/24 dev eth0 && busybox ip link set eth0 up && "
                     "busybox ping -c 3 -W 3 10.0.2.1", 40)
        assert "3 packets transmitted, 3 packets received" in png, png
        q.focus(0)
        cmd(q, "(/vsock_echo listen 5003 > /tmp/vse3 2>&1 &)")
        q.focus(2)
        vs3 = cmd(q, "busybox sleep 1; /vsock_echo send 2 5003 65536", 60)
        assert vs3.strip().endswith("vsock_echo: 65536 bytes echoed"), vs3
        ix1 = irq_counts(cmd(q, "cat /proc/interrupts"))
        assert set(ix1) == set(ix0) and all(ix1[g] > ix0[g] for g in ix0), (ix0, ix1)
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        prompt(q)
        dmv = cmd(q, "p=$(cat /tmp/dm3.pid); wait $p; echo rc=$?; cat /tmp/dm3.log", 30)
        lv = [l for l in dmv.splitlines() if l.startswith("dm: ") or l.startswith("rc=")]
        assert lv[0] == "rc=0" and "dm: vm2 nic tap0 on vhost-net" in lv and \
            "dm: vm2 net tx 0 rx 0 dropped 0" in lv and lv[-1].startswith("dm: vm2 stopped, ") and \
            "dm: vm2 destroyed" in lv and "virtio-net: vhost-net" not in dmv, dmv
        started = [l for l in lv if l.startswith("dm: vm2 started, kernel ")]
        assert len(started) == 2 and len(set(started)) == 1 and \
            lv.count("dm: vm2 reset by the guest") == 1, dmv
        # vhost-net has both ring features, so the NIC offered and got them.
        assert set(re.findall(r"^.* ring features .*$", dmv, re.M)) == \
            {"virtio-blk: ring features indirect_desc 1 event_idx 1",
             "virtio-console: ring features indirect_desc 1 event_idx 1",
             "virtio-net: ring features indirect_desc 1 event_idx 1"}, dmv
        # no failed vhost-vsock start, before the reboot or after it
        assert "dm: vm2 vsock cid 3 on vhost-vsock" in lv and "virtio-vsock: vhost-vsock" not in dmv, dmv
        # its rx and tx rings are vhost's; the DM serves the event queue
        # and raises the device's interrupts: MSI-X, then on the irqfd once
        # on INTx.
        vk = [re.fullmatch(r"dm: vm2 vsock notify io_req 0 ioeventfd (\d+) irqfd (\d+)", l) for l in lv]
        vk = [(int(m.group(1)), int(m.group(2))) for m in vk if m]
        assert len(vk) == 1 and vk[0][1] > 0, dmv
        iov, kickv, sigv = vm2_eventfds(q, dmv, vhost=True, doorbells=NIC_DOORBELLS | VSOCK_DOORBELLS,
                                        intx=True)
        print(f"VM2 on vhost-net: /init in {boot_vh:.0f} s; {net_vh}; NIC MSI-X {nic0['virtio2'][1]} -> "
              f"{nic1['virtio2'][1]}; reboot -> /init again in {boot_vh2:.0f} s, {net_vh2}, NIC MSI-X "
              f"{nic2['virtio2'][1]} -> {nic3['virtio2'][1]}; DM moved 0 frames, read 0 kicks, "
              f"{kickv.group(2)} irqfd interrupts; {iov.group(0)[4:]} ({sigv} NIC and socket doorbells "
              f"in the HSM)", flush=True)
        print(f"VM2 on vhost, msi_bus 0 and rebound: NIC INTx (GSI 19) {ix0[(19, 'virtio2')]} -> "
              f"{ix1[(19, 'virtio2')]}, ping 3/3; socket device INTx (GSI 16) {ix0[(16, 'virtio3')]} -> "
              f"{ix1[(16, 'virtio3')]}, 64 KiB echoed", flush=True)
        print(f"VM2 on vhost-vsock: 64 KiB echoed each way, CID 3 <-> 2; MSI-X "
              f"({', '.join(sorted(vsm['virtio3'][0]))}) {vsi}; DM: {vk[0][0]} event-queue kicks, "
              f"{vk[0][1]} irqfd interrupts", flush=True)
        # VM2 with four vCPUs on pCPUs 2,3,2,3: siblings take turns on a
        # pCPU, as on arm64. All four come up (the DM's MADT has as many
        # CPUs as --cpu_affinity names), each runs a pinned checker while
        # the others do, and CPU2 -- pCPU2's second vCPU -- goes offline
        # and online once.
        mark = len(q.transcript)
        t7 = time.monotonic()
        dm_launch(q, name, SHARE_DM)
        boot_sh = vm2_shell(q, t7, "[vm2] ", cpus=4)
        assert cmd(q, "cat /sys/devices/system/cpu/online").strip() == "0-3"
        cmd(q, f"echo {base64.b64encode(MEMCHK.encode()).decode()} | busybox base64 -d > /tmp/memchk")
        mem = cmd(q, "for c in 0 1 2 3; do busybox taskset -c $c sh /tmp/memchk $c 10 > /tmp/mem$c & done; "
                     "wait; cat /tmp/mem0 /tmp/mem1 /tmp/mem2 /tmp/mem3", 120)
        runs = mem_ok(mem, 4)
        assert runs, mem
        cpu_hotplug(q, name, 2, rounds=1, cpu=2, masks=("0-1,3", "0-3"))
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        prompt(q)
        dm9 = cmd(q, "p=$(cat /tmp/dm9.pid); wait $p; echo rc=$?; cat /tmp/dm9.log", 30)
        l9 = [l for l in dm9.splitlines() if l.startswith("dm: ") or l.startswith("rc=")]
        assert l9[0] == "rc=0" and "dm: vm2 affinity 2,3,2,3" in l9 and "dm: vm2 destroyed" in l9, dm9
        assert "shares pCPU" not in q.transcript[mark:], q.transcript[mark:]
        print(f"VM2 with 4 vCPUs on pCPUs 2,3,2,3: /init in {boot_sh:.0f} s, online 0-3; "
              f"pinned 1 MiB copy checks for 10 s, runs per CPU {[runs[c] for c in range(4)]}, none bad; "
              "CPU2 offline and online; DM exit 0", flush=True)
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
        # The passed-through INTx follows VM2's affinity: taken to CPU1,
        # CPU1 taken down (Linux moves the line to CPU0) and up again
        # (INIT, SIPI), the line taken back to CPU1. One raise per phase;
        # its first raise after a move is the old CPU's (edu_move). The
        # physical line stays on vCPU0's pCPU (vm_arch_ptdev_bind), the
        # vIOAPIC's RTE picks the vCPU: guest counts only, as on arm64.
        intx = re.fullmatch(EDU_DMA_OK[0].format(r"(\d+)"), lines[0]).group(1)
        ix = [edu_move(q, intx, 1, 1), edu_offline(q, name), edu_move(q, intx, 1, 1)]
        assert ix[0][0] == "1" and sum(ix[0][1]) == 1 and ix[0][2] == (0, 1) and ix[1] == (1, 0) and \
            ix[2] == ("1", (1, 0), (0, 1)), ix
        print(f"VM2 CPU1 offline and online under its passthrough INTx (IRQ {intx}): CPU0/CPU1 on CPU1 "
              f"{ix[0][2]}, CPU1 down {ix[1]}, back on CPU1 {ix[2][2]}", flush=True)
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
        # VM2 moves edu's MSI to vCPU0, then to vCPU1 (smp_affinity: Linux
        # rewrites the message, which the hypervisor rebinds); three raises
        # on each, after the move's first raise (edu_move). The hypervisor's
        # trace of pCPUs 2-3 -- VM2's vCPU1 and vCPU0 (--cpu_affinity 3,2) --
        # read for each move apart, shows where the physical MSI arrived:
        # the move's first raise on the old vCPU's pCPU, the three on the
        # new one's. A remapping entry left on its first target, or aimed
        # at the other vCPU's pCPU, would be sent on to the right vCPU,
        # the guest's counts alike: only the trace tells.
        irq = re.fullmatch(r"edu_dma: 0000:00:06\.0 irq (\d+)", msi_lines[0]).group(1)
        settle = edu_move(q, irq, 1, 0)                 # from CPU1, a known start
        assert settle[0] == "1", settle
        (m0, t0), (m1, t1) = edu_move_traced(q, irq, 0, 3), edu_move_traced(q, irq, 1, 3)
        moves = [m0, m1]
        assert moves == [("0", (0, 1), (3, 0)), ("1", (1, 0), (0, 3))], moves
        mvec = next(iter(t0[3]), None)
        assert t0 == {2: {mvec: 1}, 3: {mvec: 3}} and t1 == {2: {mvec: 3}, 3: {mvec: 1}}, (t0, t1)
        # CPU hotplug under the MSI, its affinity left on CPU1: CPU1 down
        # (Linux moves the MSI to CPU0), one MSI on CPU0, CPU1 up; the MSI
        # moved back to CPU1 arrives there.
        mh = [edu_offline(q, name), edu_move(q, irq, 1, 1)]
        assert mh == [(1, 0), ("1", (1, 0), (0, 1))], mh
        print(f"VM2 moved edu's MSI (IRQ {irq}) to vCPU0, then vCPU1: guest CPU0/CPU1 {moves[0][2]}, "
              f"{moves[1][2]}; host vector {mvec:#x} on pCPU2/pCPU3 {t0[2][mvec]}/{t0[3][mvec]} to vCPU0, "
              f"then {t1[2][mvec]}/{t1[3][mvec]} to vCPU1; "
              f"CPU1 offline and online under it: {mh[0]}, back on CPU1 {mh[1][2]}", flush=True)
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
        # Each MSI-X vector follows its own affinity: vectors 1 and 3 to
        # vCPU0 and vCPU1, then swapped (Linux masks the entry, writes its
        # address and data, unmasks it: the hypervisor rebinds that vector
        # at the unmask). Three raises of each per move, after the move's
        # first (msix_move), under the trace of pCPUs 2-3 -- vCPU1 and
        # vCPU0 (--cpu_affinity 3,2): each vector's host vector only on its
        # vCPU's pCPU, the two apart; the guest's counts alike, only the
        # trace shows a vector left on its first pCPU. A raise is one or two
        # messages (msix_raise), and two may meet in the guest as one.
        va, vb = 1, 3
        cmd(q, f"echo {base64.b64encode(MSIX_RAISE.encode()).decode()} | busybox base64 -d > /tmp/mr")
        mx, mt = [], []
        for to in ({va: 0, vb: 1}, {va: 1, vb: 0}):
            assert msix_move(q, to) == to, to
            d, t = traced(q, lambda: msix_raises(q, (va, vb), 3))
            assert all(3 <= sum(d[i]) <= 6 and d[i][1 - to[i]] == 0 for i in (va, vb)) and \
                all(d[i] == (0, 0) for i in d if i not in (va, vb)), (to, d)
            # pCPU of vCPU c: 3 - c
            assert all(len(t[3 - c]) == 1 for c in (0, 1)) and t[2].keys() != t[3].keys() and \
                all(3 <= n <= 6 for c in (2, 3) for n in t[c].values()), (to, t)
            mx.append(d)
            mt.append({i: (next(iter(t[3 - to[i]])), t[3 - to[i]][next(iter(t[3 - to[i]]))]) for i in to})
        hv = {i: mt[0][i][0] for i in (va, vb)}
        assert hv == {i: mt[1][i][0] for i in (va, vb)}, mt         # each vector kept its host vector
        # CPU1 down under them (Linux moves vector 1 to CPU0), each raised
        # once, CPU1 up; vector 1 moved back to CPU1 arrives there.
        mark = len(q.transcript)
        online = "/sys/devices/system/cpu/cpu1/online"
        off = msix_raises(q, (va, vb), 1, f"echo 0 > {online} && ", f"echo 1 > {online} && busybox sleep 1 && ")
        assert hotplug_ok(name, 2, q.transcript[mark:]), q.transcript[mark:]
        assert msix_move(q, {va: 1}) == {va: 1}
        back = msix_raises(q, (va,), 1)
        assert all(1 <= off[i][0] <= 2 and off[i][1] == 0 for i in (va, vb)) and \
            1 <= back[va][1] <= 2 and back[va][0] == 0, (off, back)
        print(f"MSI-X vectors {va} and {vb} moved apart: to vCPU0/vCPU1 guest {mx[0][va]}/{mx[0][vb]}, "
              f"host vectors {hv[va]:#x}/{hv[vb]:#x} x{mt[0][va][1]}/x{mt[0][vb][1]} on pCPU3/pCPU2; "
              f"swapped: guest {mx[1][va]}/{mx[1][vb]}, x{mt[1][va][1]}/x{mt[1][vb][1]} on pCPU2/pCPU3; "
              f"CPU1 offline and online under them: {off[va]}/{off[vb]}, vector {va} back on CPU1 "
              f"{back[va]}", flush=True)
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        prompt(q)
        gone = [l for l in cmd(q, "/hsm_test 0 vmop pause 2; busybox sleep 1; /hsm_test 0 vmop destroy 2")
                .splitlines() if l.startswith("HSM: ")]
        assert gone == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], gone
        # behind a root port: the hypervisor walked the firmware's bridge,
        # takes 1:0.0 under a forwarding root port and shows it at the port's
        # slot; its DMA and MSIs carry 1:0.0 (no alias through a PCIe port),
        # and INTx is off. VT-d: the DRHD's scope names the port (a bridge),
        # which covers bus 1; 1:0.0's context entry translates, its outside
        # read is a fault of 0x100, and its MSIs pass IRTEs checked against
        # 0x100 (one that did not would log an interrupt fault).
        t6 = time.monotonic()
        cmd(q, RT_DM_PORT)
        boot_port = vm2_shell(q, t6, "[vm2] ")
        pbar = re.findall(r"x86: PCI 1:0\.0 1234:11e8 -> VM2\nx86:   BAR0 mem (0x[0-9a-f]+) \+0x100000\n"
                          r"x86:   seen by VM2 at 0:8\.0\n", q.transcript)
        assert len(pbar) == 1, "no assignment behind the port logged"
        lspci = sorted(cmd(q, "busybox lspci -k").strip().splitlines())
        assert lspci == RT_PORT_LSPCI, lspci
        res = cmd(q, f"busybox head -n1 {EDU_PORT}/resource").split()
        assert int(res[0], 16) == int(pbar[0], 16), (res, pbar)     # GPA = HPA
        edu_rw(q, 0x5a5aa5a5, EDU_PORT)
        plines, pn = edu_msi(cmd(q, EDU_MSI, 30))
        assert pn == 4 and plines[1:] == EDU_DMA_OK[1:] and \
            plines[0].startswith("edu_dma: 0000:00:08.0 irq "), (plines, pn)
        assert not vmx or re.search(r"\[hv\] IOMMU: DMA blocked: dev 0x100 \(VM2\) read 0x41000000 ",
                                    q.transcript), "1:0.0's outside read not reported"
        assert not re.search(r"\[hv\] VT-d: interrupt blocked: dev 0x100 ", q.transcript), \
            "1:0.0's MSI refused by its IRTE"
        q.focus(0)
        prompt(q)
        dm6 = cmd(q, "p=$(cat /tmp/dm6.pid); kill $p; wait $p; echo rc=$?; cat /tmp/dm6.log", 30)
        dm6 = [l for l in dm6.splitlines() if l.startswith("dm: ") or l.startswith("rc=")]
        assert dm6[0] == "rc=0" and dm6[2:5] == [
            "dm: vm2 affinity 3,2, real-time", "dm: vm2 device 0x100 assigned",
            "dm: vm2 device 0x100 INTx: refused (Invalid argument), MSI only"] and \
            dm6[-1] == "dm: vm2 real-time, left running", dm6
        q.focus(2)
        prompt(q)
        q.send("busybox poweroff -f\n")
        q.wait(rf"\[hv\] {name}: VM2 power-off \(S5\) - stopping all vCPUs\n", 30)
        q.focus(0)
        prompt(q)
        gone = [l for l in cmd(q, "/hsm_test 0 vmop pause 2; busybox sleep 1; /hsm_test 0 vmop destroy 2")
                .splitlines() if l.startswith("HSM: ")]
        assert gone == ["HSM: vm0 pause rc 0", "HSM: vm0 destroy rc 0"], gone
        assert re.search(rf"\[hv\] {name}: VM2: PCI 1:0\.0 quiesced\n", q.transcript), "1:0.0 not quiesced"
        vflend = vf_round(q, name, vf)
        sriov = sriov_round(q, name, vf)       # real drivers: igb, igbvf
        assert not re.search(r"Kernel panic|\[hv\] BUG|parked|EXCEPTION", q.transcript), \
            "failure in log"
        igb = re.findall(r"x86: PCI 2:0\.0 (\S+) -> VM(\d+)\n", q.transcript)
        assert igb and set(igb) == {("8086:10c9", "1")}, igb       # VM1's only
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
        pvia = "VT-d IRTEs checked against 1:0.0" if vmx else "its AMD-Vi interrupt table"
        print(f"behind a root port: real-time VM2 --pt 0x100 (edu at 1:0.0, port 0:8.0), /init in "
              f"{boot_port:.0f} s; seen at 0:8.0 (lspci), BAR0 {pbar[0]} (GPA = HPA); DMA through its RAM "
              f"ok, 0x41000000 blocked{' (VT-d fault, dev 0x100)' if vmx else ''}, 4 MSIs remapped "
              f"through {pvia}; INTx refused, MSI only; quiesced at the destroy", flush=True)
        print(pf, flush=True)
        print(vflend, flush=True)
        print(sriov, flush=True)
        sent = pi_sent()
        assert (sum(sent) > 0) == posted, f"posted interrupts {'on' if posted else 'off'}, sent {sent}"
        print(f"posted interrupts {'on' if posted else 'off'}: sent per pCPU {sent}", flush=True)
        print("x86 DM PASS", flush=True)
    finally:
        q.close()
        MON.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--vmx", action="store_true")
    parser.add_argument("--vmx-off", default="", metavar="LIST", help="as run_x86_linux_test.py's")
    parser.add_argument("--log", default="build/x86-dm-gate.log")
    args = parser.parse_args()
    off = tuple(o for o in args.vmx_off.split(",") if o)
    if any(o not in VMX_OFF for o in off) or (off and not args.vmx):
        parser.error(f"--vmx-off: with --vmx, from {','.join(VMX_OFF)}")
    if args.self_test:
        self_test()
    else:
        run(args.log, args.vmx, off)
