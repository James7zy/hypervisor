#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""ADR-0039: the DM's guest device tree against guest/qemu_virt.dts.

usage: guest_fdt_compare.py REF.dtb DM.dtb
       guest_fdt_compare.py --virtio REF1.dtb DM.dtb

REF is the DTS built with HV_VM=2. Every top-level node they share must
decompile to the same text; memory and chosen are what the DM fills in
at runtime (checked here against guest_fdt_test's inputs), and hsm is
the Service VM's alone.

--virtio (DM-005/ARM): REF1 is the DTS built with HV_VM=1; the DM's
virtio_mmio nodes (slots 0 and 1) must decompile to the same text as
VM1's, and be the only ones.
"""
import subprocess
import sys

DM_ONLY = ("memory@", "chosen")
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


def virtio(ref1, dm_dtb):
    ref = {n: l for n, l in nodes(ref1)[1].items() if n.startswith("virtio_mmio@")}
    dm = {n: l for n, l in nodes(dm_dtb)[1].items() if n.startswith("virtio_mmio@")}
    ok = sorted(ref) == ["virtio_mmio@b000000", "virtio_mmio@b000200"] and ref == dm
    if not ok:
        print(f"guest_fdt_compare: virtio nodes differ:\n{ref}\n{dm}")
    print(f"guest_fdt_compare --virtio {'PASS' if ok else 'FAIL'} ({len(dm)} nodes)")
    return 0 if ok else 1


def main():
    if sys.argv[1] == "--virtio":
        return virtio(sys.argv[2], sys.argv[3])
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
