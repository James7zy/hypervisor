/* SPDX-License-Identifier: BSD-3-Clause */
/* the x86 MADT parser and root-table walk; the FADT's PM1
 * control ports and the DSDT's \_S5; the MCFG's ECAM window. */
#include <stdio.h>
#include <string.h>
#include "host_test.h"
#include "acpi.h"

int tests_run;
int tests_failed;

static u8 madt[256];
static u32 mlen;

static void fix_sum(u8 *t, u32 len)
{
    u8 s = 0;

    t[9] = 0;
    for (u32 i = 0; i < len; i++)
        s = (u8)(s + t[i]);
    t[9] = (u8)(0x100 - s);
}

static void put32(u8 *p, u32 v) { for (int i = 0; i < 4; i++) p[i] = (u8)(v >> (8 * i)); }
static void put64(u8 *p, u64 v) { put32(p, (u32)v); put32(p + 4, (u32)(v >> 32)); }

static void madt_begin(void)
{
    memset(madt, 0, sizeof(madt));
    memcpy(madt, "APIC", 4);
    put32(madt + 36, 0xFEE00000U);
    mlen = 44;
}

static void add_lapic(u8 id, u32 flags)
{
    u8 *e = madt + mlen;

    e[0] = 0; e[1] = 8; e[2] = id; e[3] = id;
    put32(e + 4, flags);
    mlen += 8;
}

static void add_ioapic(u32 addr)
{
    u8 *e = madt + mlen;

    e[0] = 1; e[1] = 12; e[2] = 9;
    put32(e + 4, addr);
    put32(e + 8, addr == 0xFEC00000U ? 0U : 24U);     /* its first GSI */
    mlen += 12;
}

static void madt_end(void)
{
    put32(madt + 4, mlen);
    fix_sum(madt, mlen);
}

static u8 fadt[256];

/* A FADT of `len` bytes with 32-bit PM1a / PM1b ports and DSDT address. */
static void fadt_make(u32 len, u32 pm1a, u32 pm1b, u32 dsdt)
{
    memset(fadt, 0, sizeof(fadt));
    memcpy(fadt, "FACP", 4);
    put32(fadt + 4, len);
    put32(fadt + 40, dsdt);
    put32(fadt + 64, pm1a);
    put32(fadt + 68, pm1b);
}

/* The X_ GAS at `off`: space, width 16, then the address. */
static void fadt_gas(u32 off, u8 space, u64 addr)
{
    fadt[off] = space;
    fadt[off + 1] = 16;
    put64(fadt + off + 4, addr);
}

static void fadt_checks(void)
{
    struct acpi_s5 s5 = { 0 };
    u64 dsdt = 0;

    /* QEMU q35: FADT rev 3, PM1a at 0x604, no PM1b. */
    fadt_make(244, 0x604, 0, 0x7FFE0040U); fix_sum(fadt, 244);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) == NULL);
    TEST_ASSERT(s5.pm1a_cnt == 0x604 && s5.pm1b_cnt == 0 && dsdt == 0x7FFE0040U);

    /* A rev-1 FADT (116 bytes, no X_ fields) with a PM1b block. */
    fadt_make(116, 0x1004, 0x1084, 0x1000U); fix_sum(fadt, 116);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) == NULL);
    TEST_ASSERT(s5.pm1a_cnt == 0x1004 && s5.pm1b_cnt == 0x1084 && dsdt == 0x1000U);

    /* 32-bit fields 0: the X_ ones (SystemIO). */
    fadt_make(244, 0, 0, 0);
    fadt_gas(172, 1, 0x1804); fadt_gas(184, 1, 0x1884);
    put64(fadt + 140, 0x12345678ABULL); fix_sum(fadt, 244);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) == NULL);
    TEST_ASSERT(s5.pm1a_cnt == 0x1804 && s5.pm1b_cnt == 0x1884 && dsdt == 0x12345678ABULL);

    /* The 32-bit field wins over a different X_ one. */
    fadt_make(244, 0x604, 0, 0x1000U); fadt_gas(172, 1, 0x1804); fix_sum(fadt, 244);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) == NULL && s5.pm1a_cnt == 0x604);

    /* Fail safe, *out untouched: X_PM1a in memory space, no PM1a at all
     * (HW-reduced), a port above 0xFFFF, no DSDT, bad checksum, too short. */
    s5.pm1a_cnt = 0xAAAA;
    fadt_make(244, 0, 0, 0x1000U); fadt_gas(172, 0, 0x604); fix_sum(fadt, 244);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) != NULL);
    fadt_make(244, 0, 0, 0x1000U); fix_sum(fadt, 244);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) != NULL);
    fadt_make(244, 0x604, 0x10000, 0x1000U); fix_sum(fadt, 244);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) != NULL);
    fadt_make(244, 0x604, 0, 0); fix_sum(fadt, 244);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) != NULL);
    fadt_make(244, 0x604, 0, 0x1000U); fix_sum(fadt, 244); fadt[100] ^= 1;
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) != NULL);
    fadt_make(68, 0x604, 0, 0x1000U); fix_sum(fadt, 68);
    TEST_ASSERT(acpi_fadt_pm1(fadt, &s5, &dsdt) != NULL);
    TEST_ASSERT(s5.pm1a_cnt == 0xAAAA);
}

