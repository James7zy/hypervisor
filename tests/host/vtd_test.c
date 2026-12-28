/* SPDX-License-Identifier: BSD-3-Clause */
/* VT-d formats -- the second-level table (npt.c's walker in
 * vtd_fmt: leaf and table bits, 2 MB / 4 KB leaves), the context entry,
 * the I/O APIC's interrupt remapping entries, DMAR parsing and fault
 * record decoding. */
#include <stdarg.h>
#include <string.h>
#include "host_test.h"
#include "../../hypervisor/arch/x86/vmx/vtd_tbl.h"

int tests_run;
int tests_failed;

/* the parser's last line (a scope left out) */
static char logged[128];
int printk(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    (void)vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    return 0;
}

/* vtd.c's: nothing to flush here, the test reads through the cache */
void vtd_publish(const u64 *t)
{
    (void)t;
}

#define ADDR 0x000FFFFFFFFFF000ULL

static u64 mem[16][512] __attribute__((aligned(4096)));
static struct pg_pool pool;

static const u64 *down(u64 e) { return (const u64 *)(uintptr_t)(e & ADDR); }

static void test_sl(void)
{
    u64 *root, pa = 0;
    bool fl = false;

    TEST_ASSERT(pg_pool_init(&pool, mem, 16) == 0);
    root = pg_pool_alloc(&pool);

    /* A static VM's RAM: 2 MB at GPA 16 MB -> 0x40200000, one 2 MB leaf. */
    TEST_ASSERT(npt_map(&vtd_fmt, &pool, root, 0x1000000U, 0x40200000U, 0x200000U,
                        VTD_SL_W, &fl) == 0 && fl);
    TEST_ASSERT(npt_lookup(root, 0x11FF008U, &pa) == 0 && pa == 0x403FF008U);
    TEST_ASSERT(npt_lookup(root, 0x2000000U, &pa) == NPT_EINVAL);
    /* Table entries R W (X, ignored in legacy mode); the leaf R W PS. */
    TEST_ASSERT((root[0] & ~ADDR) == 7U);
    TEST_ASSERT((down(root[0])[0] & ~ADDR) == 7U);
    TEST_ASSERT(down(down(root[0])[0])[8] == (0x40200000U | 0x80U | 3U));

    /* 4 KB leaves where the addresses are not 2 MB aligned: R W, no PS. */
    TEST_ASSERT(npt_map(&vtd_fmt, &pool, root, 0x3001000U, 0x5000U, 0x1000U, VTD_SL_W, &fl) == 0);
    TEST_ASSERT(down(down(down(root[0])[0])[24])[1] == (0x5000U | 3U));
    /* Read-only is a leaf with R alone. */
    TEST_ASSERT(npt_map(&vtd_fmt, &pool, root, 0x3002000U, 0x6000U, 0x1000U, 0, &fl) == 0);
    TEST_ASSERT(down(down(down(root[0])[0])[24])[2] == (0x6000U | 1U));
    /* An attribute VT-d has no use for (EPT's X): refused. */
    TEST_ASSERT(npt_map(&vtd_fmt, &pool, root, 0x3003000U, 0x7000U, 0x1000U, 1ULL << 2, &fl) ==
                NPT_EINVAL);

    npt_teardown(&pool, root);
    TEST_ASSERT(pg_pool_used(&pool) == 1U);
}

static void test_ctx(void)
{
    static u64 root[512] __attribute__((aligned(4096)));
    u64 ce[2] = { ~0ULL, ~0ULL };

    vtd_ctx_attach(ce, root, 2);
    TEST_ASSERT(ce[0] == ((u64)(uintptr_t)root | 1U));     /* P, TT 0, the root */
    TEST_ASSERT(ce[1] == ((2U << 8) | 2U));                /* DID 2, AW 48-bit */
    vtd_ctx_attach(ce, (const u64 *)(uintptr_t)((uintptr_t)root | 0xFFFU), 0xFFFF);
    TEST_ASSERT(ce[0] == ((u64)(uintptr_t)root | 1U));     /* low bits are not the pointer's */
    TEST_ASSERT(ce[1] == (0xFFFF00U | 2U));
}

