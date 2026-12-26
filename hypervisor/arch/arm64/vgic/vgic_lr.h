/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VGIC_LR_H
#define HV_VGIC_LR_H

#include <types.h>

/* ICH_LR<n>_EL2 fields (GICv3, 64-bit list register). Pure: no struct vcpu,
 * so the host unit test can include it. */
#define ICH_LR_STATE_PENDING (1ULL << 62)   /* State[63:62] = 0b01 (Pending) */
#define ICH_LR_STATE_ACTIVE  (1ULL << 63)   /* State[63:62] = 0b10 (Active)  */
#define ICH_LR_HW            (1ULL << 61)    /* 0 = software injection      */
#define ICH_LR_GROUP1        (1ULL << 60)    /* Group 1                     */
#define ICH_LR_PRIO_SHIFT    48              /* Priority[55:48]             */
#define ICH_LR_EOI           (1ULL << 41)    /* HW=0: maintenance IRQ on deactivate */
#define ICH_LR_PINTID_SHIFT  32              /* pINTID[44:32] (HW=1)        */
#define ICH_LR_VINTID_MASK   0xFFFFFFFFULL   /* vINTID[31:0]                */

/* Place `want[0..nwant)` (vINTIDs in delivery order, nwant <= 32; prio[j]
 * the priority of want[j], or prio NULL: all 0xA0) into the list-register
 * images lr[0..nlr); returns a bitmask of the wants placed or coalesced.
 * `more`: the caller holds further wants beyond the list (keeps EOI armed).
 * ev[0..*nev) (room for nlr): entries evicted by higher-priority wants, as
 * wants (a HW one keeps its pINTID), which the caller pends again. Rules in
 * vgic_lr_place.c. */
u32 vgic_lr_place(u64 *lr, u32 nlr, const u32 *want, const u8 *prio, u32 nwant, bool more,
                  u32 *ev, u32 *nev);
/* After vgic_lr_place: the wants left unplaced (bit n = want[n]) because
 * their vINTID sits in an Active HW slot, whose pending only the physical
 * INTID can hold; pintid[n] (if not NULL) is that slot's pINTID. */
u32 vgic_lr_hw_held(const u64 *lr, u32 nlr, const u32 *want, u32 nwant, u32 placed,
                    u32 *pintid);

#define VGIC_WANT_NONE 0xFFFFFFFFU
/* Offer want `w` at priority `p` to the list want[0..*n) / prio[], at most
 * `cap` long and kept best first (lowest value), ties in offer order.
 * Returns what falls out: `w` itself if it does not make the list, the
 * list's last entry if `w` pushes it out, VGIC_WANT_NONE if there was
 * room. */
u32 vgic_want_keep(u32 *want, u8 *prio, u32 *n, u32 cap, u32 w, u8 p);
/* `resample` is a VM's bitmap of software level lines whose
 * guest EOI the virq core wants back (bit n = INTID n, 1024 bits). Their
 * slots carry EOI, so the guest's deactivate raises the maintenance PPI.
 * vgic_lr_completed, before placement: each SW slot the guest deactivated
 * (State 0, EOI set) whose line is in `resample` has its bit taken (atomic:
 * one reporter per completion) and its vINTID written to done[]; returns how
 * many. vgic_lr_mark_resample, after placement: sets EOI on every occupied
 * SW slot whose line is in `resample`. */
u32  vgic_lr_completed(const u64 *lr, u32 nlr, u64 *resample, u32 *done);
void vgic_lr_mark_resample(u64 *lr, u32 nlr, const u64 *resample);

/* ICC_DIR_EL1 for a guest in EOImode=1: clear Active in the slot holding
 * `vintid` (Active -> Invalid, Active+Pending -> Pending). Returns the slot,
 * or -1 if no slot holds it active (deactivating an inactive interrupt has
 * no effect). */
int vgic_lr_deactivate(u64 *lr, u32 nlr, u32 vintid);

/* GICD/GICR ICPENDR (st = Pending) or ICACTIVER (st = Active): clear st
 * in each slot whose vINTID is base + n for a bit n set in mask. A slot
 * left Invalid that was hardware-linked becomes 0 and goes to hw[] as
 * VGIC_LR_WANT(vINTID, pINTID) (EL2 acked that physical SPI, so it must be
 * deactivated); a
 * software one keeps its EOI for vgic_lr_completed. Returns a bitmask of
 * the slots changed; hw holds nlr entries. */
u32 vgic_lr_clear(u64 *lr, u32 nlr, u32 base, u32 mask, u64 st, u32 *hw, u32 *nh);

/* ISACTIVER: make each INTID base + n (mask bit n) Active in the slot
 * already holding it, else in an empty slot (State 0 and no EOI: one with
 * EOI still owes vgic_lr_completed a report) as a software Group 1 entry
 * at prio[n] (prio NULL: 0xA0). A hardware-linked slot is left alone (HW slots are never
 * Active and Pending), as is an INTID with no slot to take. Returns a
 * bitmask of the n made Active. */
u32 vgic_lr_activate(u64 *lr, u32 nlr, u32 base, u32 mask, const u8 *prio);

/* A HW slot whose link must go (its physical SPI was released): its
 * software copy -- Active kept, Pending dropped (that pending was the
 * physical line's), HW, pINTID and with it EOI clear, so the guest's
 * deactivate reaches nothing physical and raises no maintenance; 0 if
 * nothing is left. */
u64 vgic_lr_unlink(u64 lr);

/* Running priority of a virtual CPU interface: the group priority of the
 * lowest set bit across ap[0..nreg) (each ICH_AP0Rn | ICH_AP1Rn), bit n
 * meaning priority n << (8 - prebits); 0xFF when none is active. */
u32 vgic_ap_running_prio(const u32 *ap, u32 nreg, u32 prebits);

/* First LPI INTID: arch/vm.h's VGIC_LPI_BASE, repeated so that this header
 * stays free of arch/vm.h for the host test. */
#define VGIC_LR_LPI_BASE 8192U

/* CPU_OFF: empty lr[], whose vCPU is going off (its next CPU_ON wipes the
 * list). Each SPI (32..1019) still pending goes to pend[] for its route
 * target, each pending LPI for the vCPU's own pending table (a CPU
 * interface going down hands it back to its redistributor); an Active
 * hardware-linked one to hwact[] for the distributor, as
 * VGIC_LR_WANT(vINTID, pINTID). An Active
 * software slot is left Invalid with its EOI, for vgic_lr_completed to
 * report a resample, and an Invalid one is left as it is (the guest's EOI
 * may still await its maintenance); every other slot becomes 0. SGIs are
 * dropped.
 * pend/hwact hold nlr entries each. */
void vgic_lr_cpu_off(u64 *lr, u32 nlr, u32 *pend, u32 *np, u32 *hwact, u32 *nh);

/* a wanted entry is vINTID[15:0] | pINTID[31:16]; pINTID 0 is a
 * software entry, else the slot is hardware-linked to that physical SPI. */
#define VGIC_LR_WANT(vintid, pintid) ((u32)(vintid) | ((u32)(pintid) << 16))

#endif /* HV_VGIC_LR_H */
