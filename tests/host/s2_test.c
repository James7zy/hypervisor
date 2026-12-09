/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Stage-2 table pool + map/unmap/protect. Everything the guest
 * sees about a Stage-2 mapping is a descriptor in memory, so the whole API is
 * asserted here; the arch side only adds registers and TLB maintenance
 * (arch/arm64/mmu/stage2.c).
 */
#include <s2_table.h>
#include <vm_mem.h>
#include "host_test.h"

int tests_run;
int tests_failed;

/*
 * Descriptor bits asserted literally, from ARM DDI0487 D8.2.6 (stage-2 block
 * and page descriptor): MemAttr[3:0] at [5:2], S2AP[1:0] at [7:6], SH[1:0] at
 * [9:8], AF at [10], output address at [47:12], XN at [54]. Changing the
 * encoding changes what the guest sees, so the test spells the values out
 * instead of reusing the implementation's macros.
 */
#define DESC_BLOCK    0x1ULL
#define DESC_TABLE    0x3ULL            /* [1:0]=0b11 at L1/L2 = table */
#define DESC_PAGE     0x3ULL            /* [1:0]=0b11 at L3 = page     */
#define DESC_DEV      (0x1ULL << 2)     /* Device-nGnRE                */
#define DESC_NORM     (0xFULL << 2)     /* Normal WB, RW-allocate      */
#define DESC_NC       (0x5ULL << 2)     /* Normal Non-cacheable        */
#define DESC_FWB_WB   (0x6ULL << 2)     /* FEAT_S2FWB: force write-back */
#define DESC_S2AP_RW  (0x3ULL << 6)
#define DESC_S2AP_RO  (0x1ULL << 6)
#define DESC_SH_OSH   (0x2ULL << 8)
#define DESC_SH_ISH   (0x3ULL << 8)
#define DESC_AF       (1ULL << 10)
#define DESC_XN       (1ULL << 54)
#define DESC_OA(d)    ((d) & 0x0000FFFFFFFFF000ULL)

#define PAGE_4K   0x1000ULL
#define BLOCK_2M  0x200000ULL
#define BLOCK_1G  0x40000000ULL

static u64 pool_mem[8 * 512] __attribute__((aligned(4096)));
static u64 root[512] __attribute__((aligned(4096)));
static struct pg_pool pool;

/* Fresh empty root + an 8-page pool. */
static void reset(void)
{
    for (u32 i = 0; i < 512U; i++)
        root[i] = 0;
    TEST_ASSERT(pg_pool_init(&pool, pool_mem, 8) == 0);
}

/* Pages still free, measured by draining and giving back. */
static u32 pool_free_pages(struct pg_pool *p)
{
    u64 *taken[PG_POOL_PAGES];
    u32 n = 0;

    while (n < (u32)PG_POOL_PAGES && (taken[n] = pg_pool_alloc(p)) != NULL)
        n++;
    for (u32 i = 0; i < n; i++)
        pg_pool_free(p, taken[i]);
    return n;
}

static void pool_case(void)
{
    struct pg_pool p;
    u64 *a, *b, *c;

    /* 0 pages or more than the struct can track is a configuration bug, not
     * a smaller pool: reject, never clamp. */
    TEST_ASSERT(pg_pool_init(&p, pool_mem, 0) == S2_EINVAL);
    TEST_ASSERT(pg_pool_init(&p, pool_mem, PG_POOL_PAGES + 1) == S2_EINVAL);
    /* Table addresses come from descriptor bits [47:12]: 4 KB alignment is
     * not negotiable. */
    TEST_ASSERT(pg_pool_init(&p, (u8 *)pool_mem + 8, 4) == S2_EINVAL);

    TEST_ASSERT(pg_pool_init(&p, pool_mem, 3) == 0);
    a = pg_pool_alloc(&p);
    b = pg_pool_alloc(&p);
    c = pg_pool_alloc(&p);
    TEST_ASSERT(a != NULL && b != NULL && c != NULL);
    TEST_ASSERT(a != b && b != c && a != c);
    TEST_ASSERT(pg_pool_alloc(&p) == NULL);         /* exhausted, not wrapped */

    /* A freed page is reusable and comes back zeroed: no leak, and no
     * previous owner's descriptors left behind. */
    a[0] = 0xDEADULL;
    pg_pool_free(&p, a);
    TEST_ASSERT(pg_pool_alloc(&p) == a);
    TEST_ASSERT(a[0] == 0);
    TEST_ASSERT(pg_pool_alloc(&p) == NULL);

    pg_pool_free(&p, b);
    pg_pool_free(&p, c);
    pg_pool_free(&p, a);
    TEST_ASSERT(pool_free_pages(&p) == 3);
}

