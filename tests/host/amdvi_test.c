/* SPDX-License-Identifier: BSD-3-Clause */
/* AMD-Vi formats -- the v1 I/O page table (indexing per level,
 * 2 MB and 4 KB leaves, teardown back to the pool), the device table
 * entries, IVRS parsing and event decoding. */
#include <string.h>
#include "host_test.h"
#include "../../hypervisor/arch/x86/svm/amdvi_tbl.h"

int tests_run;
int tests_failed;

static u64 mem[16][512] __attribute__((aligned(4096)));
static struct pg_pool pool;

/* The 2 MB leaf for IOVA 16 MB: root[0] -> level 3 [0] -> level 2 [8]. */
static u64 tbl_leaf2(const u64 *root)
{
    const u64 *l3 = (const u64 *)(uintptr_t)(root[0] & 0x000FFFFFFFFFF000ULL);
    const u64 *l2 = (const u64 *)(uintptr_t)(l3[0] & 0x000FFFFFFFFFF000ULL);

    return l2[8];
}

static void test_pt(void)
{
    u64 *root, pa = 0;

    TEST_ASSERT(pg_pool_init(&pool, mem, 16) == 0);
    root = pg_pool_alloc(&pool);

    /* A static VM's RAM: 2 MB at IOVA 16 MB -> 0x40200000, one 2 MB leaf
     * (root, level 3, level 2 tables). */
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x1000000U, 0x40200000U, 0x200000U) == 0);
    TEST_ASSERT(pg_pool_used(&pool) == 3U);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x11FF008U, &pa) == 0 && pa == 0x403FF008U);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x1000000U, &pa) == 0 && pa == 0x40200000U);
    TEST_ASSERT((tbl_leaf2(root) >> 60) == 7U);            /* FC, IR, IW */
    /* Outside the window: not mapped. */
    TEST_ASSERT(amdvi_pt_lookup(root, 0x2000000U, &pa) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_lookup(root, 0xFFF000U, &pa) == AMDVI_EINVAL);
    /* The root entry for IOVA 16 MB: a level-3 table, read / write. */
    TEST_ASSERT((root[0] & 0xE01U) == ((3U << 9) | 1U));
    TEST_ASSERT((root[0] >> 61) == 3U);

    /* Unaligned, empty, past 48 bits, overlapping: refused. */
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x3000800U, 0x1000U, 0x1000U) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x3000000U, 0x1000U, 0) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_map(&pool, root, 1ULL << 48, 0x1000U, 0x1000U) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x11FF000U, 0x1000U, 0x1000U) == AMDVI_EINVAL);

    /* Misaligned to 2 MB: 4 KB leaves, a level-1 table more. */
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x3001000U, 0x5000U, 0x2000U) == 0);
    TEST_ASSERT(pg_pool_used(&pool) == 4U);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x3002010U, &pa) == 0 && pa == 0x6010U);
    /* A post-launched VM's MEM_REGION UNMAP: the 4 KB leaves go, and
     * the table with the last of them; unmapped pages around them are fine. */
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x3000000U, 0x3000U) == 0);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x3001000U, &pa) == AMDVI_EINVAL &&
                amdvi_pt_lookup(root, 0x3002000U, &pa) == AMDVI_EINVAL);
    TEST_ASSERT(pg_pool_used(&pool) == 3U);
    /* So 2 MB fit where one page was: a table left behind refused them, and
     * the VM's devices were blocked. */
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x3001000U, 0x40001000U, 0x1000U) == 0);
    TEST_ASSERT(pg_pool_used(&pool) == 4U);              /* it had a table */
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x3001000U, 0x1000U) == 0);
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x3000000U, 0x40000000U, 0x200000U) == 0);
    TEST_ASSERT(pg_pool_used(&pool) == 3U);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x3001008U, &pa) == 0 && pa == 0x40001008U);
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x3000000U, 0x200000U) == 0);
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x3001000U, 0x7000U, 0x1000U) == 0);   /* again */
    TEST_ASSERT(amdvi_pt_lookup(root, 0x3001000U, &pa) == 0 && pa == 0x7000U);
    /* Part of a 2 MB leaf: refused, the leaf kept (no split). The whole
     * leaf, and an absent level-3 span (1 GB on), go. */
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x1001000U, 0x1000U) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x1000000U, 0x1000U) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x1001000U, &pa) == 0 && pa == 0x40201000U);
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x1000000U, 0x200000U) == 0);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x1000000U, &pa) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x40000000U, 0x40001000U) == 0);
    TEST_ASSERT(amdvi_pt_lookup(root, 0x3001000U, &pa) == 0);                    /* untouched */
    /* Unaligned, empty, past 48 bits: refused. */
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x3000800U, 0x1000U) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, 0x3000000U, 0) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_unmap(&pool, root, (1ULL << 48) - 0x1000U, 0x2000U) == AMDVI_EINVAL);
    TEST_ASSERT(amdvi_pt_map(&pool, root, 0x1000000U, 0x40200000U, 0x200000U) == 0);
    /* A different level-4 slot (IOVA 512 GB). */
    TEST_ASSERT(amdvi_pt_map(&pool, root, 1ULL << 39, 0x200000U, 0x400000U) == 0);
    TEST_ASSERT(amdvi_pt_lookup(root, (1ULL << 39) + 0x300000U, &pa) == 0 && pa == 0x500000U);

    amdvi_pt_teardown(&pool, root);
    TEST_ASSERT(pg_pool_used(&pool) == 1U);              /* the root is the caller's */
    {
        bool clear = true;

        for (u32 i = 0; i < 512U; i++)
            clear = clear && root[i] == 0U;
        TEST_ASSERT(clear);
    }

    /* Pool exhaustion: an error, and teardown still gives everything back. */
    struct pg_pool small;
    static u64 smem[2][512] __attribute__((aligned(4096)));

    TEST_ASSERT(pg_pool_init(&small, smem, 2) == 0);
    u64 *r = pg_pool_alloc(&small);

    TEST_ASSERT(amdvi_pt_map(&small, r, 0x1000000U, 0x40200000U, 0x200000U) == AMDVI_ENOMEM);
    amdvi_pt_teardown(&small, r);
    TEST_ASSERT(pg_pool_used(&small) == 1U);
}