static u8 dsdt[128];

/* A DSDT: some AML before, `aml` (n bytes), some after; returns its length.
 * `cut` drops that many bytes from the end (a truncated table). */
static u32 dsdt_make(const u8 *aml, u32 n, u32 cut)
{
    static const u8 pre[] = { 0x10, 0x05, 0x5F, 0x53, 0x42, 0x5F };  /* Scope (_SB) */
    u32 len = 36 + sizeof(pre) + n - cut;

    memset(dsdt, 0, sizeof(dsdt));
    memcpy(dsdt, "DSDT", 4);
    memcpy(dsdt + 36, pre, sizeof(pre));
    memcpy(dsdt + 36 + sizeof(pre), aml, n);
    put32(dsdt + 4, len);
    fix_sum(dsdt, len);
    return len;
}

/* acpi_dsdt_s5 on a DSDT holding aml; on success SLP_TYPa/b must be a/b. */
static bool s5_is(const u8 *aml, u32 n, u32 cut, int a, int b)
{
    struct acpi_s5 s5 = { .slp_typ_a = 0xEE, .slp_typ_b = 0xEE };
    const char *why;

    dsdt_make(aml, n, cut);
    why = acpi_dsdt_s5(dsdt, &s5);
    if (a < 0)
        return why != NULL && s5.slp_typ_a == 0xEE;
    return why == NULL && s5.slp_typ_a == a && s5.slp_typ_b == b;
}

#define S5_IS(aml, cut, a, b) s5_is(aml, sizeof(aml), cut, a, b)

