/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_IOMMU_H
#define HV_IOMMU_H

#include <types.h>

/*
 * HV-028/common (ADR-0043): DMA isolation for passed-through devices. A
 * device is either assigned to one VM -- its DMA reaches that VM's RAM and
 * nothing else -- or blocked. `dev` is the arch's requester id: the PCI
 * BDF on x86 (segment 0), the StreamID on arm64. Arch-neutral; host-testable.
 */

struct vm;

#define IOMMU_DEV_MAX 8U

/* Give `dev` to `m`: the first device of `m` fills its domain with `m`'s
 * configured RAM, then `dev` is attached. A post-launched `m` only owns
 * `dev`, which stays blocked (no DMA; iommu.c's shortcut). -1 with nothing
 * changed if there is no IOMMU (no bounce buffers: a DMA-capable device is
 * not passed through without one), `dev` is taken, `m` is neither a static
 * VM with RAM nor post-launched, the table is full, or the arch fails.
 * The caller holds vm_lc_lock(m) and `m` is not EMPTY, or is inside its
 * vm_arch_create (lock order: lifecycle, then this table). */
int  iommu_assign(struct vm *m, u32 dev);
/* `dev` of `m` back to blocked; the last one empties the domain. -1 if
 * `m` does not hold `dev`. */
int  iommu_release(struct vm *m, u32 dev);
/* Every device of `m` back to blocked, its domain emptied: vm_destroy,
 * before the VM's RAM can be given to anyone else. */
void iommu_vm_release(struct vm *m);
/* The arch saw a DMA its tables refused. Not from inside an iommu_arch_*
 * hook (they run under the table lock). */
void iommu_fault(u32 dev, u64 addr, bool write);

/*
 * Arch hooks (ADR-0015 Bridge, no weak defaults; arch-hook-contract.md).
 * All but iommu_arch_present run under the table lock, never in an
 * interrupt handler. A domain is per VM: it starts empty and the arch
 * creates its tables on the first map.
 */
/* An IOMMU is enabled and every requester not attached is blocked (an
 * enabled IOMMU's untranslated default -- AMD-Vi DTE V = 0, SMMUv3 bypass,
 * VT-d translation off -- would let it reach all memory). */
bool iommu_arch_present(void);
/* Map [gpa, gpa + len) -> pa read/write in `m`'s domain (page aligned). */
int  iommu_arch_map(struct vm *m, u64 gpa, u64 pa, u64 len);
/* Empty `m`'s domain and free its tables (no device is attached). */
void iommu_arch_unmap_all(struct vm *m);
/* Point `dev` at `m`'s domain; it took effect on return. On failure `dev`
 * is still blocked. */
int  iommu_arch_attach(struct vm *m, u32 dev);
/* `dev` blocked again; it took effect on return. */
void iommu_arch_detach(u32 dev);

#endif /* HV_IOMMU_H */