static void test_dte(void)
{
    static u64 root[512] __attribute__((aligned(4096)));
    static u32 irt[AMDVI_IRT_N] __attribute__((aligned(128)));
    u64 d[4] = { ~0ULL, ~0ULL, ~0ULL, ~0ULL };

    amdvi_dte_blocked(d);
    TEST_ASSERT(d[0] == 3U && d[1] == 0U && d[2] == 0U && d[3] == 0U);
    TEST_ASSERT(amdvi_dte_irt(d) == NULL);                /* IV = 0: no table */
    amdvi_dte_attach(d, root, 2, irt);
    TEST_ASSERT((d[0] & 3U) == 3U);                       /* V, TV */
    TEST_ASSERT(((d[0] >> 9) & 7U) == 4U);                /* Mode 4 */
    TEST_ASSERT((d[0] & 0x000FFFFFFFFFF000ULL) == (u64)(uintptr_t)root);
    TEST_ASSERT((d[0] >> 61) == 3U);                      /* IR, IW */
    TEST_ASSERT(d[1] == 2U && d[3] == 0U);
    /* MSIs remapped through irt -- IV, IntTabLen 11 (2048
     * entries), the table's address in 51:6, IntCtl 10b; no pass bits
     * (NMI, INIT, ExtINT, LINT0 / 1 aborted). */
    TEST_ASSERT((d[2] & 1U) == 1U);
    TEST_ASSERT(((d[2] >> 1) & 0xFU) == 11U && (1U << 11) == AMDVI_IRT_N);
    TEST_ASSERT((d[2] & 0x000FFFFFFFFFFFC0ULL) == (u64)(uintptr_t)irt);
    TEST_ASSERT(((d[2] >> 60) & 3U) == 2U);
    TEST_ASSERT((d[2] & (0x7ULL << 56 | 0x3ULL << 62)) == 0U);
    TEST_ASSERT(d[2] == (1U | 11U << 1 | (u64)(uintptr_t)irt | 2ULL << 60));
    TEST_ASSERT(amdvi_dte_irt(d) == irt);
    d[2] = (d[2] & ~(3ULL << 60)) | 1ULL << 60;           /* IntCtl 01b (pass): not a table */
    TEST_ASSERT(amdvi_dte_irt(d) == NULL);
    d[2] &= ~(3ULL << 60);                                /* 00b (abort) */
    TEST_ASSERT(amdvi_dte_irt(d) == NULL);
    d[2] = ((u64)(uintptr_t)irt | 2ULL << 60);            /* IV = 0: the IOMMU ignores it */
    TEST_ASSERT(amdvi_dte_irt(d) == NULL);
    amdvi_dte_attach(d, root, 2, irt);
    amdvi_dte_released(d);                                /* detach, over the attached entry */
    TEST_ASSERT(d[0] == 3U && d[1] == 0U && d[3] == 0U);  /* V, TV; Mode 0, no IR / IW */
    TEST_ASSERT(d[2] == 1U);                              /* IV, IntCtl 00b, no table: aborted */
    TEST_ASSERT(amdvi_dte_irt(d) == NULL);
}