static void s5_checks(void)
{
    /* QEMU: Name (_S5, Package (0x04) { Zero, Zero, Zero, Zero }). */
    static const u8 qemu[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x04, 0, 0, 0, 0 };
    /* iasl, the guests' own table: Name (\_S5, Package (0x04) { 5, 5, Zero, Zero }). */
    static const u8 bytep[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x08, 0x04,
                                0x0A, 0x05, 0x0A, 0x05, 0, 0 };
    /* With the root prefix, OneOp then a BytePrefix 7, a two-element package. */
    static const u8 rooted[] = { 0x08, '\\', '_', 'S', '5', '_', 0x12, 0x05, 0x02, 0x01, 0x0A, 0x07 };
    /* A 2-byte PkgLength (0x40 | 2, 0x01: 2 + (1 << 4) = 18 bytes, itself
     * included): 14 elements. */
    static const u8 pkg2[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x42, 0x01, 0x0E, 0x0A, 0x03,
                               0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    /* A Method (_S5) reference first, then the Name: the Name counts. */
    static const u8 later[] = { 0x14, 0x06, '_', 'S', '5', '_', 0x00, 0xA4, 0x00,
                                0x08, '_', 'S', '5', '_', 0x12, 0x04, 0x02, 0x01, 0x00 };

    TEST_ASSERT(S5_IS(qemu, 0, 0, 0));
    TEST_ASSERT(S5_IS(bytep, 0, 5, 5));
    TEST_ASSERT(S5_IS(rooted, 0, 1, 7));
    TEST_ASSERT(S5_IS(pkg2, 0, 3, 0));
    TEST_ASSERT(S5_IS(later, 0, 1, 0));

    /* Truncated: the table ends inside the package, or inside the name. */
    TEST_ASSERT(S5_IS(qemu, 1, -1, -1));
    TEST_ASSERT(S5_IS(bytep, 3, -1, -1));
    TEST_ASSERT(S5_IS(qemu, 9, -1, -1));
    TEST_ASSERT(S5_IS(pkg2, 1, -1, -1));

    /* Wrong package: not a PackageOp, one element, a WordPrefix integer,
     * a value above 7, the integers past the PkgLength, OnesOp. */
    static const u8 notpkg[] = { 0x08, '_', 'S', '5', '_', 0x0A, 0x05 };
    static const u8 one[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x05, 0x01, 0x0A, 0x05, 0x00 };
    static const u8 word[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x07, 0x02, 0x0B, 0x05, 0x00, 0x00, 0x00 };
    static const u8 big[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x06, 0x02, 0x0A, 0x08, 0x00, 0x00 };
    static const u8 shortp[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x03, 0x02, 0x0A, 0x05, 0x00 };
    static const u8 ones[] = { 0x08, '_', 'S', '5', '_', 0x12, 0x04, 0x02, 0xFF, 0x00 };
    TEST_ASSERT(S5_IS(notpkg, 0, -1, -1));
    TEST_ASSERT(S5_IS(one, 0, -1, -1));
    TEST_ASSERT(S5_IS(word, 0, -1, -1));
    TEST_ASSERT(S5_IS(big, 0, -1, -1));
    TEST_ASSERT(S5_IS(shortp, 0, -1, -1));
    TEST_ASSERT(S5_IS(ones, 0, -1, -1));

    /* Missing name: only _S4_, or _S5_ not after a NameOp (a Method). */
    static const u8 s4[] = { 0x08, '_', 'S', '4', '_', 0x12, 0x06, 0x04, 0, 0, 0, 0 };
    static const u8 method[] = { 0x14, 0x06, '_', 'S', '5', '_', 0x00, 0xA4, 0x00 };
    TEST_ASSERT(S5_IS(s4, 0, -1, -1));
    TEST_ASSERT(S5_IS(method, 0, -1, -1));

    /* A bad checksum or signature fails before any scan. */
    {
        struct acpi_s5 s5;

        dsdt_make(qemu, sizeof(qemu), 0);
        dsdt[20] ^= 1;
        TEST_ASSERT(acpi_dsdt_s5(dsdt, &s5) != NULL);
        dsdt_make(qemu, sizeof(qemu), 0);
        memcpy(dsdt, "SSDT", 4);
        fix_sum(dsdt, 36 + 6 + sizeof(qemu));
        TEST_ASSERT(acpi_dsdt_s5(dsdt, &s5) != NULL);
    }
}

/* An MCFG of `n` entries { base, segment, start bus, end bus }, its
 * length `len` (0: as the entries make it). */
static u8 mcfg[128];

static void mcfg_make(const u64 (*e)[4], u32 n, u32 len)
{
    memset(mcfg, 0, sizeof(mcfg));
    memcpy(mcfg, "MCFG", 4);
    for (u32 i = 0; i < n; i++) {
        put64(mcfg + 44 + 16 * i, e[i][0]);
        mcfg[44 + 16 * i + 8] = (u8)e[i][1];
        mcfg[44 + 16 * i + 9] = (u8)(e[i][1] >> 8);
        mcfg[44 + 16 * i + 10] = (u8)e[i][2];
        mcfg[44 + 16 * i + 11] = (u8)e[i][3];
    }
    len = len != 0U ? len : 44 + 16 * n;
    put32(mcfg + 4, len);
    fix_sum(mcfg, len);
}

static void mcfg_checks(void)
{
    static const u64 q35[1][4] = { { 0xB0000000U, 0, 0, 255 } };
    static const u64 two[2][4] = { { 0xC0000000U, 1, 0, 255 }, { 0xE0000000U, 0, 0, 63 } };
    static const u64 twice[2][4] = { { 0xB0000000U, 0, 0, 127 }, { 0xE0000000U, 0, 128, 255 } };
    static const u64 seg1[1][4] = { { 0xB0000000U, 0x100, 0, 255 } };
    static const u64 flip[1][4] = { { 0xB0000000U, 0, 9, 8 } };
    struct acpi_mcfg c = { 0, 0, 0 };

    /* QEMU q35: one window, bus 0's address, buses 0-255 */
    mcfg_make(q35, 1, 0);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == 0 && c.base == 0xB0000000U && c.bus_lo == 0U &&
                c.bus_hi == 255U);
    /* another segment's entry is skipped for segment 0's */
    mcfg_make(two, 2, 0);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == 0 && c.base == 0xE0000000U && c.bus_hi == 63U);
    /* two for segment 0: the first */
    mcfg_make(twice, 2, 0);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == 0 && c.base == 0xB0000000U && c.bus_lo == 0U &&
                c.bus_hi == 127U);
    /* none for segment 0 (segment 0x100 is not 0), buses backwards, no entry */
    mcfg_make(seg1, 1, 0);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == -1);
    mcfg_make(flip, 1, 0);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == -1);
    mcfg_make(q35, 0, 0);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == -1);
    /* malformed: half an entry, shorter than its header, bad checksum,
     * another table */
    mcfg_make(q35, 1, 44 + 8);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == -1);
    mcfg_make(q35, 1, 40);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == -1);
    mcfg_make(q35, 1, 0);
    mcfg[50]++;
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == -1);
    mcfg_make(q35, 1, 0);
    memcpy(mcfg, "MCFH", 4);
    fix_sum(mcfg, 60);
    TEST_ASSERT(acpi_mcfg_parse(mcfg, &c) == -1);
}

