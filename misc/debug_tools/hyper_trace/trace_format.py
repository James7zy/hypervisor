#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Print hyper-trace's trace files (ACRN acrntrace_format.py, for the events
this hypervisor emits), checking them on the way: every record a TRACE_2L
of a known event, from the file's pCPU, timestamps never going back.

Usage: trace_format.py FILE...   (FILE named acrn_trace_<pCPU>)
"""
import re
import struct
import sys

ENTRY = 32
# hypervisor/include/trace.h: id -> text for the two payload words e, f.
EVENTS = {
    0x10: "vmexit reason 0x{e:x} pc 0x{f:x}",
    0x10001: "external interrupt {e}",
    0x10012: "hypercall vm{e} 0x{f:04x}",
    # HSM-003: f = vCPU index | 0x100 when the vCPU before was preempted.
    0x20: "sched next vm{e} vcpu 0x{f:x}",
}


def parse(data, cpu=None):
    """The records of one pCPU's file as (tsc, cpu, event, e, f); ValueError
    for a partial record, an unknown event, a payload other than two words,
    another pCPU's record or a timestamp before the previous one."""
    if len(data) % ENTRY:
        raise ValueError(f"{len(data)} bytes: not whole {ENTRY}-byte records")
    out, last = [], 0
    for i in range(0, len(data), ENTRY):
        tsc, hdr, e, f = struct.unpack_from("<QQQQ", data, i)
        event, n_data, c = hdr & (1 << 48) - 1, hdr >> 48 & 0xFF, hdr >> 56
        where = f"record {i // ENTRY}"
        if event not in EVENTS or n_data != 2:
            raise ValueError(f"{where}: event 0x{event:x} with {n_data} words")
        if cpu is not None and c != cpu:
            raise ValueError(f"{where}: pCPU {c} in pCPU {cpu}'s file")
        if tsc < last:
            raise ValueError(f"{where}: tsc {tsc} before {last}")
        last = tsc
        out.append((tsc, c, event, e, f))
    return out


def main(paths):
    for path in paths:
        m = re.search(r"acrn_trace_(\d+)$", path)
        with open(path, "rb") as fh:
            for tsc, c, event, e, f in parse(fh.read(), int(m.group(1)) if m else None):
                print(f"CPU{c} {tsc} " + EVENTS[event].format(e=e, f=f))


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except ValueError as err:
        sys.exit(f"trace_format: {err}")