static void test_ir(void)
{
    u64 e[2] = { ~0ULL, ~0ULL };

    /* ioapic.c's route of GSI 20 to APIC ID 3 (vector 0x44, fixed,
     * physical, level, active low, unmasked) from QEMU's I/O APIC
     * (0xff:0.0): IRTE P, TM level, vector, DST 3 in bits 15:8 of the
     * field; hi: the source id, SVT 01. The entry: vector, polarity,
     * trigger kept, the destination dropped, format 1, handle 20. */
    TEST_ASSERT(vtd_ir_ioapic(e, 0x44ULL | 0xA000U | (3ULL << 56), 20, 0xFF00U) ==
                (0x44ULL | 0xA000U | (1ULL << 48) | (20ULL << 49)));
    TEST_ASSERT(e[0] == (1U | (1U << 4) | (0x44ULL << 16) | (3ULL << 40)));
    TEST_ASSERT(e[1] == (0xFF00U | (1ULL << 18)));
    /* Masked stays masked; delivery mode (NMI, 100b) and logical
     * destination move to the IRTE, not the entry; handle bit 15 is the
     * entry's bit 11. */
    TEST_ASSERT(vtd_ir_ioapic(e, 0x10000ULL | 0x400U | 0x800U | 0x30U | (0xFFULL << 56), 0x8001U, 0x10U) ==
                (0x10000ULL | 0x30U | (1ULL << 48) | (1ULL << 49) | (1ULL << 11)));
    TEST_ASSERT(e[0] == (1U | (1U << 2) | (4U << 5) | (0x30ULL << 16) | (0xFFULL << 40)));
    TEST_ASSERT(e[1] == (0x10U | (1ULL << 18)));

    /* slot 3's MSI (handle 27) from edu at 0:4.0 to host vector
     * 0x4B on APIC ID 2: IRTE P, fixed, physical, edge, DST in 15:8 of the
     * field; hi: SID 0x20, SVT 01. Its address: 0xFEE, format bit 4,
     * handle in 19:5, SHV 0. */
    TEST_ASSERT(vtd_ir_msi(e, 2U, 0x4BU, 27U, 0x20U) == (0xFEE00010ULL | (27ULL << 5)));
    TEST_ASSERT(e[0] == (1U | (0x4BULL << 16) | (2ULL << 40)));
    TEST_ASSERT(e[1] == (0x20U | (1ULL << 18)));
    /* A 16-bit handle: bits 14:0 in 19:5, bit 15 in bit 2; out-of-range
     * vector and APIC ID bits do not leak into other fields. */
    TEST_ASSERT(vtd_ir_msi(e, 0x1FFU, 0x1FFU, 0xFFFFU, 0xFFFFU) ==
                (0xFEE00010ULL | (0x7FFFULL << 5) | (1ULL << 2)));
    TEST_ASSERT(e[0] == (1U | (0xFFULL << 16) | (0xFFULL << 40)));
    TEST_ASSERT(e[1] == (0xFFFFU | (1ULL << 18)));
    TEST_ASSERT(vtd_ir_msi(e, 0U, 0x48U, 0x8000U, 0U) == (0xFEE00010ULL | (1ULL << 2)));
}

static u8 dmar[160];

static void put16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put64(u8 *p, u64 v) { for (u32 i = 0; i < 8U; i++) p[i] = (u8)(v >> (8 * i)); }

/* QEMU 9.2's q35 shape: one DRHD (no INCLUDE_PCI_ALL; scopes: the I/O
 * APIC, 0:4.0, root port 0:5.0's hierarchy, 0:1f.3), then an RMRR. */
static void build(u8 flags, u16 seg)
{
    static const u8 sc[] = {
        3, 8, 0, 0, 0, 0xFF, 0, 0,  1, 8, 0, 0, 0, 0, 4, 0,
        2, 8, 0, 0, 0, 0, 5, 0,     1, 8, 0, 0, 0, 0, 0x1F, 3,
    };

    memset(dmar, 0, sizeof(dmar));
    memcpy(dmar, "DMAR", 4);
    dmar[36] = 47;                                          /* HAW - 1 */
    put16(dmar + 48, 0); put16(dmar + 50, 16 + sizeof(sc)); dmar[52] = flags;
    put16(dmar + 54, seg); put64(dmar + 56, 0xFED90000U);
    memcpy(dmar + 64, sc, sizeof(sc));
    put16(dmar + 96, 1); put16(dmar + 98, 32);              /* RMRR */
    put16(dmar + 4, 48 + 48 + 32);
}

