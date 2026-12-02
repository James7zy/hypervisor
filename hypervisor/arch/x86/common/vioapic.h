/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Virtual I/O APIC register model (HV-042/AMD slice D): one per VM, an
 * 82093AA (version 0x11, 24 pins, no EOI register: level lines end by
 * the local APIC's EOI broadcast). A pin's RTE turns a line into a
 * vlapic_ipi for svm.c to deliver. No locking and no hardware access:
 * svm.c holds the VM's lock, and the host tests compile this file
 * directly. After ACRN vioapic.c.
 */
#ifndef HV_X86_VIOAPIC_H
#define HV_X86_VIOAPIC_H

#include <types.h>
#include "vlapic.h"

#define VIOAPIC_GPA   0xFEC00000ULL
#define VIOAPIC_SIZE  0x1000ULL
#define VIOAPIC_PINS  24U

struct vioapic {
    u32 id;                          /* bits 27:24 */
    u32 sel;                         /* IOREGSEL */
    u64 rte[VIOAPIC_PINS];
};

void vioapic_reset(struct vioapic *io);
/* An access at page offset `off`: IOREGSEL (0x00) or IOWIN (0x10), aligned
 * 4-byte only; anything else reads 0 and is dropped. A write to an RTE
 * that leaves it level, unmasked and with remote IRR clear returns its pin
 * (the line must be sampled again), else -1. Writing a pin edge clears its
 * remote IRR. */
u32  vioapic_read(const struct vioapic *io, u32 off, u32 size);
int  vioapic_write(struct vioapic *io, u32 off, u32 size, u32 val);
/* Line `pin` is asserted (a rising edge, or high): false when the RTE
 * holds it back (masked, level with remote IRR set, or a delivery mode
 * other than fixed / lowest priority); else fills `ipi`, a level pin's
 * remote IRR set until its EOI. */
bool vioapic_raise(struct vioapic *io, u32 pin, struct vlapic_ipi *ipi);
/* A local APIC ended level vector `vec`: clear remote IRR of the level pins
 * on it and return them as a bitmap (each line to sample again). */
u32  vioapic_eoi(struct vioapic *io, u32 vec);

/* Whether [gpa, gpa + len) touches the I/O APIC page (len > 0). */
static inline bool vioapic_overlaps(u64 gpa, u64 len)
{
    return gpa < VIOAPIC_GPA ? VIOAPIC_GPA - gpa < len : gpa - VIOAPIC_GPA < VIOAPIC_SIZE;
}

#endif