/* a 32-bit IRTE (GAEn = 0): RemapEn 0, IntType 4:2 fixed, DM 6
 * physical, GuestMode 7 clear, Destination 15:8, Vector 23:16. */
static void test_irte(void)
{
    TEST_ASSERT(amdvi_irte(0, 0x48) == 0x00480001U);
    TEST_ASSERT(amdvi_irte(3, 0x87) == 0x00870301U);
    TEST_ASSERT(amdvi_irte(0xFF, 0xFF) == 0x00FFFF01U);
    TEST_ASSERT((amdvi_irte(0x1FF, 0x1FF) & 0xFF0000FEU) == 0U);    /* nothing else set */
    TEST_ASSERT(amdvi_irte(0x1FF, 0) == 0x0000FF01U);                /* each field kept to its bits */
    TEST_ASSERT(amdvi_irte(0, 0x1FF) == 0x00FF0001U);
}

static u8 ivrs[128];

static void put16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put64(u8 *p, u64 v) { for (u32 i = 0; i < 8U; i++) p[i] = (u8)(v >> (8 * i)); }

/* QEMU's shape: IVHD 10h then 11h for the same IOMMU at 00:02.0. */
static u32 build(u64 base2, u16 seg2)
{
    memset(ivrs, 0, sizeof(ivrs));
    memcpy(ivrs, "IVRS", 4);
    ivrs[48] = 0x10; put16(ivrs + 50, 28); put16(ivrs + 52, 0x10);
    put64(ivrs + 56, 0xFED80000U);
    ivrs[48 + 28] = 0x11; put16(ivrs + 78, 44); put16(ivrs + 80, 0x10);
    put64(ivrs + 84, base2); put16(ivrs + 92, seg2);
    put16(ivrs + 4, 48 + 28 + 44);
    return 48 + 28 + 44;
}

static void test_ivrs(void)
{
    struct amdvi_ivhd h = { 0 };

    build(0xFED80000U, 0);
    TEST_ASSERT(amdvi_ivrs_parse(ivrs, &h) == 0 && h.base == 0xFED80000U && h.devid == 0x10);
    build(0xFED90000U, 0);                                /* a second IOMMU */
    TEST_ASSERT(amdvi_ivrs_parse(ivrs, &h) == -1);
    build(0xFED80000U, 1);                                /* segment 1 */
    TEST_ASSERT(amdvi_ivrs_parse(ivrs, &h) == -1);
    build(0xFED80000U, 0);
    put16(ivrs + 50, 2);                                  /* a block shorter than its header */
    TEST_ASSERT(amdvi_ivrs_parse(ivrs, &h) == -1);
    build(0xFED80000U, 0);
    put16(ivrs + 78, 200);                                /* a block past the table */
    TEST_ASSERT(amdvi_ivrs_parse(ivrs, &h) == -1);
    memset(ivrs + 48, 0, 72);
    put16(ivrs + 4, 48);                                  /* no IVHD */
    TEST_ASSERT(amdvi_ivrs_parse(ivrs, &h) == -1);
}

static void test_event(void)
{
    /* IO_PAGE_FAULT, dev 00:04.0, a write (flags RW = 0x20) at 32 MB. */
    u64 ev[2] = { (2ULL << 60) | (0x20ULL << 48) | 0x20U, 0x2000000U };
    struct amdvi_event e;

    amdvi_event_decode(ev, &e);
    TEST_ASSERT(e.type == AMDVI_EV_IO_PAGE_FAULT && e.devid == 0x20 && e.write &&
                e.addr == 0x2000000U);
    ev[0] &= ~(0x20ULL << 48);
    amdvi_event_decode(ev, &e);
    TEST_ASSERT(!e.write);
}

int main(void)
{
    test_pt();
    test_dte();
    test_irte();
    test_ivrs();
    test_event();
    printf("amdvi %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