/* Root port 0:5.0 bridges buses 1-2, the switch port 1:0.0 below it
 * bus 2; root port 0:6.0 has no buses yet (all multi-function bridges,
 * header type 0x81). 0:4.0, an endpoint, has BAR bytes where a bridge has
 * its bus numbers (3, 3). */
static u32 cfg(u16 bdf, u32 off, u32 size)
{
    static const struct { u16 bdf; u8 sec, sub; } br[] = { { 0x28, 1, 2 }, { 0x100, 2, 2 }, { 0x30, 0, 0 } };

    (void)size;
    for (u32 i = 0; i < 3U; i++)
        if (br[i].bdf == bdf)
            return off == 0x0EU ? 0x81U : off == 0x19U ? br[i].sec : off == 0x1AU ? br[i].sub : 0U;
    return bdf == 0x20U && (off == 0x19U || off == 0x1AU) ? 3U : 0U;
}

static void test_dmar(void)
{
    struct vtd_drhd d;

    build(0, 0);
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.base == 0xFED90000U && !d.all && d.n == 3U);
    TEST_ASSERT(d.n_ioapic == 1U && d.ioapic_sid == 0xFF00U);       /* bus 0xff, 0.0 */
    TEST_ASSERT(d.s[0].type == 1U && d.s[0].bdf == 0x20U);
    TEST_ASSERT(d.s[1].type == 2U && d.s[1].bdf == 0x28U);
    TEST_ASSERT(d.s[2].bdf == 0xFBU);
    /* Covered: the function, the bridge, every bus below it; not: 0:6.0,
     * bus 3, the scope's function on another bus. */
    TEST_ASSERT(vtd_drhd_covers(&d, 0x20U, cfg) && vtd_drhd_covers(&d, 0x28U, cfg));
    TEST_ASSERT(vtd_drhd_covers(&d, 0x100U, cfg) && vtd_drhd_covers(&d, 0x2FFU, cfg));
    TEST_ASSERT(!vtd_drhd_covers(&d, 0x30U, cfg) && !vtd_drhd_covers(&d, 0x300U, cfg));
    TEST_ASSERT(!vtd_drhd_covers(&d, 0x320U, cfg));
    d.s[2].type = 2U;                                       /* a bridge with no buses yet */
    TEST_ASSERT(!vtd_drhd_covers(&d, 0x30U, cfg));
    build(0, 0);
    dmar[64] = 4;                                           /* the I/O APIC scope is an HPET's */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.n_ioapic == 0U && d.n == 3U);
    build(0, 0);
    dmar[72] = 3;                                           /* 0:4.0's scope an I/O APIC's too */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.n_ioapic == 2U && d.ioapic_sid == 0x20U &&
                d.n == 2U);
    build(1, 0);                                            /* INCLUDE_PCI_ALL */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.all && vtd_drhd_covers(&d, 0x300U, cfg));
    build(0, 1);                                            /* segment 1 */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    build(0, 0);
    put16(dmar + 96, 0);                                    /* a second DRHD */
    put16(dmar + 98, 16); put16(dmar + 4, 48 + 48 + 16); put64(dmar + 104, 0xFED91000U);
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    build(0, 0);
    put16(dmar + 50, 2);                                    /* shorter than its header */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    build(0, 0);
    put16(dmar + 98, 200);                                  /* past the table */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    /* A longer path (VT-d 8.3.1): each hop but the last names a bridge on
     * the bus so far, whose secondary bus is the next; the firmware numbered
     * them (the PCI scan ran first). 0:1f.3's scope becomes 0 / 5.0 / 0.0:
     * root port 0:5.0, then 1:0.0. */
    build(0, 0);
    memmove(dmar + 98, dmar + 96, 32);
    dmar[89] = 10; dmar[94] = 5; dmar[95] = 0; dmar[96] = dmar[97] = 0;
    put16(dmar + 50, 16 + 34); put16(dmar + 4, 48 + 50 + 32);
    logged[0] = '\0';
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.n == 3U && d.s[2].type == 1U &&
                d.s[2].bdf == 0x100U && logged[0] == '\0');
    dmar[88] = 3;                                           /* an I/O APIC's path too */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.n_ioapic == 2U && d.ioapic_sid == 0x100U);
    dmar[88] = 2;                                           /* the switch port: bus 2 */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.s[2].type == 2U && d.s[2].bdf == 0x100U &&
                vtd_drhd_covers(&d, 0x200U, cfg) && !vtd_drhd_covers(&d, 0x300U, cfg));
    /* behind no bridge -- a function, an endpoint with bus bytes, a
     * bridge with no buses yet: a function's or a bridge's scope names
     * nothing, is left out and logged where it stopped; an I/O APIC's
     * refuses the table (one is there, and its IRTEs check its id) */
    for (u32 i = 0; i < 3U; i++) {
        static const u8 hop[3][2] = { { 0x1F, 3 }, { 4, 0 }, { 6, 0 } };
        static const char *const at[3] = { "0:1f.3", "0:4.0", "0:6.0" };
        char want[128];

        (void)snprintf(want, sizeof(want),
                       "[hv] VT-d: DMAR scope from bus 0x0 left out: %s is not a numbered bridge\n", at[i]);
        dmar[94] = hop[i][0]; dmar[95] = hop[i][1];
        logged[0] = '\0';
        TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.n == 2U && d.s[1].bdf == 0x28U &&
                    strcmp(logged, want) == 0);
        dmar[88] = 3;
        TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
        dmar[88] = 2;
    }
    /* three hops: 0:5.0, 1:0.0, then 2:3.1 */
    build(0, 0);
    memmove(dmar + 100, dmar + 96, 32);
    dmar[89] = 12; dmar[94] = 5; dmar[95] = 0; dmar[96] = 0; dmar[97] = 0; dmar[98] = 3; dmar[99] = 1;
    put16(dmar + 50, 16 + 36); put16(dmar + 4, 48 + 52 + 32);
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == 0 && d.s[2].bdf == 0x219U);
    /* 0:1f.3's path a hop and a half (0:5.0, then a device with no
     * function), then none: the DRHD and the table sized to match */
    build(0, 0);
    memmove(dmar + 97, dmar + 96, 32);
    dmar[89] = 9; dmar[94] = 5; dmar[95] = 0; dmar[96] = 0;
    put16(dmar + 50, 16 + 33); put16(dmar + 4, 48 + 49 + 32);
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    build(0, 0);
    memmove(dmar + 94, dmar + 96, 32);
    dmar[89] = 6;
    put16(dmar + 50, 16 + 30); put16(dmar + 4, 48 + 46 + 32);
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    build(0, 0);
    dmar[73] = 40;                                          /* a scope past its DRHD */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    build(0, 0);
    put64(dmar + 56, 0);                                    /* base 0 */
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
    build(0, 0);
    memmove(dmar + 48, dmar + 96, 32);                      /* an RMRR, no DRHD */
    put16(dmar + 4, 48 + 32);
    TEST_ASSERT(vtd_dmar_parse(dmar, &d, cfg) == -1);
}

