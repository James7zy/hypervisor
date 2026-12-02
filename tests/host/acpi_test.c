/* SPDX-License-Identifier: BSD-3-Clause */
/* XL-019: the x86 MADT parser and root-table walk. */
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

    printf("acpi_test: %d checks, %d failures\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
