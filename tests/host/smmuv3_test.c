/* SPDX-License-Identifier: BSD-3-Clause */
/* SMMUv3 formats -- the stream table entries read back field by
 * field the way QEMU's smmuv3-internal.h extracts them (32-bit words), the
 * queue pointer arithmetic across the wrap, event decoding and the ID
 * register check; the two-level table's L1 descriptor. */
#include "host_test.h"
#include "../../hypervisor/arch/arm64/iommu/smmuv3_tbl.h"

int tests_run;
int tests_failed;

static u32 field(const u64 ste[8], u32 word, u32 start, u32 len)
{
    u32 w = (u32)(ste[word / 2U] >> (32U * (word % 2U)));

    return (w >> start) & ((1U << len) - 1U);
}

static void test_ste(void)
{
    static u64 root[512] __attribute__((aligned(4096)));
    u64 ste[8];

    smmu_ste_abort(ste);
    TEST_ASSERT(field(ste, 0, 0, 1) == 1U && field(ste, 0, 1, 3) == 0U);   /* V, abort */
    for (u32 i = 1; i < 8U; i++)
        TEST_ASSERT(ste[i] == 0U);

    smmu_ste_s2(ste, root, 3);
    TEST_ASSERT(field(ste, 0, 0, 1) == 1U && field(ste, 0, 1, 3) == 6U);   /* S2 only */
    TEST_ASSERT(field(ste, 4, 0, 16) == 3U);                                /* S2VMID */
    TEST_ASSERT(field(ste, 5, 0, 6) == 25U && field(ste, 5, 6, 2) == 1U);   /* T0SZ, SL0 */
    TEST_ASSERT(field(ste, 5, 8, 2) == 0U && field(ste, 5, 10, 2) == 0U &&  /* IR0, OR0: NC */
                field(ste, 5, 12, 2) == 2U);                                /* SH0: outer */
    TEST_ASSERT(field(ste, 5, 14, 2) == 0U && field(ste, 5, 16, 3) == 2U);  /* 4 KB, 40 bits */
    TEST_ASSERT(field(ste, 5, 19, 1) == 1U && field(ste, 5, 20, 1) == 0U);  /* AA64, LE */
    TEST_ASSERT(field(ste, 5, 21, 1) == 0U && field(ste, 5, 25, 1) == 0U && /* AFFD, S2S */
                field(ste, 5, 26, 1) == 1U);                                /* S2R */
    TEST_ASSERT((ste[3] & 0x000FFFFFFFFFFFF0ULL) == (u64)(uintptr_t)root);
    TEST_ASSERT(field(ste, 3, 12, 2) == 1U);                                /* SHCFG */
    TEST_ASSERT(field(ste, 1, 27, 5) == 0U && field(ste, 2, 27, 1) == 0U);  /* S1CDMAX, S1STALLD */
}

/* an L1 descriptor as QEMU's smmu_find_ste reads it -- Span in
 * bits 4:0 (2^(Span - 1) STEs), L2Ptr in 51:6. */
static void test_l1(void)
{
    static u64 l2[512] __attribute__((aligned(4096)));
    u64 d = smmu_l1_desc(l2);

    TEST_ASSERT((d & 0x1FU) == SMMU_SPLIT + 1U);
    TEST_ASSERT((1U << ((d & 0x1FU) - 1U)) * 64U == 4096U);              /* one page of STEs */
    TEST_ASSERT((d & 0x000FFFFFFFFFFFC0ULL) == (u64)(uintptr_t)l2);
    TEST_ASSERT((d & ~0x000FFFFFFFFFFFDFULL) == 0U);                     /* RES0 */
}

static void test_queue(void)
{
    /* log2 3: index bits 2:0, wrap bit 3. */
    TEST_ASSERT(smmu_q_inc(0, 3) == 1U);
    TEST_ASSERT(smmu_q_inc(7, 3) == 8U);            /* last slot: wrap flips */
    TEST_ASSERT(smmu_q_inc(15, 3) == 0U);           /* and back */
    TEST_ASSERT(smmu_q_empty(5, 5, 3) && smmu_q_empty(13, 13, 3));
    TEST_ASSERT(!smmu_q_empty(13, 5, 3));           /* full: only the wrap differs */
    TEST_ASSERT(!smmu_q_empty(6, 5, 3));
    TEST_ASSERT(smmu_q_empty(5U | (1U << 31), 5, 3));   /* OVFLG / ERR are not position */
    TEST_ASSERT(smmu_q_empty(5U | (0x7FU << 24), 5, 3));
}

