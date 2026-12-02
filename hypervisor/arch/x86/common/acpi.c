/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * ACPI discovery (XL-019): just enough to find the CPUs and the IOAPIC.
 * Memory is identity-mapped, so table addresses are used directly.
 */
#include "acpi.h"

#define SDT_HDR_LEN     36U
#define MADT_ENTRIES    44U
#define MADT_LAPIC      0U
#define MADT_IOAPIC     1U
#define LAPIC_ENABLED   1U

static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u64 rd64(const u8 *p) { return (u64)rd32(p) | (u64)rd32(p + 4) << 32; }

static bool sig_is(const u8 *p, const char *sig, u32 n)
{
    for (u32 i = 0; i < n; i++)
        if (p[i] != (u8)sig[i])
            return false;
    return true;
}

bool acpi_checksum_ok(const u8 *p, u32 len)
{
    u8 sum = 0;

    for (u32 i = 0; i < len; i++)
        sum = (u8)(sum + p[i]);
    return sum == 0;
}

static bool sdt_ok(const u8 *t, const char sig[4])
{
    u32 len = rd32(t + 4);

    return sig_is(t, sig, 4) && len >= SDT_HDR_LEN && acpi_checksum_ok(t, len);
}

int acpi_madt_parse(const u8 *madt, u8 *ids, u32 max, struct acpi_madt_info *out)
{
    if (!sdt_ok(madt, "APIC"))
        return -1;

    u32 len = rd32(madt + 4);

    if (len < MADT_ENTRIES)
        return -1;
    out->n_ids = out->n_enabled = out->ioapic_addr = out->ioapic_gsi_base = 0;
    for (u32 off = MADT_ENTRIES; off < len; ) {
        if (len - off < 2U)
            return -1;
        u8 type = madt[off], elen = madt[off + 1];

        if (elen < 2U || elen > len - off)
            return -1;
        if (type == MADT_LAPIC && elen >= 8U && (rd32(madt + off + 4) & LAPIC_ENABLED)) {
            if (out->n_ids < max)
                ids[out->n_ids++] = madt[off + 3];
            out->n_enabled++;
        } else if (type == MADT_IOAPIC && elen >= 12U && out->ioapic_addr == 0U) {
            out->ioapic_addr = rd32(madt + off + 4);
            out->ioapic_gsi_base = rd32(madt + off + 8);
        }
        off += elen;
    }
    return 0;
}

u32 acpi_pcpu_map(const u8 *ids, u32 n, u8 bsp, u8 *out, u32 max)
{
    u32 k = 1;

    out[0] = bsp;
    for (u32 i = 0; i < n && k < max; i++)
        if (ids[i] != bsp)
            out[k++] = ids[i];
    return k;
}

const u8 *acpi_root_find(const u8 *root, u32 entry_size, const char sig[4])
{
    if (!sdt_ok(root, entry_size == 8U ? "XSDT" : "RSDT"))
        return NULL;

    u32 n = (rd32(root + 4) - SDT_HDR_LEN) / entry_size;

    for (u32 i = 0; i < n; i++) {
        const u8 *e = root + SDT_HDR_LEN + i * entry_size;
        const u8 *t = (const u8 *)(uintptr_t)(entry_size == 8U ? rd64(e) : rd32(e));

        if (t != NULL && sdt_ok(t, sig))
            return t;
    }
    return NULL;
}

static const u8 *rsdp_scan(uintptr_t start, uintptr_t end)
{
    for (uintptr_t a = start; a + 20U <= end; a += 16U) {
        const u8 *p = (const u8 *)a;

        if (sig_is(p, "RSD PTR ", 8) && acpi_checksum_ok(p, 20))
            return p;
    }
    return NULL;
}

const u8 *acpi_find(const char sig[4])
{
    /* The BIOS data area word at 0x40E holds the EBDA segment. The empty
     * asm hides the constant from gcc, which flags near-null reads. */
    uintptr_t bda = 0x400UL;

    __asm__("" : "+r"(bda));
    uintptr_t ebda = (uintptr_t)*(const volatile u16 *)(bda + 0x0EU) << 4;
    const u8 *rsdp = ebda ? rsdp_scan(ebda, ebda + 1024U) : NULL;

    if (rsdp == NULL)
        rsdp = rsdp_scan(0xE0000UL, 0x100000UL);
    if (rsdp == NULL)
        return NULL;

    /* ACPI 2.0+: prefer the XSDT, whose extended checksum covers 36 bytes. */
    if (rsdp[15] >= 2U && acpi_checksum_ok(rsdp, 36) && rd64(rsdp + 24) != 0U) {
        const u8 *t = acpi_root_find((const u8 *)(uintptr_t)rd64(rsdp + 24), 8, sig);

        if (t != NULL)
            return t;
    }
    return acpi_root_find((const u8 *)(uintptr_t)rd32(rsdp + 16), 4, sig);
}
