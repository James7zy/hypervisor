/* SPDX-License-Identifier: BSD-3-Clause */
/* the physical ITS's encodings -- each command's fields read
 * back the way QEMU's arm_gicv3_its.c extracts them (IHI0069 5.3), the
 * table register values and their sizes, the ID-register refusals, and
 * the MAPD bookkeeping of bind and unbind. */
#include "host_test.h"
#include "../../hypervisor/arch/arm64/irq/gic_its.h"

int tests_run;
int tests_failed;

#define V       (1ULL << 63)
#define OP(c)   ((c).w[0] & 0xFFULL)
#define DEV(c)  ((u32)((c).w[0] >> 32))

static void test_cmds(void)
{
    struct its_cmd c;

    its_mapd(&c, 0x10, 0xD5063200ULL, true);
    TEST_ASSERT(OP(c) == 0x08 && DEV(c) == 0x10 && (c.w[1] & 0x1F) == ITS_EVENT_BITS - 1U);
    TEST_ASSERT((c.w[2] & 0x000FFFFFFFFFFF00ULL) == 0xD5063200ULL && (c.w[2] & V) != 0 &&
                c.w[3] == 0);
    its_mapd(&c, 0x10, 0xD5063200ULL, false);
    TEST_ASSERT(OP(c) == 0x08 && DEV(c) == 0x10 && c.w[2] == 0);          /* V = 0 */

    its_mapc(&c, 3, 3);                                                    /* processor 3 */
    TEST_ASSERT(OP(c) == 0x09 && c.w[0] >> 8 == 0 && c.w[1] == 0);
    TEST_ASSERT((c.w[2] & 0xFFFF) == 3 && ((c.w[2] >> 16) & 0xFFFFFFFFFULL) == 3 &&
                (c.w[2] & V) != 0);
    its_mapc(&c, 1, 0x080C0000ULL >> 16);                                  /* PTA: an address */
    TEST_ASSERT((c.w[2] & 0x000FFFFFFFFF0000ULL) == 0x080C0000ULL && (c.w[2] & 0xFFFF) == 1);

    its_mapti(&c, 0x10, 2, ITS_LPI_BASE + 5, 1);
    TEST_ASSERT(OP(c) == 0x0A && DEV(c) == 0x10 && (u32)c.w[1] == 2 &&
                (u32)(c.w[1] >> 32) == 8197 && c.w[2] == 1 && c.w[3] == 0);

    its_discard(&c, 0xFF, 31);
    TEST_ASSERT(OP(c) == 0x0F && DEV(c) == 0xFF && c.w[1] == 31 && c.w[2] == 0);

    its_sync(&c, 2);
    TEST_ASSERT(OP(c) == 0x05 && c.w[0] >> 8 == 0 && c.w[2] == 2ULL << 16 && c.w[1] == 0);

    /* MOVI -- DeviceID [63:32], EventID [31:0] of the second
     * word, ICID [15:0] of the third. */
    its_movi(&c, 0xFF, 31, 0x12345);
    TEST_ASSERT(OP(c) == 0x01 && DEV(c) == 0xFF && c.w[0] >> 8 == 0xFFULL << 24 &&
                c.w[1] == 31 && c.w[2] == 0x2345 && c.w[3] == 0);
}

/* QEMU virt's: LPIs, 16 ID bits; ITS physical, 12-byte ITT entries, 16
 * EventID and DeviceID bits, CIL with 16 collection bits. */
#define GICD_OK  ((1U << 17) | (15U << 19))
#define GITS_OK  (1ULL | (11ULL << 4) | (15ULL << 8) | (15ULL << 13) | (1ULL << 36) | (15ULL << 32))

