/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_S2_TABLE_H
#define HV_S2_TABLE_H

#include <types.h>
#include <pgpool.h>   /* the table pages come from the common pool */

/*
 * Stage-2 translation tables: a 4 KB table-page pool plus the map/unmap/
 * protect API. Pure descriptor arithmetic — no arch headers, no
 * registers — so the whole encoding is host-testable. The arch side owns the
 * pool memory, installs the root in VTTBR_EL2 and performs the TLB
 * maintenance requested through *flush.
 *
 * Address layout it builds for (VTCR_EL2 T0SZ=25, SL0=1, 4 KB granule):
 * 39-bit IPA space, level 1 = 1 GB blocks, level 2 = 2 MB blocks, level 3 =
 * 4 KB pages.
 */

/* Return codes. No errno in a freestanding build; these are the -EINVAL /
 * -ENOMEM of the design (G1). */
#define S2_EINVAL  (-1)   /* unaligned/zero/out-of-range, or a mapping that
                             would need a block split (G6-limit) */
#define S2_ENOMEM  (-2)   /* table-page pool exhausted */

/* Granules of the layout above. The arch side needs them to express its
 * block-aligned windows (e.g. which 2 MB of a device range stays unmapped). */
#define S2_PAGE_SIZE    0x1000ULL
#define S2_L2_BLOCK     0x200000ULL
#define S2_L1_BLOCK     0x40000000ULL
#define S2_IPA_LIMIT    (1ULL << 39)        /* VTCR_EL2.T0SZ=25 */


/*
 * Attribute selectors for s2_map()/s2_protect(). The number picks the
 * (MemAttr, shareability) pair the encoder installs; it is NOT a MAIR index —
 * stage-2 block/page descriptors carry their own MemAttr (ARM DDI0487
 * D8.2.6), MAIR_EL2 only ever applies to EL2's stage 1.
 */
#define S2_ATTR_MASK          0x3U
#define S2_ATTR_NORMAL_WB     0x0U   /* Normal, WB RW-allocate, Inner Shareable */
#define S2_ATTR_DEVICE_nGnRE  0x1U   /* Device-nGnRE, Outer Shareable          */
#define S2_ATTR_NORMAL_NC     0x2U   /* Normal Non-cacheable, Inner Shareable  */

/* Permissions (stage-2 S2AP) and execute-never, OR-ed into the same word. */
#define S2_PROT_MASK  (0x3U << 2)
#define S2_PROT_RO    (0x1U << 2)    /* read-only: the write bit stays 0 */
#define S2_PROT_RW    (0x3U << 2)
#define S2_XN         (0x1U << 4)    /* Device mappings are always XN */
/* the FEAT_S2FWB descriptor format (HCR_EL2.FWB set for the
 * VM): Normal WB is MemAttr 0b0110, "force write-back" -- the combined
 * type is WB whatever stage 1 says. Device and NC encode the same either
 * way. Only the CPU's Stage-2 sets it (stage2_fwb_attr); an SMMU's tables
 * are read without FWB. */
#define S2_FWB        (0x1U << 5)

/* the stage-2 attr for an arch-neutral VM_MEM_* word (<vm_mem.h>),
 * or S2_ATTR_INVALID. A missing X sets XN, Device is never executable, WC
 * is Normal Non-cacheable. */
#define S2_ATTR_INVALID 0xFFFFFFFFU
u32 s2_attr_from_prot(u32 prot);

/*
 * Map ipa..ipa+len to pa..pa+len with `attr`, creating tables as needed.
 * len must be a multiple of 4 KB; the largest block that fits both alignments
 * is used (1 GB, then 2 MB, then 4 KB pages). Ranges must be unmapped: an
 * existing entry in the way is S2_EINVAL (map never splits a block). All or
 * nothing: on any failure this call's mappings and the table
 * pages it allocated are undone. *flush is set when a descriptor changed,
 * also by a failed map that linked and freed a table page.
 *
 * TLBI protocol (ADR-0025): structural edits -- map, unmap,
 * protect, block splits -- happen only while no vCPU of the VM runs (before
 * boot, or paused for HC_VM_MEM_REGION); when *flush is set the caller does
 * one VMID-wide TLBI before the VM runs again.
 */
int s2_map(u64 *root, struct pg_pool *p, u64 ipa, u64 pa, u64 len, u32 attr,
           bool *flush);

/* Unmap [ipa, ipa+len), which must be wholly mapped (else S2_EINVAL and
 * nothing changes). A 1 GB or 2 MB block the range starts or ends inside is
 * first split; S2_ENOMEM if that needs table pages the pool lacks (the
 * translation is then unchanged). Table pages left empty are returned to
 * the pool. *flush as in s2_map. */
int s2_unmap(u64 *root, struct pg_pool *p, u64 ipa, u64 len, bool *flush);

/* Change attributes/permissions (S2AP, XN, MemAttr) of [ipa, ipa+len), with
 * the same whole-range and splitting rules as s2_unmap. Output addresses are
 * preserved. *flush is clear when nothing changed. */
int s2_protect(u64 *root, struct pg_pool *p, u64 ipa, u64 len, u32 attr,
               bool *flush);

/* Translate `ipa` through the tables (no allocation, no TLB work). Returns 0
 * and the backing PA (with the in-page/in-block offset folded in), or
 * S2_EINVAL when the IPA is out of range or not mapped. */
int s2_lookup(const u64 *root, u64 ipa, u64 *pa);

/* s2_lookup, but only through a read-write Normal write-back leaf (with or
 * without FWB): the VM's own RAM, never a device, NC or read-only page. */
int s2_lookup_ram(const u64 *root, u64 ipa, u64 *pa);

/* drop every mapping under `root` and return every table page
 * below it to `p`; `root` itself is left all-zero and stays the caller's.
 * The caller invalidates the VMID's TLB entries afterwards. */
void s2_teardown(u64 *root, struct pg_pool *p);

/*
 * Call fn(pa, len, arg) for every Normal-WB leaf mapping [ipa, ipa+len), in
 * IPA order, physically contiguous neighbours merged into one call (a block
 * reports only its part in range). ipa and len are 2 MB aligned; anything
 * else, or a range past the IPA space, visits nothing. Device and
 * Non-cacheable leaves are skipped: cleaning them through a Normal mapping
 * would invite speculative reads of device memory. Returns the next IPA
 * worth walking: ipa+len, or the end of the 1 GB slot when that slot is
 * unmapped; S2_IPA_LIMIT for a bad range.
 */
typedef void (*s2_walk_fn)(u64 pa, u64 len, void *arg);
u64 s2_walk_wb(const u64 *root, u64 ipa, u64 len, s2_walk_fn fn, void *arg);

#endif /* HV_S2_TABLE_H */