int main(void)
{
    u8 ids[4];
    struct acpi_madt_info mi;

    /* QEMU-like: four enabled CPUs and one IOAPIC. */
    madt_begin();
    for (u8 i = 0; i < 4; i++)
        add_lapic(i, 1);
    add_ioapic(0xFEC00000U);
    madt_end();
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == 0);
    TEST_ASSERT(mi.n_ids == 4 && mi.n_enabled == 4 && ids[3] == 3);
    TEST_ASSERT(mi.ioapic_addr == 0xFEC00000U);
    TEST_ASSERT(mi.ioapic_gsi_base == 0U);

    /* A disabled LAPIC is skipped; more enabled CPUs than room are counted. */
    madt_begin();
    add_lapic(0, 1); add_lapic(1, 0); add_lapic(2, 1); add_lapic(3, 1);
    add_lapic(4, 1); add_lapic(5, 1);
    madt_end();
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == 0);
    TEST_ASSERT(mi.n_ids == 4 && mi.n_enabled == 5);
    TEST_ASSERT(ids[0] == 0 && ids[1] == 2 && ids[3] == 4);
    TEST_ASSERT(mi.ioapic_addr == 0);

    /* Bad checksum, wrong signature, an entry past the end, a zero length. */
    madt_begin(); add_lapic(0, 1); madt_end();
    madt[20] ^= 1;
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == -1);
    madt_begin(); add_lapic(0, 1); madt_end();
    memcpy(madt, "APIX", 4); fix_sum(madt, mlen);
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == -1);
    madt_begin(); add_lapic(0, 1); madt[mlen - 7] = 20; madt_end();
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == -1);
    madt_begin(); add_lapic(0, 1); madt[mlen - 7] = 0; madt_end();
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == -1);
    madt_begin(); mlen = 40; madt_end();                 /* header only, < 44 */
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == -1);
    madt_begin(); add_lapic(0, 1); mlen += 1; madt_end(); /* 1-byte tail */
    TEST_ASSERT(acpi_madt_parse(madt, ids, 4, &mi) == -1);

    /* pCPU numbering: the BSP is pCPU0 wherever the MADT lists it. */
    {
        const u8 madt_ids[4] = { 4, 7, 2, 9 };
        u8 out[3];

        TEST_ASSERT(acpi_pcpu_map(madt_ids, 4, 2, out, 3) == 3);
        TEST_ASSERT(out[0] == 2 && out[1] == 4 && out[2] == 7);
        TEST_ASSERT(acpi_pcpu_map(madt_ids, 0, 5, out, 3) == 1 && out[0] == 5);
    }

    /* XSDT walk: skips a table with the wrong signature, finds the MADT. */
    static u8 other[36], xsdt[36 + 16];
    madt_begin(); add_lapic(0, 1); madt_end();
    memcpy(other, "FACP", 4); put32(other + 4, 36); fix_sum(other, 36);
    memcpy(xsdt, "XSDT", 4); put32(xsdt + 4, sizeof(xsdt));
    put64(xsdt + 36, (u64)(uintptr_t)other);
    put64(xsdt + 44, (u64)(uintptr_t)madt);
    fix_sum(xsdt, sizeof(xsdt));
    TEST_ASSERT(acpi_root_find(xsdt, 8, "APIC") == madt);
    TEST_ASSERT(acpi_root_find(xsdt, 8, "HPET") == NULL);
    madt[20] ^= 1;                            /* a corrupt MADT is not returned */
    TEST_ASSERT(acpi_root_find(xsdt, 8, "APIC") == NULL);

    fadt_checks();
    s5_checks();
    mcfg_checks();

    printf("acpi_test: %d checks, %d failures\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
