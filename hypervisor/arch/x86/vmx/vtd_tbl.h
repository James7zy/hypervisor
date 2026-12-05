/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VMX_VTD_TBL_H
#define X86_VMX_VTD_TBL_H

/*
 * HV-028/Intel (ADR-0043): the VT-d formats -- the second-level page table
 * (svm/npt.c's walker with vtd_fmt), the legacy-mode context entry, the
 * ACPI DMAR table and a fault recording register. Pure C over memory (the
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

/* A context entry pointing `ce` at a 4-level (48-bit, AW = 2) second-level
 * table `root`, translating untranslated requests only (TT = 0), in domain
 * `did`. A blocked requester's entry is all zero (P = 0: every DMA faults). */
void vtd_ctx_attach(u64 ce[2], const u64 *root, u16 did);

/* The one remapping unit of a DMAR: its registers and the PCI functions
 * it translates -- all of segment 0 (INCLUDE_PCI_ALL), or its device
 * scope: a function (type 1) or a bridge and every bus below it (type 2),
 * each named by bus and device / function. I/O APIC, HPET and ACPI scopes
 * are not kept (no interrupt remapping). */
#define VTD_SCOPE_MAX 32U
struct vtd_drhd {
    u64  base;
    bool all;
    u32  n;
    struct { u8 type; u16 bdf; } s[VTD_SCOPE_MAX];
};
/* 0 and the one DRHD; -1 if there is none, a structure is malformed, a
 * PCI scope's path has more than one hop or there are more than
 * VTD_SCOPE_MAX of them, the segment is not 0, or there is a second DRHD
 * (one unit only). The caller checked the table's signature and checksum
 * (acpi_find). */
int  vtd_dmar_parse(const u8 *dmar, struct vtd_drhd *out);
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
};
void vtd_fault_decode(u64 lo, u64 hi, struct vtd_fault *out);

#endif /* X86_VMX_VTD_TBL_H */