/* A 128 MB device range with 2 MB granularity: one L2 table, 64 blocks. */
static void map_block_case(void)
{
    const u64 want = DESC_BLOCK | DESC_DEV | DESC_S2AP_RW | DESC_SH_OSH |
                     DESC_AF | DESC_XN;
    bool flush = false;
    u64 *l2;

    reset();
    TEST_ASSERT(s2_map(root, &pool, 0, 0, 64ULL * BLOCK_2M,
                       S2_ATTR_DEVICE_nGnRE | S2_PROT_RW | S2_XN, &flush) == 0);
    TEST_ASSERT(flush);                     /* the guest must see the change */
    TEST_ASSERT((root[0] & 0x3ULL) == DESC_TABLE);
    TEST_ASSERT(root[1] == 0);              /* only the requested range */

    l2 = (u64 *)(uintptr_t)DESC_OA(root[0]);
    TEST_ASSERT(l2[0] == (0ULL | want));
    TEST_ASSERT(l2[1] == (BLOCK_2M | want));
    TEST_ASSERT(l2[63] == (63ULL * BLOCK_2M | want));
    TEST_ASSERT(l2[64] == 0);               /* past the range: unmapped */
    TEST_ASSERT(pool_free_pages(&pool) == 7);   /* exactly one table page */
}

/* A 1 GB-aligned range stays a level-1 block: no table page at all. */
static void map_1g_case(void)
{
    bool flush = false;

    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(flush);
    TEST_ASSERT(root[0] == 0);
    TEST_ASSERT(root[1] == (0x80000000ULL | DESC_BLOCK | DESC_NORM |
                            DESC_S2AP_RW | DESC_SH_ISH | DESC_AF));
    TEST_ASSERT(root[2] == 0);
    TEST_ASSERT(pool_free_pages(&pool) == 8);
}

/* A single 4 KB page needs L2 + L3; unmap gives both pages back. */
static void map_page_case(void)
{
    const u64 want = DESC_PAGE | DESC_NORM | DESC_S2AP_RW | DESC_SH_ISH |
                     DESC_AF | DESC_XN;
    bool flush = false;
    u64 *l2, *l3;

    reset();
    TEST_ASSERT(s2_map(root, &pool, BLOCK_2M, BLOCK_2M, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW | S2_XN, &flush) == 0);
    TEST_ASSERT(flush);
    TEST_ASSERT((root[0] & 0x3ULL) == DESC_TABLE);
    l2 = (u64 *)(uintptr_t)DESC_OA(root[0]);
    TEST_ASSERT((l2[1] & 0x3ULL) == DESC_TABLE);
    l3 = (u64 *)(uintptr_t)DESC_OA(l2[1]);
    TEST_ASSERT(l3[0] == (BLOCK_2M | want));
    TEST_ASSERT(pool_free_pages(&pool) == 6);

    /* Unmap reclaims both table pages: the L1 entry is invalid again. */
    flush = false;
    TEST_ASSERT(s2_unmap(root, &pool, BLOCK_2M, PAGE_4K, &flush) == 0);
    TEST_ASSERT(flush);
    TEST_ASSERT(root[0] == 0);
    TEST_ASSERT(pool_free_pages(&pool) == 8);
    /* Unmapping what is not there is an error, not a silent success. */
    TEST_ASSERT(s2_unmap(root, &pool, BLOCK_2M, PAGE_4K, &flush) == S2_EINVAL);
}

static void protect_case(void)
{
    const u64 rw = 0x80000000ULL | DESC_BLOCK | DESC_NORM | DESC_S2AP_RW |
                   DESC_SH_ISH | DESC_AF;
    bool flush = false;

    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(root[1] == rw);

    /* Write protection is S2AP, and the output address never moves. */
    TEST_ASSERT(s2_protect(root, &pool, 0x40000000ULL, BLOCK_1G,
                           S2_ATTR_NORMAL_WB | S2_PROT_RO | S2_XN,
                           &flush) == 0);
    TEST_ASSERT(flush);
    TEST_ASSERT(DESC_OA(root[1]) == 0x80000000ULL);
    TEST_ASSERT((root[1] & (0x3ULL << 6)) == DESC_S2AP_RO);
    TEST_ASSERT((root[1] & DESC_XN) == DESC_XN);
    TEST_ASSERT((root[1] & 0x3ULL) == DESC_BLOCK);

    /* Same attributes again: nothing changed, nothing to flush. */
    flush = false;
    TEST_ASSERT(s2_protect(root, &pool, 0x40000000ULL, BLOCK_1G,
                           S2_ATTR_NORMAL_WB | S2_PROT_RO | S2_XN,
                           &flush) == 0);
    TEST_ASSERT(!flush);

    /* Unmapped range: error (see split_case for partial ranges). */
    TEST_ASSERT(s2_protect(root, &pool, 0x00100000ULL, PAGE_4K,
                           S2_ATTR_NORMAL_WB | S2_PROT_RO, &flush) == S2_EINVAL);
}