static void test_unusable(void)
{
    TEST_ASSERT(its_unusable(GICD_OK, GITS_OK, 4) == NULL);
    /* Devbits + 1 DeviceID bits, at most 16. */
    TEST_ASSERT(its_dev_bits(GITS_OK) == 16U);
    TEST_ASSERT(its_dev_bits((GITS_OK & ~(0x1FULL << 13)) | 7ULL << 13) == 8U);
    TEST_ASSERT(its_dev_bits((GITS_OK & ~(0x1FULL << 13)) | 31ULL << 13) == 16U);
    TEST_ASSERT(its_unusable(GICD_OK & ~(1U << 17), GITS_OK, 4) != NULL);          /* no LPIs */
    TEST_ASSERT(its_unusable((1U << 17) | (12U << 19), GITS_OK, 4) != NULL);       /* 13 ID bits */
    TEST_ASSERT(its_unusable((1U << 17) | (13U << 19), GITS_OK, 4) == NULL);       /* 14: enough */
    TEST_ASSERT(its_unusable(GICD_OK, GITS_OK & ~1ULL, 4) != NULL);                /* virtual only */
    TEST_ASSERT(its_unusable(GICD_OK, (GITS_OK & ~(0x1FULL << 8)) | 4ULL << 8, 4) != NULL);
    TEST_ASSERT(its_unusable(GICD_OK, (GITS_OK & ~(0x1FULL << 8)) | 5ULL << 8, 4) == NULL);
    /* DeviceIDs cover the root bus: 8 bits on bus 0, 15 on bus 0x40. */
    TEST_ASSERT(ITS_DEV_MIN_BITS == (CONFIG_PCI_ROOT_BUS == 0U ? 8U : 15U));
    TEST_ASSERT(its_unusable(GICD_OK, (GITS_OK & ~(0x1FULL << 13)) |
                             (u64)(ITS_DEV_MIN_BITS - 2U) << 13, 4) != NULL);
    TEST_ASSERT(its_unusable(GICD_OK, (GITS_OK & ~(0x1FULL << 13)) |
                             (u64)(ITS_DEV_MIN_BITS - 1U) << 13, 4) == NULL);
    /* CIL: 2^(CIDbits + 1) collections; without CIL, 16 bits. */
    TEST_ASSERT(its_unusable(GICD_OK, (GITS_OK & ~(0xFULL << 32)) | 1ULL << 32, 4) == NULL);
    TEST_ASSERT(its_unusable(GICD_OK, (GITS_OK & ~(0xFULL << 32)), 4) != NULL);
    TEST_ASSERT(its_unusable(GICD_OK, (GITS_OK & ~(0x1FULL << 32)), 4) == NULL);
}

static void test_rdbase(void)
{
    u64 gicr_typer = (u64)3 << 8 | 1;                    /* processor 3, PLPIS */

    TEST_ASSERT(its_rdbase(GITS_OK, gicr_typer, 0x08100000ULL) == 3);
    TEST_ASSERT(its_rdbase(GITS_OK | 1ULL << 19, gicr_typer, 0x08100000ULL) == 0x0810);
}

static void test_baser(void)
{
    const u64 dev = 1ULL << 56 | 7ULL << 48, coll = 4ULL << 56 | 7ULL << 48;  /* 8-byte entries */
    const u64 attr = 1ULL << 59;
    u64 b;

    /* 256 devices x 8 bytes: one page of each size. */
    b = its_baser(dev, 0, 0xD5040000ULL, 256U, ITS_TABLE_MAX);
    TEST_ASSERT(b == (V | attr | dev | 0xD5040000ULL));                  /* Size 0: one page */
    b = its_baser(dev, 2, 0xD5040000ULL, 256U, ITS_TABLE_MAX);
    TEST_ASSERT(b == (V | attr | dev | 2ULL << 8 | 0xD5040000ULL));
    TEST_ASSERT(GITS_BASER_TYPE(b) == GITS_BASER_DEVICE && (b & 1ULL << 62) == 0);  /* flat */
    TEST_ASSERT(GITS_BASER_TYPE(its_baser(coll, 1, 0xD5050000ULL, 4, ITS_TABLE_MAX)) == GITS_BASER_COLL);
    /* 32-byte entries: two 4 KB pages, one 16 KB page. */
    b = its_baser(1ULL << 56 | 31ULL << 48, 0, 0xD5040000ULL, 256U, ITS_TABLE_MAX);
    TEST_ASSERT((b & 0xFF) == 1 && (b & 0xFFFFFFFFF000ULL) == 0xD5040000ULL);
    TEST_ASSERT((its_baser(1ULL << 56 | 31ULL << 48, 1, 0xD5040000ULL, 256U, ITS_TABLE_MAX) & 0xFF) == 0);
    /* Writable bits the register held are not carried over; past the
     * 64 KB slot, or a page size code beyond 64 KB, is refused. */
    TEST_ASSERT(its_baser(dev | 0x123ULL | 1ULL << 62, 0, 0xD5040000ULL, 256U, ITS_TABLE_MAX) ==
                (V | attr | dev | 0xD5040000ULL));
    TEST_ASSERT(its_baser(dev, 0, 0xD5040000ULL, 0x2001, ITS_TABLE_MAX) == 0);           /* 64 KB + 8 */
    TEST_ASSERT(its_baser(dev, 0, 0xD5040000ULL, 0x2000, ITS_TABLE_MAX) != 0);
    TEST_ASSERT(its_baser(dev, 3, 0xD5040000ULL, 256U, ITS_TABLE_MAX) == 0);
    /* the Device table's own slot holds 2^16 8-byte entries,
     * not 2^16 16-byte ones (the driver then tries 15 bits). */
    TEST_ASSERT(its_baser(dev, 0, 0xD5040000ULL, 1U << 16, ITS_DEV_TABLE_MAX) != 0);
    TEST_ASSERT(its_baser(1ULL << 56 | 15ULL << 48, 0, 0xD5040000ULL, 1U << 16, ITS_DEV_TABLE_MAX) == 0);
    TEST_ASSERT(its_baser(1ULL << 56 | 15ULL << 48, 0, 0xD5040000ULL, 1U << 15, ITS_DEV_TABLE_MAX) != 0);
    /* The LPI tables cover INTIDs below 16384. */
    TEST_ASSERT(ITS_PROP_SIZE == 8192U && ITS_PEND_SIZE == 2048U && ITS_ITT_SIZE >= 32U * 16U);
}

