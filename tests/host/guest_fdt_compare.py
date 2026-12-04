#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""ADR-0039: the DM's guest device tree against guest/qemu_virt.dts.

usage: guest_fdt_compare.py REF.dtb DM.dtb
       guest_fdt_compare.py --virtio REF1.dtb DM.dtb
       guest_fdt_compare.py --host HOST.dtb DM.dtb

REF is the DTS built with HV_VM=2. Every top-level node they share must
decompile to the same text; memory and chosen are what the DM fills in
at runtime (checked here against guest_fdt_test's inputs), the rtc and
the PCI host bridge are the DM's own devices (DM-015/ARM, DM-012/ARM,
checked here), and hsm is the Service VM's alone.

--virtio (DM-005/ARM): REF1 is the DTS built with HV_VM=1; the DM's
virtio_mmio nodes (slots 0 and 1) must decompile to the same text as
VM1's, and be the only ones.

--host (DM-014/ARM): HOST is the raw QEMU virt tree the DM derived DM.dtb
from. Only the nodes the guest takes from a host (psci, cpus, timer, the
GIC) and the DM's own are there; what they take is the host's -- PSCI
compatible, timer properties, the CPU compatible, the GIC's name -- and
nothing more (no host ITS, no cpu-map, no PSCI 0.1 ids, the vGIC's
compatible); the GIC's one child is the hypervisor's vITS (HV-021).
"""
import subprocess
import sys

DM_ONLY = ("memory@", "chosen", "rtc@", "pcie@")
REF_ONLY = ("hsm",)


def nodes(dtb):
    out = subprocess.run(["dtc", "-q", "-I", "dtb", "-O", "dts", dtb], check=True,
                         capture_output=True, text=True).stdout.splitlines()
    root, top, cur = [], {}, None
    for line in out:
        if cur is None and line.startswith("\t") and not line.startswith("\t\t") \
                and line.endswith("{"):
            cur = line.strip()[:-1].strip()
            top[cur] = []
        elif cur is not None:
            if line == "\t};":
                cur = None
            else:
                top[cur].append(line)
        elif line.startswith("\t") and line.endswith(";"):
            root.append(line)
    return root, top


def pci_map():
    """QEMU virt's create_pcie_irq_map: slot s pin p -> SPI 3 + (s + p) % 4,
    level-high, for slots 0-3 under the mask 0x1800 (the GIC's phandle 1)."""
    cells = []
    for slot in range(4):
        for pin in range(4):
            cells += [slot << 11, 0, 0, pin + 1, 1, 0, 0, 0, 3 + (slot + pin) % 4, 4]
    return " ".join(f"{c:#04x}" if c < 0x10 else f"{c:#x}" for c in cells)


def virtio(ref1, dm_dtb):
    ref = {n: l for n, l in nodes(ref1)[1].items() if n.startswith("virtio_mmio@")}
    dm = {n: l for n, l in nodes(dm_dtb)[1].items() if n.startswith("virtio_mmio@")}
    ok = sorted(ref) == ["virtio_mmio@b000000", "virtio_mmio@b000200"] and ref == dm
    if not ok:
        print(f"guest_fdt_compare: virtio nodes differ:\n{ref}\n{dm}")
    print(f"guest_fdt_compare --virtio {'PASS' if ok else 'FAIL'} ({len(dm)} nodes)")
    return 0 if ok else 1


def host(host_dtb, dm_dtb):
    h, d = nodes(host_dtb)[1], nodes(dm_dtb)[1]
    gic = next(n for n, l in h.items() if "\t\tinterrupt-controller;" in l)
    cpu = h["cpus"][h["cpus"].index("\t\tcpu@0 {") + 1:]
    compat = lambda lines: [l.strip() for l in lines if l.strip().startswith("compatible =")]
    want = {
        "psci": compat(h["psci"]) + ['method = "hvc";'],
        "timer": sorted(l.strip() for l in h["timer"]),
        "cpu": compat(cpu)[:1] * 2,
        gic: ['compatible = "arm,gic-v3";'],
    }
    have = {
        "psci": [l.strip() for l in d.get("psci", [])],
        "timer": sorted(l.strip() for l in d.get("timer", [])),
        "cpu": compat(d.get("cpus", [])),
        gic: compat(l for l in d.get(gic, []) if not l.startswith("\t\t\t")),  # not the vITS's
    }
    errors = []
    names = ["chosen", "memory@40000000", "psci", "cpus", "timer", "pl011@9000000",
             "watchdog@90c0000", "rtc@9010000", "pcie@3f000000", "apb-clk", gic]
    if list(d) != names:
        errors.append(f"nodes: {list(d)}")
    for n in want:
        if want[n] != have[n]:
            errors.append(f"{n}: {have[n]} vs the host's {want[n]}")
    if [l for l in d.get("cpus", []) + d.get(gic, []) if l.startswith("\t\t") and
            l.endswith("{") and not l.startswith("\t\tcpu@") and l != "\t\tits@8080000 {"] or \
            ["\t\tcpu@0 {", "\t\tcpu@1 {"] != [l for l in d.get("cpus", []) if l.endswith("{")]:
        errors.append(f"child nodes: {d.get('cpus')} {d.get(gic)}")
    for e in errors:
        print("guest_fdt_compare --host: " + e)
    print(f"guest_fdt_compare --host {'FAIL' if errors else 'PASS'} ({len(h)} host nodes, "
          f"{len(d)} guest nodes)")
    return 1 if errors else 0


def main():
    if sys.argv[1] == "--virtio":
        return virtio(sys.argv[2], sys.argv[3])
    if sys.argv[1] == "--host":
        return host(sys.argv[2], sys.argv[3])
    ref_root, ref = nodes(sys.argv[1])
    dm_root, dm = nodes(sys.argv[2])
    errors = []
    if ref_root != dm_root:
        errors.append(f"root properties differ:\n{ref_root}\n{dm_root}")
    want = [n for n in ref if not n.startswith(DM_ONLY + REF_ONLY)]
    have = [n for n in dm if not n.startswith(DM_ONLY)]
    if want != have:
        errors.append(f"nodes differ: {want} vs {have}")
    for n in set(want) & set(have):
        if ref[n] != dm[n]:
            errors.append(f"node {n} differs:\n" + "\n".join(ref[n]) + "\n--\n" +
                          "\n".join(dm[n]))
    expect = {
        "memory@40000000": ["\t\tdevice_type = \"memory\";",
                            "\t\treg = <0x00 0x40000000 0x00 0x8000000>;"],
        "chosen": ["\t\tbootargs = \"console=ttyAMA0 hv.vm=2\";",
                   "\t\tstdout-path = \"/pl011@9000000\";",
                   "\t\tlinux,initrd-start = <0x00 0x44000000>;",
                   "\t\tlinux,initrd-end = <0x00 0x44100000>;"],
        # QEMU virt's pl031 node, without its interrupts (no alarm).
        "rtc@9010000": ["\t\tcompatible = \"arm,pl031\\0arm,primecell\";",
                        "\t\treg = <0x00 0x9010000 0x00 0x1000>;",
                        "\t\tclocks = <0x02>;",
                        "\t\tclock-names = \"apb_pclk\";"],
        # DM-012/ARM: QEMU virt's pcie node for bus 0 only, ECAM at
        # 0x3f000000 (1 MB), the 32-bit MMIO window below it, no I/O
        # window; HV-021: bus 0's RIDs to the vITS (phandle 3).
        "pcie@3f000000": ["\t\tcompatible = \"pci-host-ecam-generic\";",
                          "\t\tdevice_type = \"pci\";",
                          "\t\t#address-cells = <0x03>;",
                          "\t\t#size-cells = <0x02>;",
                          "\t\t#interrupt-cells = <0x01>;",
                          "\t\tbus-range = <0x00 0x00>;",
                          "\t\treg = <0x00 0x3f000000 0x00 0x100000>;",
                          "\t\tranges = <0x2000000 0x00 0x10000000 0x00 0x10000000 0x00 0x2f000000>;",
                          "\t\tinterrupt-map-mask = <0x1800 0x00 0x00 0x07>;",
                          f"\t\tinterrupt-map = <{pci_map()}>;",
                          "\t\tmsi-map = <0x00 0x03 0x00 0x100>;",
                          "\t\tdma-coherent;"],
    }
    for n, lines in expect.items():
        if dm.get(n) != lines:
            errors.append(f"node {n}: {dm.get(n)}")
    for e in errors:
        print("guest_fdt_compare: " + e)
    print(f"guest_fdt_compare {'FAIL' if errors else 'PASS'} ({len(want)} shared nodes)")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
