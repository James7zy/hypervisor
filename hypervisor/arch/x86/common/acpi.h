/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_ACPI_H
#define X86_ACPI_H

#include <types.h>

/* ponytail: tables must sit below 4 GB (the identity map's end), MADT
 * LAPIC entries only (no x2APIC type 9, no address override type 5; the
 * LAPIC base is the fixed 0xFEE00000): fine on QEMU and today's AMD boards
 * below 255 CPUs; revisit with x2APIC.
 * What the boot needs from the MADT. ids[] holds the enabled LAPIC IDs in
 * MADT order, at most `max` of them; n_enabled counts all enabled ones. */
struct acpi_madt_info {
    u32 n_ids;
    u32 n_enabled;
    u32 ioapic_addr;        /* first IOAPIC; 0 if none */
    u32 ioapic_gsi_base;    /* its first GSI */
};

bool acpi_checksum_ok(const u8 *p, u32 len);
/* The MCFG's ECAM window for PCI segment 0: `base` is bus 0's (PCI
 * Firmware 3.0, 4.1.2), buses bus_lo..bus_hi decode. 0, or -1 if the table
 * is malformed (signature, checksum, a length not header plus whole
 * entries) or names no segment 0 (other segments are skipped). */
struct acpi_mcfg {
    u64 base;
    u8  bus_lo;
    u8  bus_hi;
};
int acpi_mcfg_parse(const u8 *mcfg, struct acpi_mcfg *out);
/* 0 on success, -1 if the table is malformed (bad signature, length or
 * checksum, or an entry running past the end). */
int acpi_madt_parse(const u8 *madt, u8 *ids, u32 max, struct acpi_madt_info *out);
/* The table with signature `sig` from an RSDT (entry_size 4) or XSDT (8),
 * checksum-verified; NULL if absent. Pointers are physical = virtual. */
/* pCPU numbering: out[0] = bsp, then the other ids in MADT order, at
 * most `max`; returns the count (>= 1). */
u32 acpi_pcpu_map(const u8 *ids, u32 n, u8 bsp, u8 *out, u32 max);
const u8 *acpi_root_find(const u8 *root, u32 entry_size, const char sig[4]);
/* The RSDP from the BIOS areas, then the table `sig` (MADT "APIC", IVRS)
 * through the XSDT or RSDT; NULL if absent. */
const u8 *acpi_find(const char sig[4]);

/* what powers the platform off (S5): SLP_TYPx | SLP_EN into each
 * PM1x control port. pm1b_cnt is 0 if the platform has no PM1b block. */
struct acpi_s5 {
    u16 pm1a_cnt;
    u16 pm1b_cnt;
    u8 slp_typ_a;
    u8 slp_typ_b;
};
/* The PM1a / PM1b control ports and the DSDT's address from a FADT: the
 * 32-bit fields, or the X_ ones where those are 0 (I/O space only). NULL
 * on success, else why not; *out is only written on success. */
const char *acpi_fadt_pm1(const u8 *fadt, struct acpi_s5 *out, u64 *dsdt);
/* SLP_TYPa / SLP_TYPb from the DSDT's Name (_S5, Package () { a, b, ... })
 * (ZeroOp, OneOp or BytePrefix integers, at most 7). NULL on success, else
 * why not; *out's slp_typ fields are only written on success. */
const char *acpi_dsdt_s5(const u8 *dsdt, struct acpi_s5 *out);

#endif /* X86_ACPI_H */