/* 真实 L3 叶：RO/XN 独立设置/清除，保留 OA/类型与邻页，no-op 不 flush。 */
static void protect_page_case(void)
{
    const u32 attrs[] = { S2_PROT_RO, S2_PROT_RO | S2_XN,
                          S2_PROT_RW | S2_XN, S2_PROT_RW };
    const u64 permissions[] = { DESC_S2AP_RO, DESC_S2AP_RO | DESC_XN,
                               DESC_S2AP_RW | DESC_XN, DESC_S2AP_RW };
    bool flush = false;
    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40200000, 0x80200000, 3 * PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    u64 *l2 = (u64 *)(uintptr_t)DESC_OA(root[1]);
    u64 *l3 = (u64 *)(uintptr_t)DESC_OA(l2[1]);
    u64 left = l3[0], right = l3[2];
    for (u32 i = 0; i < 4; i++) {
        flush = false;
        TEST_ASSERT(s2_protect(root, &pool, 0x40201000, PAGE_4K,
                               S2_ATTR_NORMAL_WB | attrs[i], &flush) == 0);
        TEST_ASSERT(flush);
        TEST_ASSERT(l3[1] == (0x80201000ULL | DESC_PAGE | DESC_NORM |
                              DESC_SH_ISH | DESC_AF | permissions[i]));
        TEST_ASSERT(l3[0] == left && l3[2] == right);
        flush = false;
        TEST_ASSERT(s2_protect(root, &pool, 0x40201000, PAGE_4K,
                               S2_ATTR_NORMAL_WB | attrs[i], &flush) == 0);
        TEST_ASSERT(!flush);
    }
}

/* unmap/protect inside a block split it; map onto a mapped
 * address is still refused. */
#define NORM_RW (DESC_NORM | DESC_S2AP_RW | DESC_SH_ISH | DESC_AF)
static bool maps(u64 ipa, u64 pa)
{
    u64 got = 0;
    return s2_lookup(root, ipa, &got) == 0 && got == pa;
}