static void test_bind(void)
{
    struct its_cmd c[ITS_BATCH];
    u8 n = 0;

    /* First event of 00:02.0: MAPD (its ITT) first, then MAPTI, INV, SYNC. */
    TEST_ASSERT(its_bind_cmds(c, &n, 0x10, 0, ITS_LPI_BASE, 2, 0xD5063200ULL, 2) == 4 && n == 1);
    TEST_ASSERT(OP(c[0]) == 0x08 && (c[0].w[2] & V) != 0 && DEV(c[0]) == 0x10 &&
                (c[0].w[2] & 0x000FFFFFFFFFFF00ULL) == 0xD5063200ULL);
    TEST_ASSERT(OP(c[1]) == 0x0A && (u32)c[1].w[1] == 0 && (u32)(c[1].w[1] >> 32) == 8192 &&
                c[1].w[2] == 2);
    TEST_ASSERT(OP(c[2]) == 0x0C && DEV(c[2]) == 0x10 && c[2].w[1] == 0 && c[2].w[2] == 0);
    TEST_ASSERT(OP(c[3]) == 0x05 && c[3].w[2] == 2ULL << 16);
    /* A second vector: the ITT is already there. */
    TEST_ASSERT(its_bind_cmds(c, &n, 0x10, 1, ITS_LPI_BASE + 7, 2, 0xD5063200ULL, 2) == 3 && n == 2);
    TEST_ASSERT(OP(c[0]) == 0x0A && (u32)(c[0].w[1] >> 32) == 8199 &&
                OP(c[1]) == 0x0C && c[1].w[1] == 1 && OP(c[2]) == 0x05);
    /* Unbinding one of two keeps the ITT; the last one drops it. */
    TEST_ASSERT(its_unbind_cmds(c, &n, 0x10, 0, 2) == 2 && n == 1);
    TEST_ASSERT(OP(c[0]) == 0x0F && DEV(c[0]) == 0x10 && c[0].w[1] == 0 && OP(c[1]) == 0x05);
    TEST_ASSERT(its_unbind_cmds(c, &n, 0x10, 1, 2) == 3 && n == 0);
    TEST_ASSERT(OP(c[0]) == 0x0F && c[0].w[1] == 1 && OP(c[1]) == 0x08 && DEV(c[1]) == 0x10 &&
                (c[1].w[2] & V) == 0 && OP(c[2]) == 0x05);
    /* a move is MOVI to the new collection; a SYNC names the redistributor
     * the event left (PTA: its address). */
    its_movi(&c[0], 0x10, 3, 2);
    its_sync(&c[1], 0x080C0000ULL >> 16);
    TEST_ASSERT(OP(c[0]) == 0x01 && DEV(c[0]) == 0x10 && c[0].w[1] == 3 && c[0].w[2] == 2);
    TEST_ASSERT(OP(c[1]) == 0x05 && c[1].w[2] == 0x080C0000ULL);
    TEST_ASSERT(4U <= ITS_BATCH);
}

/* a device keeps its ITT; a new one takes the first free;
 * the last event gone, another device reuses it; a full pool is refused. */
static void test_itt_pick(void)
{
    struct its_itt pool[3] = { 0 };

    TEST_ASSERT(its_itt_pick(pool, 3, 0x100) == 0);
    pool[0] = (struct its_itt){ 0x100, 1 };
    TEST_ASSERT(its_itt_pick(pool, 3, 0x100) == 0);
    TEST_ASSERT(its_itt_pick(pool, 3, 0x10) == 1);
    pool[1] = (struct its_itt){ 0x10, 2 };
    pool[0].n_ev = 0;                                       /* 0x100 unbound */
    TEST_ASSERT(its_itt_pick(pool, 3, 0x100) == 0 && its_itt_pick(pool, 3, 0x20) == 0);
    TEST_ASSERT(its_itt_pick(pool, 3, 0x10) == 1);
    pool[0] = (struct its_itt){ 0x20, 1 };
    pool[2] = (struct its_itt){ 0x30, 1 };
    TEST_ASSERT(its_itt_pick(pool, 3, 0x40) == 3 && its_itt_pick(pool, 3, 0x30) == 2);
}

int main(void)
{
    test_cmds();
    test_unusable();
    test_rdbase();
    test_baser();
    test_bind();
    test_itt_pick();
    printf("gic_its %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
