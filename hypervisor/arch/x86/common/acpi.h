/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_ACPI_H
#define X86_ACPI_H

#include <types.h>

/* ponytail: tables must sit below 4 GB (the identity map's end), MADT
 * LAPIC entries only (no x2APIC type 9, no address override type 5; the
 * LAPIC base is the fixed 0xFEE00000): fine on QEMU and today's AMD boards
 * below 255 CPUs; revisit with x2APIC.
 * What XL-019 needs from the MADT. ids[] holds the enabled LAPIC IDs in
 * MADT order, at most `max` of them; n_enabled counts all enabled ones. */
struct acpi_madt_info {
    u32 n_ids;
    u32 n_enabled;
    u32 ioapic_addr;        /* first IOAPIC; 0 if none */
    u32 ioapic_gsi_base;    /* its first GSI */
};

bool acpi_checksum_ok(const u8 *p, u32 len);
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

#endif /* X86_ACPI_H */
