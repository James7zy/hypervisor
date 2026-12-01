/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_IRQ_OWNER_H
#define HV_IRQ_OWNER_H

#include <types.h>

/* XL-004: one table is the authority for who owns each physical interrupt
 * number (the arch's numbering; XL-010 made the name neutral). The
 * board config fills the initial EL2 claims at boot; PTDEV (ptdev.c) is the
 * only runtime claimer and releaser, serialized by its ptdev_lock (the table
 * has no lock of its own). Arch-neutral: no registers, host-testable. */

#define IRQ_OWNER_MAX 1024U

#define IRQ_OWNER_UNASSIGNED 0U
#define IRQ_OWNER_HYP        1U
#define IRQ_OWNER_SERVICE    2U
#define IRQ_OWNER_USER_VM    3U

void irq_owner_reset(void);
/* Boot-time claim; -1 on a bad number or an already-claimed one. */
int  irq_owner_claim(u32 irq, u8 owner, u8 vmid);
/* HV-019/common: free a claim; -1 unless `irq` is held by exactly
 * (owner, vmid). */
int  irq_owner_release(u32 irq, u8 owner, u8 vmid);
/* Query word: bits[1:0] owner, bits[15:8] vmid; ~0ULL when out of range. */
u64  irq_owner_query(u32 irq);

#endif /* HV_IRQ_OWNER_H */
