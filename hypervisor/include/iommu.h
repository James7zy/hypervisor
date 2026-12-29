/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_IOMMU_H
#define HV_IOMMU_H

#include <types.h>

/*
 * ADR-0043: DMA isolation for passed-through devices. A
 * device is either assigned to one VM -- its DMA reaches that VM's RAM and
 * nothing else -- or blocked. `dev` is the arch's requester id: the PCI
 * BDF on x86 (segment 0), the StreamID on arm64. Arch-neutral; host-testable.
 */

struct vm;

#define IOMMU_DEV_MAX 8U

/* Give `dev` to `m`: the first device of `m` fills its domain with `m`'s
 * RAM -- a static VM's configured window, a post-launched VM's pages as
 * its second stage maps them inside its RAM window (none yet: an empty
 * domain) -- and the arch's MSI window, then `dev` is attached. -1 with
 * nothing changed if there is no IOMMU (no bounce buffers: a DMA-capable
 * device is not passed through without one), `dev` is taken, `m` is
 * neither a static VM with RAM nor post-launched, `m` was given read-only
 * RAM (iommu_vm_ram_ro), the table is full, or the arch fails.
 * The caller holds vm_lc_lock(m) and `m` is not EMPTY, or is inside its
 * vm_arch_create (lock order: lifecycle, then this table). */
int  iommu_assign(struct vm *m, u32 dev);
/* iommu_assign, also -1 if another VM holds a device in [lo, hi]: the
 * ones that could reach `dev` past the IOMMU (its isolation group). */
int  iommu_assign_group(struct vm *m, u32 dev, u32 lo, u32 hi);
/* `dev` of `m` back to blocked; the last one empties the domain. -1 if
 * `m` does not hold `dev`. */
int  iommu_release(struct vm *m, u32 dev);
/* Every device of `m` back to blocked, its domain emptied: vm_destroy,
 * before the VM's RAM can be given to anyone else. */
void iommu_vm_release(struct vm *m);
/* HC_VM_MEM_REGION just mapped (iommu_vm_map) or unmapped (iommu_vm_unmap)
 * [gpa, gpa + len) of `m`'s second stage, under vm_lc_lock(m). A
 * post-launched `m` with a device attached has its domain follow, inside
 * its RAM window: on return from unmap no device reaches those pages, so
 * the Service VM may take them back. If the domain cannot follow (no table
 * page, a block to split), every device of `m` is blocked instead -- still
 * `m`'s -- and a line says so. */
void iommu_vm_map(struct vm *m, u64 gpa, u64 len);
void iommu_vm_unmap(struct vm *m, u64 gpa, u64 len);
/* A domain is read/write, so read-only pages in `m`'s RAM window and a
 * device exclude each other. Both under vm_lc_lock(m): HC_VM_MEM_REGION
 * makes no such page while `m` owns a device, blocked ones included, and
 * reports one it made; from then on iommu_assign refuses `m`, until
 * iommu_vm_release. Memory types are not mirrored: they belong to the
 * CPU's mapping. */
bool iommu_vm_owns(const struct vm *m);
void iommu_vm_ram_ro(const struct vm *m);
/* The arch saw a DMA its tables refused. Not from inside an iommu_arch_*
 * hook (they run under the table lock). */
void iommu_fault(u32 dev, u64 addr, bool write);
/* One more report of `kind` from requester `dev`: its count if it is to
 * be printed (iommu.c's throttle, per requester), else 0; *who what the
 * line names: "VMn" holding it, "released" (it was assigned) or
 * "unassigned" (never). IOMMU_FAULT_OTHER: an arch's other reports (an
 * interrupt VT-d blocked, an AMD-Vi or SMMUv3 event that is no DMA fault).
 * Same rule as iommu_fault. */
#define IOMMU_FAULT_DMA   0U
#define IOMMU_FAULT_OTHER 1U
#define IOMMU_FAULT_KINDS 2U
u32 iommu_fault_count(u32 dev, u32 kind, const char **who);

/*
 * Arch hooks (ADR-0015 Bridge, no weak defaults; arch-hook-contract.md).
 * All but iommu_arch_present run under the table lock, never in an
 * interrupt handler. A domain is per VM: it starts empty and the arch
 * creates its tables on the first map or attach.
 */
/* An IOMMU is enabled and every requester not attached is blocked (an
 * enabled IOMMU's untranslated default -- AMD-Vi DTE V = 0, SMMUv3 bypass,
 * VT-d translation off -- would let it reach all memory). */
bool iommu_arch_present(void);
/* Map [gpa, gpa + len) -> pa read/write in `m`'s domain (page aligned,
 * none of it mapped). A device may be attached: what the IOMMU cached of
 * the range is invalidated. On failure part of it may be mapped. */
int  iommu_arch_map(struct vm *m, u64 gpa, u64 pa, u64 len);
/* Unmap [gpa, gpa + len) of `m`'s domain (page aligned, all of it mapped);
 * no device reaches it on return. -1 if the arch could not (a block to
 * split, no table page): then part of it may still be mapped. */
int  iommu_arch_unmap(struct vm *m, u64 gpa, u64 len);
/* Empty `m`'s domain and free its tables (no device is attached). */
void iommu_arch_unmap_all(struct vm *m);
/* Point `dev` at `m`'s domain (an empty one if `m` has none yet); it took
 * effect on return. On failure `dev` is still blocked. */
int  iommu_arch_attach(struct vm *m, u32 dev);
/* `dev` blocked again; it took effect on return. */
void iommu_arch_detach(u32 dev);
/* ADR-0044: the page a device's MSI writes must reach through
 * its domain (arm64: the ITS doorbell, at IOVA *iova -> *pa, page
 * aligned), mapped with the RAM for a VM's first device; false if MSIs
 * do not go through the DMA tables (x86: the interrupt remapping table). */
bool iommu_arch_msi_window(u64 *iova, u64 *pa);

#endif /* HV_IOMMU_H */
