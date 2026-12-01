/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VGIC_LR_H
#define HV_VGIC_LR_H

#include <types.h>

/* ICH_LR<n>_EL2 fields (GICv3, 64-bit list register). Pure: no struct vcpu,
 * so the host unit test can include it. */
#define ICH_LR_STATE_PENDING (1ULL << 62)   /* State[63:62] = 0b01 (Pending) */
#define ICH_LR_HW            (1ULL << 61)    /* 0 = software injection      */
#define ICH_LR_GROUP1        (1ULL << 60)    /* Group 1                     */
#define ICH_LR_PRIO_SHIFT    48              /* Priority[55:48]             */
#define ICH_LR_EOI           (1ULL << 41)    /* HW=0: maintenance IRQ on deactivate */
#define ICH_LR_PINTID_SHIFT  32              /* pINTID[44:32] (HW=1)        */
#define ICH_LR_VINTID_MASK   0xFFFFFFFFULL   /* vINTID[31:0]                */

/* Place `want[0..nwant)` (vINTIDs in delivery order, nwant <= 32) into the
 * list-register images lr[0..nlr); returns a bitmask of the wants placed or
 * coalesced. `more`: the caller holds further wants beyond the list (keeps
 * EOI armed). Rules in vgic_lr_place.c. */
u32 vgic_lr_place(u64 *lr, u32 nlr, const u32 *want, u32 nwant, bool more);
/* HV-019/ARM: a wanted entry is vINTID[15:0] | pINTID[31:16]; pINTID 0 is a
 * software entry, else the slot is hardware-linked to that physical SPI. */
#define VGIC_LR_WANT(vintid, pintid) ((u32)(vintid) | ((u32)(pintid) << 16))

#endif /* HV_VGIC_LR_H */