static void test_fault(void)
{
    /* QEMU's record of 00:04.0 writing 32 MB with no translation
     * (reason 6, a not-present second-level entry): T clear. */
    struct vtd_fault f;

    vtd_fault_decode(0x2000000U, (1ULL << 63) | (6ULL << 32) | 0x20U, &f);
    TEST_ASSERT(f.f && f.write && f.reason == 6U && f.sid == 0x20U && f.addr == 0x2000000U);
    vtd_fault_decode(0x2000123U, (1ULL << 63) | (1ULL << 62) | (2ULL << 32) | 0x100U, &f);
    TEST_ASSERT(f.f && !f.write && f.reason == 2U && f.sid == 0x100U && f.addr == 0x2000000U);
    TEST_ASSERT(!f.intr);
    /* An MSI of 00:04.0 on handle 0x80, whose IRTE is not present
     * (reason 0x22): the handle in FI 63:48. Then a source id mismatch
     * (0x26), and reason 0x30 (scalable mode), not an interrupt's. */
    vtd_fault_decode(0x80ULL << 48, (1ULL << 63) | (0x22ULL << 32) | 0x20U, &f);
    TEST_ASSERT(f.f && f.intr && f.reason == 0x22U && f.sid == 0x20U && f.index == 0x80U);
    vtd_fault_decode(20ULL << 48, (1ULL << 63) | (0x26ULL << 32) | 0x20U, &f);
    TEST_ASSERT(f.intr && f.index == 20U);
    vtd_fault_decode(0, (1ULL << 63) | (0x30ULL << 32), &f);
    TEST_ASSERT(!f.intr);
    vtd_fault_decode(0, 0, &f);
    TEST_ASSERT(!f.f);
}

int main(void)
{
    test_sl();
    test_ctx();
    test_ir();
    test_dmar();
    test_fault();
    printf("vtd %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
