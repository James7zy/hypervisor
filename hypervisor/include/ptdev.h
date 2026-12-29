/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_PTDEV_H
#define HV_PTDEV_H

#include <types.h>

/*
 * the passthrough interrupt table (ACRN ptirq, INTx half).
 * A binding ties one physical interrupt source to one virq line of one VM:
 * the physical side is claimed in the owner table, the virq side in
 * the virq core as VIRQ_SRC_PTDEV. Arch-neutral; host-testable.
 */

struct vm;

#define PTDEV_MAX 16U

#define PTDEV_EBUSY (-2)

/* Bind physical `phys` to line `virt` of `m`. -1 if either side is taken,
 * out of range or unroutable, the arch refuses the source, or the table is
 * full; PTDEV_EBUSY if another VM released `phys` and a vCPU of it current
 * on its pCPU has not checked since (vm_arch_ptdev_unbind), nor left its
 * guest after a stop (vcpu.leaving): retry, after
 * ptdev_settle. Nothing is left claimed. */
int  ptdev_assign(struct vm *m, u32 phys, u32 virt, bool level);
/* No lock held: the VM `phys` was last released from, if one of its vCPUs
 * may still have to check, is asked to (vm_arch_ptdev_settle). */
void ptdev_settle(u32 phys);
/* Undo `m`'s binding of `phys`; -1 if `m` holds none. The arch quiesces the
 * source (vm_arch_ptdev_unbind); an active one is not released. */
int  ptdev_release(struct vm *m, u32 phys);
/* `phys` is bound to m now (0: never). */
bool ptdev_bound(const struct vm *m, u32 phys);
/* release every binding `m` holds (vm_destroy, a failed create): a VM that
 * no longer runs, and whose vCPUs go OFF before its lifecycle lock is let
 * go, so no other VM waits for them. */
void ptdev_release_vm(struct vm *m);
/* vm_reset keeps `m`'s bindings for its next guest, but not their
 * state: each source is quiesced and set up again (unbind, then bind), its
 * line lowered, nothing held for an EOI the old guest will never send. One
 * the arch no longer accepts is released. Lock order: lifecycle, then
 * ptdev (the hypercalls take the target's lifecycle lock too). */
void ptdev_reset_vm(struct vm *m);
/* A physical interrupt arrived (arch dispatch). False if `phys` is not
 * passed through; else it is delivered to the bound line. */
bool ptdev_irq(u32 phys);
/* virq_eoi of a passthrough level line: release the physical source. */
void ptdev_eoi(struct vm *m, u32 virt);

/*
 * ADR-0044: the MSI half. A binding ties vector `idx` (PCI_MSI_IDX for MSI)
 * of passed-through function `bdf` of `m` -- the BDF its guest sees,
 * pci_vdev's vbdf -- to the message its guest wrote,
 * through slot k, which is also the arch's physical handle (x86 host
 * vector X86_VEC_MSI + k, VT-d IRTE 24 + k, arm64 LPI 8192 + k: no
 * allocator of its own). Same lock as the INTx half; ptdev_release_vm and
 * ptdev_reset_vm drop both. Lock order: lifecycle, ptdev, the arch's leaf
 * lock (vm_arch_msi_bind).
 */
/* ponytail: 64 slots, linear scan, for the whole system -- also x86's host
 * vectors 0x48-0x87. Index by (VM, BDF) and widen the vector range when a
 * board passes through more MSI vectors than that. */
#define PTDEV_MSI_MAX 64U

/* Bind (m, bdf, idx) to the guest message (addr, data): its slot, or a free
 * one. 1: a new slot -- *paddr / *pdata is the message the device must
 * send, written before the vector is unmasked; 0: the existing slot now
 * follows the new message, the device keeps the one it has; -1: refused
 * (table full, or the arch cannot deliver the message): no binding is
 * left for (m, bdf, idx), the vector stays masked. */
int  ptdev_msi_set(struct vm *m, u16 bdf, u32 idx, u64 addr, u32 data, u64 *paddr, u32 *pdata);
/* The guest disabled the vector (after the device stopped sending it). */
void ptdev_msi_clear(struct vm *m, u16 bdf, u32 idx);
/* Every vector of `bdf` (quiesce, deassign). */
void ptdev_msi_release_dev(struct vm *m, u16 bdf);
/* where `m`'s guest sends its MSIs may have changed (arm64:
 * a vITS command, its lock released): bind each of its vectors again with
 * its message, for the arch to move the physical interrupt. Not in an
 * interrupt handler. */
void ptdev_msi_retarget(struct vm *m);
/* Physical slot k arrived (arch dispatch, interrupt context): inject the
 * guest's message, outside the lock; an arch that must hold the slot till its
 * VM runs does (vm_arch_msi_settle). False if k is not bound (a release
 * raced it): dropped. */
bool ptdev_msi_irq(u32 k);
/* The arch switched a vCPU of `m` in and some of `m`'s slots are held
 * (vm_arch_msi_settle): those that go to a pCPU `m` runs on may interrupt. */
void ptdev_msi_unhold(struct vm *m);

#endif /* HV_PTDEV_H */
