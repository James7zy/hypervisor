/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_SVM_AMDVI_TBL_H
#define X86_SVM_AMDVI_TBL_H

/*
 * ADR-0043: the AMD-Vi formats -- a domain's v1 I/O page
 * table, the 256-bit device table entry, an interrupt remapping table
 * entry, the IVRS table and an event log entry. Pure C over memory (the hypervisor is identity-mapped, so a table
 * pointer is its physical address); the registers and commands are in
 * amd_iommu.c.
 */
#include <types.h>
#include <pgpool.h>

#define AMDVI_EINVAL (-1)       /* unaligned / zero / out of range / mapped */
#define AMDVI_ENOMEM (-2)       /* the pool is empty */

#define AMDVI_PAGE   0x1000ULL
#define AMDVI_2M     0x200000ULL
#define AMDVI_LEVELS 4U         /* DTE Mode: a 48-bit I/O address space */

/* Map [iova, iova + len) -> pa read/write: 2 MB leaves where both addresses
 * and the remaining length allow, 4 KB otherwise. Anything already mapped
 * in the way is AMDVI_EINVAL. On failure part of the range may be mapped:
 * the caller empties the domain (iommu.c calls unmap_all, ADR-0043). */
int  amdvi_pt_map(struct pg_pool *pool, u64 *root, u64 iova, u64 pa, u64 len);
/* Clear every leaf in [iova, iova + len); nothing mapped there is fine. A
 * 2 MB leaf the range only covers part of is AMDVI_EINVAL (the leaves
 * before it are cleared already: the caller empties the domain). Tables
 * left empty go back to `pool`: the caller invalidates the domain, cached
 * directory entries too, before it allocates from `pool` again.
 * ponytail: no split -- a device model unmaps the RAM it mapped, whole. */
int  amdvi_pt_unmap(struct pg_pool *pool, u64 *root, u64 iova, u64 len);
/* Every table below `root` back to `pool`; the root page is the caller's. */
void amdvi_pt_teardown(struct pg_pool *pool, u64 *root);
/* Software walk: 0 and the physical address (offset included), or
 * AMDVI_EINVAL. */
int  amdvi_pt_lookup(const u64 *root, u64 iova, u64 *pa);

/* A requester that may do no DMA: valid, translated, Mode 0, no read or
 * write permission (Linux clear_dte_entry). Every requester starts so, and
 * its interrupts pass untouched (IV = 0): on real boards the I/O APIC and
 * HPET signal through their own requester ids, which stay blocked for DMA,
 * and so do the devices no VM was ever given. */
void amdvi_dte_blocked(u64 dte[4]);
/* A requester taken back from a VM (iommu_arch_detach): blocked as above,
 * and its MSIs target-aborted (IV = 1, IntCtl = 00b, no table) -- the
 * guest may have left it programmed to aim one at any pCPU. */
void amdvi_dte_released(u64 dte[4]);
/* ADR-0044: a device's interrupt remapping table. The IOMMU
 * indexes it with the message's data bits 10:0, so it has all 2048 entries
 * (IntTabLen 1011b): every index a device can send lands in its own table,
 * also on an IOMMU that does not check IntTabLen (QEMU 9.2 does not). An
 * entry left 0 (RemapEn = 0) target-aborts the message. 8 KB, 128-byte
 * aligned (Linux DTE_INTTAB_ALIGNMENT). */
#define AMDVI_IRT_N 2048U

/* A requester translated through `root` (AMDVI_LEVELS) in domain `domid`,
 * its MSIs remapped through `irt` (IV = 1, IntCtl = 10b): only an entry
 * the hypervisor filled passes, so a guest cannot aim one at any pCPU or
 * vector of its choosing. No pass bits: its NMI, INIT, ExtINT and LINT
 * messages are aborted. */
void amdvi_dte_attach(u64 dte[4], const u64 *root, u16 domid, const u32 *irt);
/* The interrupt remapping table a DTE remaps through, or NULL (IntCtl is
 * not 10b: blocked, released, or never attached). */
u32 *amdvi_dte_irt(const u64 dte[4]);
/* A 32-bit IRTE (no guest virtual APIC, GAEn = 0): RemapEn, fixed,
 * physical destination `apic_id`, `vector`. */
u32  amdvi_irte(u32 apic_id, u32 vector);

/* The IOMMU an IVRS describes: its register base and its own requester id. */
struct amdvi_ivhd {
    u64 base;
    u16 devid;
};
/* 0 and the IOMMU from the first IVHD block (types 10h, 11h, 40h); -1 if
 * there is none, a block is malformed, or blocks name a second IOMMU or a
 * PCI segment other than 0 (one IOMMU, segment 0 only). The caller checked
 * the table's signature and checksum (acpi_find). */
int  amdvi_ivrs_parse(const u8 *ivrs, struct amdvi_ivhd *out);

#define AMDVI_EV_IO_PAGE_FAULT 2U
struct amdvi_event {
    u16  devid;
    u8   type;
    bool write;
    u64  addr;
};
/* One 128-bit event log entry. */
void amdvi_event_decode(const u64 ev[2], struct amdvi_event *out);

#endif /* X86_SVM_AMDVI_TBL_H */
