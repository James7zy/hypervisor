/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_PTDEV_H
#define HV_PTDEV_H

#include <types.h>

/*
 * HV-019/common: the passthrough interrupt table (ACRN ptirq, INTx half).
 * A binding ties one physical interrupt source to one virq line of one VM:
 * the physical side is claimed in the owner table (XL-004), the virq side in
 * the virq core as VIRQ_SRC_PTDEV. Arch-neutral; host-testable.
 */

struct vm;

#define PTDEV_MAX 16U

/* Bind physical `phys` to line `virt` of `m`. -1 if either side is taken,
 * out of range or unroutable, the arch refuses the source, or the table is
 * full; nothing is left claimed. */
int  ptdev_assign(struct vm *m, u32 phys, u32 virt, bool level);
/* Undo `m`'s binding of `phys`; -1 if `m` holds none. The arch quiesces the
 * source (vm_arch_ptdev_unbind); an active one is not released. */
int  ptdev_release(struct vm *m, u32 phys);
/* HV-048: release every binding `m` holds (vm_destroy, a failed create). */
void ptdev_release_vm(struct vm *m);
/* HV-048: vm_reset keeps `m`'s bindings for its next guest, but not their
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

#endif /* HV_PTDEV_H */
