/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VMX_VTD_TBL_H
#define X86_VMX_VTD_TBL_H

/*
 * ADR-0043: the VT-d formats -- the second-level page table
 * (svm/npt.c's walker with vtd_fmt), the legacy-mode context entry, the
 * interrupt remapping table entry, the ACPI DMAR table and a fault
 * recording register. Pure C over memory (the
 * hypervisor is identity-mapped); the registers and the invalidation
 * queue are in vtd.c. VT-d spec rev. 4.1, chapter 9.
 */
#include <types.h>
#include "../svm/npt.h"

/* Second-level leaf: R in every one (npt.c's "present"), W when mapped
 * writable; bits 2-6 are ignored in legacy mode, so npt.c's table entries
 * (R W X) are valid VT-d table entries, and PS (bit 7) a 2 MB leaf. */
#define VTD_SL_R (1ULL << 0)
#define VTD_SL_W (1ULL << 1)
extern const struct npt_fmt vtd_fmt;
/* vtd_fmt.publish (vtd.c): table page t out of the caches, in memory on return. */
void vtd_publish(const u64 *t);

/* A context entry pointing `ce` at a 4-level (48-bit, AW = 2) second-level
 * table `root`, translating untranslated requests only (TT = 0), in domain
 * `did`. A blocked requester's entry is all zero (P = 0: every DMA faults). */
void vtd_ctx_attach(u64 ce[2], const u64 *root, u16 did);

/* Interrupt remapping (VT-d 4.1 section 5.1.5.1, 9.10): the I/O APIC
 * redirection entry `rte` in compatibility format (vector, delivery mode,
 * destination mode, trigger, polarity, mask, xAPIC destination in 63:56)
 * becomes IRTE `irte` -- the same interrupt, accepted only from requester
 * `sid` (SVT = 01, SQ = 00: all 16 bits compared) -- and the returned
 * remappable-format entry naming handle `idx`. The entry keeps its
 * vector (the I/O APIC matches EOIs on it), trigger, polarity and mask. */
u64 vtd_ir_ioapic(u64 irte[2], u64 rte, u16 idx, u16 sid);
/* ADR-0044: a passed-through function's MSI -- IRTE `irte`
 * delivering host `vector` (fixed, edge) to the xAPIC `apic_id`
 * (physical), accepted only from requester `sid` -- and the
 * remappable-format address the function must send (handle `idx` in
 * 19:5 and bit 2, SHV = 0: its data is 0). */
u64 vtd_ir_msi(u64 irte[2], u32 apic_id, u32 vector, u16 idx, u16 sid);

/* The one remapping unit of a DMAR: its registers and the PCI functions
 * it translates -- all of segment 0 (INCLUDE_PCI_ALL), or its device
 * scope: a function (type 1) or a bridge and every bus below it (type 2),
 * each named by its BDF (its path resolved) -- and its I/O APICs (type 3):
 * how many, and the last one's source id (what an IRTE checks its
 * interrupts against). HPET and ACPI scopes are not kept (the hypervisor
 * takes no interrupt from them). */
#define VTD_SCOPE_MAX 32U
struct vtd_drhd {
    u64  base;
    bool all;
    u32  n;
    struct { u8 type; u16 bdf; } s[VTD_SCOPE_MAX];
    u32  n_ioapic;
    u16  ioapic_sid;
};
/* 0 and the one DRHD; -1 if there is none, a structure is malformed, a
 * PCI or I/O APIC scope's path has no whole hop or there are more than
 * VTD_SCOPE_MAX of them, an I/O APIC's path names nothing, the segment
 * is not 0, or there is a second DRHD (one unit only). A path is resolved
 * through the bridges' bus numbers as the firmware set them (cfg_read_fn
 * is pci_cfg_read); a function's or bridge's through a bridge that is
 * not there names nothing and is left out, with a line saying so. The
 * caller checked the table's signature and checksum (acpi_find). */
int  vtd_dmar_parse(const u8 *dmar, struct vtd_drhd *out, u32 (*cfg_read_fn)(u16, u32, u32));
/* Does `d` translate requester `bdf`? cfg_read_fn is pci_cfg_read (a
 * type-2 bridge's secondary and subordinate bus numbers). */
bool vtd_drhd_covers(const struct vtd_drhd *d, u16 bdf, u32 (*cfg_read_fn)(u16, u32, u32));

/* One 128-bit fault recording register (lo, hi). */
struct vtd_fault {
    bool f;             /* the record holds a fault */
    bool write;
    u8   reason;
    u16  sid;           /* the requester's BDF */
    u64  addr;          /* the faulting page */
    bool intr;          /* an interrupt remapping fault (reasons 0x20-0x2F) */
    u16  index;         /* its interrupt handle */
};
void vtd_fault_decode(u64 lo, u64 hi, struct vtd_fault *out);

#endif /* X86_VMX_VTD_TBL_H */
