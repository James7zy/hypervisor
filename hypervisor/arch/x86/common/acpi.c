/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * ACPI discovery: just enough to find the CPUs and the IOAPIC,
 * and the PM1 control ports and \_S5 values that power it off.
 * Memory is identity-mapped, so table addresses are used directly.
 */
#include "acpi.h"

#define SDT_HDR_LEN     36U
#define MADT_ENTRIES    44U
#define MCFG_ENTRIES    44U     /* the header and 8 reserved bytes */
#define MCFG_ENTRY      16U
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

int acpi_mcfg_parse(const u8 *mcfg, struct acpi_mcfg *out)
{
    u32 len = sdt_ok(mcfg, "MCFG") ? rd32(mcfg + 4) : 0U;
    int rc = -1;

    if (len < MCFG_ENTRIES || ((len - MCFG_ENTRIES) % MCFG_ENTRY) != 0U)
        return -1;
    for (u32 off = MCFG_ENTRIES; off < len && rc != 0; off += MCFG_ENTRY) {
        const u8 *e = mcfg + off;

        if (e[8] == 0U && e[9] == 0U && e[10] <= e[11]) {   /* segment 0 */
            out->base = rd64(e);
            out->bus_lo = e[10];
            out->bus_hi = e[11];
            rc = 0;
        }
    }
    return rc;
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

/* FADT offsets (ACPI 6.5 table 5.9); a GAS is space, width, bit offset,
 * access size, then the 64-bit address. */
#define FADT_DSDT        40U
#define FADT_PM1A_CNT    64U
#define FADT_PM1B_CNT    68U
#define FADT_X_DSDT      140U
#define FADT_X_PM1A_CNT  172U
#define FADT_X_PM1B_CNT  184U
#define GAS_LEN          12U
#define GAS_ADDR         4U
#define GAS_SYSTEM_IO    1U
#define IO_PORT_MAX      0xFFFFU

/* A PM1 control block's port: the 32-bit field, else the X_ GAS if the
 * FADT is long enough for it. 0 if absent, > IO_PORT_MAX if not a port. */
static u64 pm1_port(const u8 *fadt, u32 len, u32 off32, u32 offx)
{
    u64 a = rd32(fadt + off32);

    if (a == 0U && len >= offx + GAS_LEN) {
        a = rd64(fadt + offx + GAS_ADDR);
        if (fadt[offx] != GAS_SYSTEM_IO && a != 0U)
            a = IO_PORT_MAX + 1U;
    }
    return a;
}

const char *acpi_fadt_pm1(const u8 *fadt, struct acpi_s5 *out, u64 *dsdt)
{
    const char *why = NULL;

    if (!sdt_ok(fadt, "FACP") || rd32(fadt + 4) < FADT_PM1B_CNT + 4U) {
        why = "FADT malformed";
    } else {
        u32 len = rd32(fadt + 4);
        u64 a = pm1_port(fadt, len, FADT_PM1A_CNT, FADT_X_PM1A_CNT);
        u64 b = pm1_port(fadt, len, FADT_PM1B_CNT, FADT_X_PM1B_CNT);

        *dsdt = rd32(fadt + FADT_DSDT);
        if (*dsdt == 0U && len >= FADT_X_DSDT + 8U)
            *dsdt = rd64(fadt + FADT_X_DSDT);
        if (a == 0U) {
            why = "no PM1a_CNT_BLK (HW-reduced ACPI?)";
        } else if (a > IO_PORT_MAX || b > IO_PORT_MAX) {
            why = "a PM1 control block is not an I/O port";
        } else if (*dsdt == 0U) {
            why = "no DSDT";
        } else {
            out->pm1a_cnt = (u16)a;
            out->pm1b_cnt = (u16)b;
        }
    }
    return why;
}

#define AML_NAME_OP      0x08U
#define AML_ROOT_CHAR    0x5CU          /* '\' */
#define AML_PACKAGE_OP   0x12U
#define AML_ZERO_OP      0x00U
#define AML_ONE_OP       0x01U
#define AML_BYTE_PREFIX  0x0AU
#define SLP_TYP_MAX      7U             /* a 3-bit PM1 field */

/* The integer at aml[*i] (before end): ZeroOp, OneOp or BytePrefix and a
 * byte; *i moves past it. Above SLP_TYP_MAX if it is anything else. */
static u32 aml_slp_typ(const u8 *aml, u32 *i, u32 end)
{
    u32 v = SLP_TYP_MAX + 1U;

    if (*i < end && (aml[*i] == AML_ZERO_OP || aml[*i] == AML_ONE_OP)) {
        v = aml[*i];
        *i += 1U;
    } else if (*i + 1U < end && aml[*i] == AML_BYTE_PREFIX) {
        v = aml[*i + 1U];
        *i += 2U;
    }
    return v;
}

/* Package () { a, b, ... } at aml[p]: PackageOp, PkgLength (1-4 bytes,
 * counting itself), NumElements >= 2, then SLP_TYPa and SLP_TYPb, all
 * inside the package and the table. */
static const char *s5_package(const u8 *aml, u32 p, u32 len, struct acpi_s5 *out)
{
    const char *why = "\\_S5 is not Package () { SLP_TYPa, SLP_TYPb, ... }";

    if (p + 1U < len && aml[p] == AML_PACKAGE_OP) {
        u32 lead = aml[p + 1U], extra = lead >> 6;
        u32 plen = extra == 0U ? (lead & 0x3FU) : (lead & 0x0FU);
        u32 i = p + 2U + extra;                     /* NumElements */

        for (u32 k = 0U; k < extra && p + 2U + k < len; k++) {
            plen |= (u32)aml[p + 2U + k] << (4U + 8U * k);
        }
        if (plen <= len - (p + 1U) && i < p + 1U + plen && aml[i] >= 2U) {
            u32 end = p + 1U + plen;
            u32 a, b;

            i++;
            a = aml_slp_typ(aml, &i, end);
            b = aml_slp_typ(aml, &i, end);
            if (a <= SLP_TYP_MAX && b <= SLP_TYP_MAX) {
                out->slp_typ_a = (u8)a;
                out->slp_typ_b = (u8)b;
                why = NULL;
            }
        }
    }
    return why;
}

/* shortcut: the first Name (_S5, ...) anywhere in the DSDT, by a byte scan,
 * not an AML parse: one inside an If, or a Method _S5, is not seen as such
 * (fails safe or, inside an If, takes the first branch). Fine on QEMU and
 * the iasl output of today's boards; parse AML if a board needs more. */
const char *acpi_dsdt_s5(const u8 *dsdt, struct acpi_s5 *out)
{
    const char *why = "no \\_S5 in the DSDT";
    bool found = false;

    if (!sdt_ok(dsdt, "DSDT")) {
        why = "DSDT malformed";
    } else {
        u32 len = rd32(dsdt + 4);

        for (u32 i = SDT_HDR_LEN + 1U; !found && i + 4U <= len; i++) {
            if (sig_is(dsdt + i, "_S5_", 4)) {
                /* NameOp, then the name, with or without the root prefix. */
                u32 op = dsdt[i - 1U] == AML_ROOT_CHAR ? i - 2U : i - 1U;

                found = op >= SDT_HDR_LEN && dsdt[op] == AML_NAME_OP;
                why = found ? s5_package(dsdt, i + 4U, len, out) : "\\_S5 is not a Name ()";
            }
        }
    }
    return why;
}