static void split_case(void)
{
    bool flush = false;
    u64 before;

    /* Map onto an existing block: refused, untouched. */
    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    before = root[1];
    TEST_ASSERT(s2_map(root, &pool, 0x40100000ULL, 0x80100000ULL, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == S2_EINVAL);
    TEST_ASSERT(root[1] == before && pg_pool_used(&pool) == 0);

    /* Unmap one page inside the 1 GB block: L1 -> L2 blocks -> L3 pages for
     * the 2 MB around it; every other address translates as before. */
    flush = false;
    TEST_ASSERT(s2_unmap(root, &pool, 0x40100000ULL, PAGE_4K, &flush) == 0);
    TEST_ASSERT(flush && pg_pool_used(&pool) == 2);
    TEST_ASSERT(!maps(0x40100000ULL, 0x80100000ULL));
    TEST_ASSERT(maps(0x40000000ULL, 0x80000000ULL) && maps(0x40101000ULL, 0x80101000ULL));
    TEST_ASSERT(maps(0x400FF123ULL, 0x800FF123ULL) && maps(0x7FFFF000ULL, 0xBFFFF000ULL));
    TEST_ASSERT((root[1] & 0x3ULL) == DESC_TABLE);
    u64 *l2 = (u64 *)(uintptr_t)DESC_OA(root[1]);
    TEST_ASSERT(l2[1] == (0x80200000ULL | DESC_BLOCK | NORM_RW));     /* still a block */
    TEST_ASSERT((l2[0] & 0x3ULL) == DESC_TABLE);
    u64 *l3 = (u64 *)(uintptr_t)DESC_OA(l2[0]);
    TEST_ASSERT(l3[0x100] == 0);
    TEST_ASSERT(l3[0x101] == (0x80101000ULL | DESC_PAGE | NORM_RW));

    /* Protect one page inside a 2 MB block: only that page changes. */
    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, BLOCK_2M,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(pg_pool_used(&pool) == 1);
    flush = false;
    TEST_ASSERT(s2_protect(root, &pool, 0x40001000ULL, PAGE_4K,
                           S2_ATTR_NORMAL_WB | S2_PROT_RO | S2_XN, &flush) == 0);
    TEST_ASSERT(flush && pg_pool_used(&pool) == 2);
    l2 = (u64 *)(uintptr_t)DESC_OA(root[1]);
    l3 = (u64 *)(uintptr_t)DESC_OA(l2[0]);
    TEST_ASSERT(l3[1] == (0x80001000ULL | DESC_PAGE | DESC_NORM | DESC_S2AP_RO |
                          DESC_SH_ISH | DESC_AF | DESC_XN));
    TEST_ASSERT(l3[0] == (0x80000000ULL | DESC_PAGE | NORM_RW));
    TEST_ASSERT(l3[2] == (0x80002000ULL | DESC_PAGE | NORM_RW));

    /* A range with a hole: refused before anything changes. */
    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_map(root, &pool, 0x40002000ULL, 0x80002000ULL, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_unmap(root, &pool, 0x40000000ULL, 3 * PAGE_4K, &flush) == S2_EINVAL);
    TEST_ASSERT(s2_protect(root, &pool, 0x40000000ULL, 3 * PAGE_4K,
                           S2_ATTR_NORMAL_WB | S2_PROT_RO, &flush) == S2_EINVAL);
    TEST_ASSERT(maps(0x40000000ULL, 0x80000000ULL) && maps(0x40002000ULL, 0x80002000ULL));
    l2 = (u64 *)(uintptr_t)DESC_OA(root[1]);
    l3 = (u64 *)(uintptr_t)DESC_OA(l2[0]);
    TEST_ASSERT(l3[0] == (0x80000000ULL | DESC_PAGE | NORM_RW));

    /* Splitting runs out of table pages: S2_ENOMEM, translation unchanged. */
    struct pg_pool small;
    for (u32 i = 0; i < 512U; i++)
        root[i] = 0;
    TEST_ASSERT(pg_pool_init(&small, pool_mem, 1) == 0);
    TEST_ASSERT(s2_map(root, &small, 0x40000000ULL, 0x80000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    flush = false;
    TEST_ASSERT(s2_unmap(root, &small, 0x40100000ULL, PAGE_4K, &flush) == S2_ENOMEM);
    TEST_ASSERT(maps(0x40100000ULL, 0x80100000ULL) && maps(0x7FE00000ULL, 0xBFE00000ULL));
    /* The L1 split happened (one page kept) and is reported: the shape
     * changed, so the caller must still invalidate before the VM runs. */
    TEST_ASSERT(pg_pool_used(&small) == 1 && flush);
}

/* a failed map leaves nothing behind, table pages included. */
static void map_rollback_case(void)
{
    struct pg_pool small;
    bool flush = false;

    /* Crossing a 1 GB boundary needs L2 + L3 on each side: 4 pages; 3 are
     * not enough, and the first page and every table come back. */
    for (u32 i = 0; i < 512U; i++)
        root[i] = 0;
    TEST_ASSERT(pg_pool_init(&small, pool_mem, 3) == 0);
    TEST_ASSERT(s2_map(root, &small, 0x7FFFF000ULL, 0x1000ULL, 2 * PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == S2_ENOMEM);
    TEST_ASSERT(pg_pool_used(&small) == 0 && root[1] == 0 && root[2] == 0);
    TEST_ASSERT(s2_lookup(root, 0x7FFFF000ULL, &(u64){ 0 }) == S2_EINVAL);

    /* Running into an existing page: the prefix is undone, the old page
     * stays, and so do only its tables. */
    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40002000ULL, 0x90002000ULL, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, 4 * PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == S2_EINVAL);
    TEST_ASSERT(!maps(0x40000000ULL, 0x80000000ULL) && !maps(0x40001000ULL, 0x80001000ULL));
    TEST_ASSERT(maps(0x40002000ULL, 0x90002000ULL) && pg_pool_used(&pool) == 2);

    /* Map / unmap cycles leak no table pages. */
    reset();
    for (u32 i = 0; i < 100; i++) {
        TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL + i * BLOCK_2M, 0x80000000ULL,
                           3 * PAGE_4K, S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
        TEST_ASSERT(s2_unmap(root, &pool, 0x40000000ULL + i * BLOCK_2M, 3 * PAGE_4K,
                             &flush) == 0);
    }
    TEST_ASSERT(pg_pool_used(&pool) == 0 && root[1] == 0);
}

/* Blocks and pages in one call: the first 2 MB as a block, the rest as pages. */
static void mixed_case(void)
{
    bool flush = false;
    u64 *l2, *l3;

    reset();
    TEST_ASSERT(s2_map(root, &pool, 0, 0, BLOCK_2M + PAGE_4K * 2ULL,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    l2 = (u64 *)(uintptr_t)DESC_OA(root[0]);
    TEST_ASSERT((l2[0] & 0x3ULL) == DESC_BLOCK);
    TEST_ASSERT((l2[1] & 0x3ULL) == DESC_TABLE);
    l3 = (u64 *)(uintptr_t)DESC_OA(l2[1]);
    TEST_ASSERT(l3[0] == (BLOCK_2M | DESC_PAGE | DESC_NORM | DESC_S2AP_RW |
                          DESC_SH_ISH | DESC_AF));
    TEST_ASSERT(l3[1] == ((BLOCK_2M + PAGE_4K) | DESC_PAGE | DESC_NORM |
                          DESC_S2AP_RW | DESC_SH_ISH | DESC_AF));
    TEST_ASSERT(l3[2] == 0);
    TEST_ASSERT(pool_free_pages(&pool) == 6);
}

/* Pool exhaustion surfaces as S2_ENOMEM at the caller, not as a mapping that
 * silently keeps part of the range. */
static void exhaustion_case(void)
{
    struct pg_pool p;
    bool flush = false;

    for (u32 i = 0; i < 512U; i++)
        root[i] = 0;
    TEST_ASSERT(pg_pool_init(&p, pool_mem, 2) == 0);
    TEST_ASSERT(s2_map(root, &p, 0, 0, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_map(root, &p, BLOCK_1G, BLOCK_1G, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == S2_ENOMEM);
    TEST_ASSERT(root[1] == 0);
}

static void arg_case(void)
{
    bool flush = false;

    reset();
    TEST_ASSERT(s2_map(root, &pool, 0, 0, 0, S2_ATTR_NORMAL_WB,
                       &flush) == S2_EINVAL);
    TEST_ASSERT(s2_map(root, &pool, 0x800, 0, PAGE_4K, S2_ATTR_NORMAL_WB,
                       &flush) == S2_EINVAL);
    TEST_ASSERT(s2_map(root, &pool, 0, 0, PAGE_4K + 1, S2_ATTR_NORMAL_WB,
                       &flush) == S2_EINVAL);
    /* 39-bit IPA space (VTCR_EL2.T0SZ=25): past the end is not an address. */
    TEST_ASSERT(s2_map(root, &pool, 0x7FFFF00000ULL, 0, BLOCK_2M,
                       S2_ATTR_NORMAL_WB, &flush) == S2_EINVAL);
    /* The attribute selector indexes a three-entry table (WB, Device,
     * Normal-NC): 0b11 would read past it. */
    TEST_ASSERT(s2_map(root, &pool, 0, 0, PAGE_4K, 0x3U | S2_PROT_RW,
                       &flush) == S2_EINVAL);
    TEST_ASSERT(s2_map(root, &pool, 0, 0, PAGE_4K, S2_ATTR_NORMAL_WB | 0x40U,
                       &flush) == S2_EINVAL);
    /* Stage-2 output addresses are 48-bit: a larger pa is a different page
     * once masked, so it must be rejected, not truncated. */
    TEST_ASSERT(s2_map(root, &pool, 0, 1ULL << 48, PAGE_4K,
                       S2_ATTR_NORMAL_WB, &flush) == S2_EINVAL);
    TEST_ASSERT(root[0] == 0);

    /* Same guard on the attribute path of an existing mapping. */
    TEST_ASSERT(pg_pool_alloc(&pool) != NULL);
    reset();
    TEST_ASSERT(s2_map(root, &pool, 0, 0, PAGE_4K, S2_ATTR_NORMAL_WB,
                       &flush) == 0);
    TEST_ASSERT(s2_protect(root, &pool, 0, PAGE_4K, 0x3U | S2_PROT_RW,
                           &flush) == S2_EINVAL);
}

/* s2_lookup: same walk the hypercall uses for GPA->HPA, at every block size
 * and on the holes. */
static void lookup_case(void)
{
    bool flush = false;
    u64 pa = 0;

    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_lookup(root, 0x40000000ULL, &pa) == 0);
    TEST_ASSERT(pa == 0x80000000ULL);
    TEST_ASSERT(s2_lookup(root, 0x40000123ULL, &pa) == 0);
    TEST_ASSERT(pa == 0x80000123ULL);               /* in-block offset kept */

    /* A 4 KB page in a fresh 1 GB window (mapping onto the block above is
     * still refused: map never splits). */
    TEST_ASSERT(s2_map(root, &pool, 0x80000000ULL, 0xC0000000ULL, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_lookup(root, 0x80000010ULL, &pa) == 0);
    TEST_ASSERT(pa == 0xC0000010ULL);
    TEST_ASSERT(s2_lookup(root, 0x80200000ULL, &pa) == S2_EINVAL);

    /* Nothing mapped here, and the IPA limit is enforced. */
    TEST_ASSERT(s2_lookup(root, 0x20000000ULL, &pa) == S2_EINVAL);
    TEST_ASSERT(s2_lookup(root, 1ULL << 39, &pa) == S2_EINVAL);
    TEST_ASSERT(s2_lookup(root, 0, NULL) == S2_EINVAL);
}

/* s2_lookup_ram: only read-write Normal write-back leaves count as RAM. */
static void lookup_ram_case(void)
{
    static const struct { u32 attr; bool ram; } cases[] = {
        { S2_ATTR_NORMAL_WB | S2_PROT_RW, true },
        { S2_ATTR_NORMAL_WB | S2_PROT_RW | S2_FWB, true },
        { S2_ATTR_NORMAL_WB | S2_PROT_RO, false },
        { S2_ATTR_DEVICE_nGnRE | S2_PROT_RW, false },
        { S2_ATTR_NORMAL_NC | S2_PROT_RW, false },
    };
    bool flush = false;
    u64 pa = 0;

    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset();
        TEST_ASSERT(s2_map(root, &pool, 0x80000000ULL, 0xC0000000ULL, PAGE_4K,
                           cases[i].attr, &flush) == 0);
        TEST_ASSERT(s2_lookup(root, 0x80000010ULL, &pa) == 0);
        TEST_ASSERT((s2_lookup_ram(root, 0x80000010ULL, &pa) == 0) == cases[i].ram);
        if (cases[i].ram)
            TEST_ASSERT(pa == 0xC0000010ULL);
    }
    TEST_ASSERT(s2_lookup_ram(root, 0x80001000ULL, &pa) == S2_EINVAL);  /* unmapped */
    reset();
    TEST_ASSERT(s2_map(root, &pool, 0x40000000ULL, 0x80000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_lookup_ram(root, 0x40000123ULL, &pa) == 0 && pa == 0x80000123ULL);
}

/* ADR-0034: the arch-neutral protection word -> stage-2 attr.
 * R is mandatory; a missing X sets XN; Device is never executable; WC is
 * Normal Non-cacheable. */
static void prot_case(void)
{
    const u32 rw = VM_MEM_R | VM_MEM_W;
    bool flush = false;
    u64 *l2, *l3;

    TEST_ASSERT(s2_attr_from_prot(rw | VM_MEM_X) ==
                (S2_ATTR_NORMAL_WB | S2_PROT_RW));
    TEST_ASSERT(s2_attr_from_prot(VM_MEM_R) ==
                (S2_ATTR_NORMAL_WB | S2_PROT_RO | S2_XN));
    TEST_ASSERT(s2_attr_from_prot(VM_MEM_R | VM_MEM_X) ==
                (S2_ATTR_NORMAL_WB | S2_PROT_RO));
    TEST_ASSERT(s2_attr_from_prot(rw | VM_MEM_WC) ==
                (S2_ATTR_NORMAL_NC | S2_PROT_RW | S2_XN));
    TEST_ASSERT(s2_attr_from_prot(rw | VM_MEM_X | VM_MEM_DEVICE) ==
                (S2_ATTR_DEVICE_nGnRE | S2_PROT_RW | S2_XN));
    TEST_ASSERT(s2_attr_from_prot(VM_MEM_W) == S2_ATTR_INVALID);
    TEST_ASSERT(s2_attr_from_prot(0) == S2_ATTR_INVALID);
    TEST_ASSERT(s2_attr_from_prot(VM_MEM_R | (3U << VM_MEM_TYPE_SHIFT)) ==
                S2_ATTR_INVALID);
    TEST_ASSERT(s2_attr_from_prot(VM_MEM_R | 0x20U) == S2_ATTR_INVALID);

    /* PROTECT may change the memory type of a live page: WB -> NC moves
     * MemAttr (and keeps SH/OA), and asks for the TLB flush. */
    reset();
    TEST_ASSERT(s2_map(root, &pool, BLOCK_2M, BLOCK_2M, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    flush = false;
    TEST_ASSERT(s2_protect(root, &pool, BLOCK_2M, PAGE_4K,
                           S2_ATTR_NORMAL_NC | S2_PROT_RO | S2_XN, &flush) == 0);
    TEST_ASSERT(flush);
    l2 = (u64 *)(uintptr_t)DESC_OA(root[0]);
    l3 = (u64 *)(uintptr_t)DESC_OA(l2[1]);
    TEST_ASSERT(l3[0] == (DESC_PAGE | DESC_NC | DESC_S2AP_RO | DESC_SH_ISH |
                          DESC_AF | DESC_XN | BLOCK_2M));

    /* And the Normal-NC selector reaches the descriptor. */
    reset();
    TEST_ASSERT(s2_map(root, &pool, BLOCK_2M, BLOCK_2M, PAGE_4K,
                       S2_ATTR_NORMAL_NC | S2_PROT_RW | S2_XN, &flush) == 0);
    l2 = (u64 *)(uintptr_t)DESC_OA(root[0]);
    l3 = (u64 *)(uintptr_t)DESC_OA(l2[1]);
    TEST_ASSERT(l3[0] == (DESC_PAGE | DESC_NC | DESC_S2AP_RW | DESC_SH_ISH |
                          DESC_AF | DESC_XN | BLOCK_2M));
}

/* teardown returns every table page under the root -- L2 and
 * L3 tables in several L1 slots, blocks and pages mixed -- and leaves the
 * root empty, so a hundred build/teardown cycles never drain the pool. */
static void teardown_case(void)
{
    bool flush = false;

    reset();
    for (u32 cycle = 0; cycle < 100U; cycle++) {
        /* 2 MB block + 4 KB pages at 1 GB (L2 + L3), a page at 3 GB (L2 +
         * L3 under another L1 slot), a 1 GB block at 4 GB (no table). */
        TEST_ASSERT(s2_map(root, &pool, BLOCK_1G, 0x80000000ULL, BLOCK_2M,
                           S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
        TEST_ASSERT(s2_map(root, &pool, BLOCK_1G + BLOCK_2M, 0x80200000ULL,
                           4 * PAGE_4K, S2_ATTR_NORMAL_WB | S2_PROT_RO, &flush) == 0);
        TEST_ASSERT(s2_map(root, &pool, 3 * BLOCK_1G, 0x9000000ULL, PAGE_4K,
                           S2_ATTR_DEVICE_nGnRE | S2_PROT_RW | S2_XN, &flush) == 0);
        TEST_ASSERT(s2_map(root, &pool, 4 * BLOCK_1G, 4 * BLOCK_1G, BLOCK_1G,
                           S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
        TEST_ASSERT(pg_pool_used(&pool) == 4);
        s2_teardown(root, &pool);
        TEST_ASSERT(pg_pool_used(&pool) == 0);
        for (u32 i = 0; i < 512U; i++)
            TEST_ASSERT(root[i] == 0);
    }
    u64 pa;
    TEST_ASSERT(s2_lookup(root, BLOCK_1G, &pa) != 0);
    s2_teardown(root, &pool);                       /* empty: a no-op */
    TEST_ASSERT(pg_pool_used(&pool) == 0);
}

/* s2_walk_wb: Normal-WB leaves only, in IPA order, contiguous PA merged. */
static u64 walk_got[8][2];
static u32 walk_n;

static void walk_rec(u64 pa, u64 len, void *arg)
{
    TEST_ASSERT(arg == (void *)&walk_n);
    if (walk_n < 8U) {
        walk_got[walk_n][0] = pa;
        walk_got[walk_n][1] = len;
    }
    walk_n++;
}

static void walk_case(void)
{
    bool flush = false;

    reset();
    walk_n = 0;
    s2_walk_wb(root, 0, S2_IPA_LIMIT, walk_rec, &walk_n);
    TEST_ASSERT(walk_n == 0);                       /* empty: no call */

    /* 2 MB block + 4 pages right after it in PA: one run. */
    TEST_ASSERT(s2_map(root, &pool, BLOCK_1G, 0x80000000ULL, BLOCK_2M,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_map(root, &pool, BLOCK_1G + BLOCK_2M, 0x80200000ULL,
                       4 * PAGE_4K, S2_ATTR_NORMAL_WB | S2_PROT_RO, &flush) == 0);
    /* Device and NC pages: skipped. */
    TEST_ASSERT(s2_map(root, &pool, BLOCK_1G + 2 * BLOCK_2M, 0x9000000ULL, PAGE_4K,
                       S2_ATTR_DEVICE_nGnRE | S2_PROT_RW | S2_XN, &flush) == 0);
    TEST_ASSERT(s2_map(root, &pool, BLOCK_1G + 3 * BLOCK_2M, 0x90000000ULL, PAGE_4K,
                       S2_ATTR_NORMAL_NC | S2_PROT_RW, &flush) == 0);
    /* A page elsewhere in PA, then a 1 GB block. */
    TEST_ASSERT(s2_map(root, &pool, 2 * BLOCK_1G, 0x88000000ULL, PAGE_4K,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);
    TEST_ASSERT(s2_map(root, &pool, 4 * BLOCK_1G, 4 * BLOCK_1G, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW, &flush) == 0);

    s2_walk_wb(root, 0, S2_IPA_LIMIT, walk_rec, &walk_n);
    TEST_ASSERT(walk_n == 3);
    TEST_ASSERT(walk_got[0][0] == 0x80000000ULL && walk_got[0][1] == BLOCK_2M + 4 * PAGE_4K);
    TEST_ASSERT(walk_got[1][0] == 0x88000000ULL && walk_got[1][1] == PAGE_4K);
    TEST_ASSERT(walk_got[2][0] == 4 * BLOCK_1G && walk_got[2][1] == BLOCK_1G);

    /* A 2 MB window: only what it maps; a 1 GB block reports its part. */
    walk_n = 0;
    s2_walk_wb(root, BLOCK_1G + BLOCK_2M, BLOCK_2M, walk_rec, &walk_n);
    TEST_ASSERT(walk_n == 1);
    TEST_ASSERT(walk_got[0][0] == 0x80200000ULL && walk_got[0][1] == 4 * PAGE_4K);
    walk_n = 0;
    s2_walk_wb(root, 4 * BLOCK_1G + 3 * BLOCK_2M, BLOCK_2M, walk_rec, &walk_n);
    TEST_ASSERT(walk_n == 1);
    TEST_ASSERT(walk_got[0][0] == 4 * BLOCK_1G + 3 * BLOCK_2M && walk_got[0][1] == BLOCK_2M);
    /* Walking every 2 MB covers the same bytes as one walk. */
    u64 total = 0;
    for (u64 a = 0; a < 8 * BLOCK_1G; a += BLOCK_2M) {
        walk_n = 0;
        s2_walk_wb(root, a, BLOCK_2M, walk_rec, &walk_n);
        for (u32 i = 0; i < walk_n && i < 8U; i++)
            total += walk_got[i][1];
    }
    TEST_ASSERT(total == BLOCK_2M + 4 * PAGE_4K + PAGE_4K + BLOCK_1G);
    /* The next IPA: past the window, or past an unmapped 1 GB slot. */
    TEST_ASSERT(s2_walk_wb(root, BLOCK_1G, BLOCK_2M, walk_rec, &walk_n) == BLOCK_1G + BLOCK_2M);
    TEST_ASSERT(s2_walk_wb(root, 0, BLOCK_2M, walk_rec, &walk_n) == BLOCK_1G);
    TEST_ASSERT(s2_walk_wb(root, 5 * BLOCK_1G + BLOCK_2M, BLOCK_2M, walk_rec, &walk_n) == 6 * BLOCK_1G);
    u32 steps = 0;
    for (u64 a = 0; a < S2_IPA_LIMIT; steps++)
        a = s2_walk_wb(root, a, BLOCK_2M, walk_rec, &walk_n);
    TEST_ASSERT(steps == 3 * 512U + (512U - 3U));   /* 3 mapped slots by 2 MB */
    /* Unaligned or out-of-range: nothing, and the walk ends. */
    walk_n = 0;
    TEST_ASSERT(s2_walk_wb(root, BLOCK_1G + PAGE_4K, BLOCK_2M, walk_rec, &walk_n) == S2_IPA_LIMIT);
    s2_walk_wb(root, BLOCK_1G, PAGE_4K, walk_rec, &walk_n);
    s2_walk_wb(root, S2_IPA_LIMIT - BLOCK_2M, 2 * BLOCK_2M, walk_rec, &walk_n);
    s2_walk_wb(NULL, 0, BLOCK_2M, walk_rec, &walk_n);
    TEST_ASSERT(walk_n == 0);
    s2_teardown(root, &pool);
}

/* S2_FWB changes Normal WB to the FEAT_S2FWB "force write-back" MemAttr
 * and nothing else; protect keeps it; the set/way walk skips such leaves
 * (forced WB needs no clean); an unknown neighbouring bit stays refused. */
static void fwb_case(void)
{
    bool flush = false;

    reset();
    walk_n = 0;
    TEST_ASSERT(s2_map(root, &pool, BLOCK_1G, 0x80000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW | S2_FWB, &flush) == 0);
    TEST_ASSERT(root[1] == (0x80000000ULL | DESC_BLOCK | DESC_FWB_WB |
                            DESC_S2AP_RW | DESC_SH_ISH | DESC_AF));
    TEST_ASSERT(s2_map(root, &pool, 2 * BLOCK_1G, 0x0ULL, BLOCK_1G,
                       S2_ATTR_DEVICE_nGnRE | S2_PROT_RW | S2_XN | S2_FWB, &flush) == 0);
    TEST_ASSERT(root[2] == (DESC_BLOCK | DESC_DEV | DESC_S2AP_RW | DESC_SH_OSH |
                            DESC_AF | DESC_XN));
    TEST_ASSERT(s2_map(root, &pool, 3 * BLOCK_1G, 0xC0000000ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_NC | S2_PROT_RW | S2_FWB, &flush) == 0);
    TEST_ASSERT(root[3] == (0xC0000000ULL | DESC_BLOCK | DESC_NC |
                            DESC_S2AP_RW | DESC_SH_ISH | DESC_AF));
    TEST_ASSERT(s2_protect(root, &pool, BLOCK_1G, BLOCK_1G,
                           S2_ATTR_NORMAL_WB | S2_PROT_RO | S2_FWB, &flush) == 0);
    TEST_ASSERT(root[1] == (0x80000000ULL | DESC_BLOCK | DESC_FWB_WB |
                            DESC_S2AP_RO | DESC_SH_ISH | DESC_AF));
    s2_walk_wb(root, 0, S2_IPA_LIMIT, walk_rec, &walk_n);
    TEST_ASSERT(walk_n == 0);
    TEST_ASSERT(s2_map(root, &pool, 4 * BLOCK_1G, 0x0ULL, BLOCK_1G,
                       S2_ATTR_NORMAL_WB | S2_PROT_RW | (S2_FWB << 1), &flush) != 0);
}

int main(void)
{
    teardown_case();
    pool_case();
    map_block_case();
    map_1g_case();
    map_page_case();
    protect_case();
    protect_page_case();
    split_case();
    map_rollback_case();
    mixed_case();
    exhaustion_case();
    arg_case();
    lookup_case();
    lookup_ram_case();
    prot_case();
    walk_case();
    fwb_case();

    printf("s2 table %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