static void test_event(void)
{
    /* F_TRANSLATION, StreamID 0x10, a write (RnW = 0) at 0xC0302000. */
    u64 ev[4] = { (0x10ULL << 32) | 0x10U, 1ULL << 39, 0xC0302000ULL, 0 };
    struct smmu_event e;

    smmu_event_decode(ev, &e);
    TEST_ASSERT(e.type == SMMU_EV_F_TRANSLATION && e.sid == 0x10U && e.write &&
                e.addr == 0xC0302000ULL);
    ev[1] |= 1ULL << 35;
    smmu_event_decode(ev, &e);
    TEST_ASSERT(!e.write);
    TEST_ASSERT(smmu_event_is_dma_fault(SMMU_EV_F_TRANSLATION) &&
                smmu_event_is_dma_fault(SMMU_EV_F_PERMISSION));
    TEST_ASSERT(!smmu_event_is_dma_fault(0x04U) &&     /* C_BAD_STE */
                !smmu_event_is_dma_fault(0x14U));
}

static void test_idr(void)
{
    /* QEMU 9.2 virt: S1P, S2P, TTF AArch64, COHACC, TTENDIAN LE, two-level
     * stream table; SIDSIZE 16, EVENTQS = CMDQS = 19; OAS 44 bits, all
     * granules. */
    u32 idr0 = 3U | (2U << 2) | (1U << 4) | (2U << 21) | (1U << 27);
    u32 idr1 = 16U | (19U << 16) | (19U << 21), idr5 = 4U | (7U << 4);

    TEST_ASSERT(smmu_idr_unusable(idr0, idr1, idr5) == NULL);
    TEST_ASSERT(smmu_idr_unusable(idr0 & ~1U, idr1, idr5) != NULL);         /* stage 1 only */
    TEST_ASSERT(smmu_idr_unusable(idr0 & ~(3U << 27), idr1, idr5) != NULL); /* linear only */
    /* the StreamID bits the stream table covers. */
    TEST_ASSERT(smmu_sid_bits(idr1) == 16U);
    TEST_ASSERT(smmu_sid_bits((idr1 & ~0x3FU) | 32U) == 16U);
    TEST_ASSERT(smmu_sid_bits((idr1 & ~0x3FU) | 8U) == 8U);
    /* not coherent: usable, its tables are non-cacheable (RK3588) */
    TEST_ASSERT(smmu_idr_unusable(idr0 & ~(1U << 4), idr1, idr5) == NULL);
    TEST_ASSERT(smmu_idr_unusable(idr0 | (1U << 21), idr1, idr5) != NULL);  /* big-endian */
    TEST_ASSERT(smmu_idr_unusable(idr0 & ~(2U << 2), idr1, idr5) != NULL);  /* AArch32 only */
    TEST_ASSERT(smmu_idr_unusable(idr0, idr1, (idr5 & ~7U) | 1U) != NULL);  /* 36-bit output */
    TEST_ASSERT(smmu_idr_unusable(idr0, idr1, idr5 & ~(1U << 4)) != NULL);  /* no 4 KB */
    /* StreamIDs cover the root bus: 8 bits on bus 0, 15 on bus 0x40. */
    TEST_ASSERT(SMMU_SID_BITS == (CONFIG_PCI_ROOT_BUS == 0U ? 8U : 15U));
    TEST_ASSERT(smmu_idr_unusable(idr0, (idr1 & ~0x3FU) | (SMMU_SID_BITS - 1U), idr5) != NULL);
    TEST_ASSERT(smmu_idr_unusable(idr0, (idr1 & ~0x3FU) | SMMU_SID_BITS, idr5) == NULL);
    TEST_ASSERT(smmu_idr_unusable(idr0, idr1 | (1U << 30), idr5) != NULL);  /* TABLES_PRESET */
    TEST_ASSERT(smmu_idr_unusable(idr0, (idr1 & ~(0x1FU << 21)) | (7U << 21), idr5) != NULL);
    TEST_ASSERT(smmu_idr_unusable(idr0, (idr1 & ~(0x1FU << 16)) | (6U << 16), idr5) != NULL);
}

int main(void)
{
    test_ste();
    test_l1();
    test_queue();
    test_event();
    test_idr();
    printf("smmuv3 %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
