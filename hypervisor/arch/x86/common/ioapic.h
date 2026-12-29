/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_IOAPIC_H
#define X86_IOAPIC_H

/*
 * the host's I/O APIC, the first one in the MADT (AMD and
 * Intel alike). The hypervisor is its only writer: every pin starts
 * masked, and a pin is routed only for a passed-through PCI INTx -- level,
 * active low, fixed delivery to one pCPU, vector X86_VEC_GSI + pin.
 * A level pin is masked when its interrupt arrives and unmasked when the
 * guest EOIs its line (ACRN's order: x86 has no GIC-style HW=1 link), for
 * the pCPU of that EOI.
 */
#include <types.h>

#define X86_VEC_GSI     0x30U   /* 0x30-0x47: one vector per pin */
#define IOAPIC_PINS_MAX 24U

/* The low and high halves of a routed (or masked) redirection entry. */
u64  x86_ioapic_rte(u32 pin, u8 apic_id, bool masked);
/* Mask every pin of the I/O APIC at `pa`, whose first GSI is `gsi_base`.
 * pa 0: none (every route then fails). Boot pCPU, before any VM. */
void x86_ioapic_init(u64 pa, u32 gsi_base);
/* Route `gsi` to the LAPIC `apic_id`, unmasked. -1 if not one of its pins. */
int  x86_ioapic_route(u32 gsi, u8 apic_id);
void x86_ioapic_mask(u32 gsi, bool masked);
/* Unmasked and routed to `apic_id`; the route is made again only if it is
 * another one. Under ptdev_lock, as every route after the boot. */
void x86_ioapic_unmask_to(u32 gsi, u8 apic_id);
bool x86_ioapic_masked(u32 gsi);
/* The GSI a vector stands for, or -1. */
int  x86_ioapic_gsi(u32 vector);

#endif /* X86_IOAPIC_H */
