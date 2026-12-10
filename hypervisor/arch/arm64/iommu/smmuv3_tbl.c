/* SPDX-License-Identifier: BSD-3-Clause */
/* SMMUv3 formats (see smmuv3_tbl.h; ARM IHI 0070, field names as there). */
#include "smmuv3_tbl.h"

#define STE0_V          (1ULL << 0)
#define STE0_CFG_S2     (6ULL << 1)         /* Config 0b110: S1 bypass, S2 translate */
#define STE1_SHCFG_IN   (1ULL << 44)        /* use the incoming shareability */
/* STE[2] bits 50:32 are VTCR_EL2[18:0]: the CPU's Stage-2 (stage2.c). */
#define STE2_S2T0SZ     (25ULL << 32)
#define STE2_S2SL0      (1ULL << 38)
#define STE2_S2IR0_WBWA (1ULL << 40)
#define STE2_S2OR0_WBWA (1ULL << 42)
#define STE2_S2SH0_IS   (3ULL << 44)
#define STE2_S2PS_40    (2ULL << 48)
#define STE2_S2AA64     (1ULL << 51)
#define STE2_S2R        (1ULL << 58)
#define STE3_S2TTB      0x000FFFFFFFFFFFF0ULL

void smmu_ste_abort(u64 ste[8])
{
    ste[0] = STE0_V;                        /* Config 0b000 */
    for (u32 i = 1; i < 8U; i++)
        ste[i] = 0;
}

void smmu_ste_s2(u64 ste[8], const u64 *root, u16 vmid)
{
    smmu_ste_abort(ste);
    ste[0] |= STE0_CFG_S2;
    ste[1] = STE1_SHCFG_IN;
    ste[2] = vmid | STE2_S2T0SZ | STE2_S2SL0 | STE2_S2IR0_WBWA | STE2_S2OR0_WBWA |
             STE2_S2SH0_IS | STE2_S2PS_40 | STE2_S2AA64 | STE2_S2R;
    ste[3] = (u64)(uintptr_t)root & STE3_S2TTB;
}

#define L1_SPAN         ((u64)(SMMU_SPLIT + 1U))    /* 2^(Span - 1) STEs */
#define L1_L2PTR        0x000FFFFFFFFFFFC0ULL

u64 smmu_l1_desc(const u64 *l2)
{
    return ((u64)(uintptr_t)l2 & L1_L2PTR) | L1_SPAN;
}

u32 smmu_q_inc(u32 ptr, u32 log2)
{
    return (ptr + 1U) & ((2U << log2) - 1U);
}

bool smmu_q_empty(u32 prod, u32 cons, u32 log2)
{
    return ((prod ^ cons) & ((2U << log2) - 1U)) == 0U;
}

#define EV1_RNW (1ULL << 35)

void smmu_event_decode(const u64 ev[4], struct smmu_event *out)
{
    out->type = (u8)ev[0];
    out->sid = (u32)(ev[0] >> 32);
    out->write = (ev[1] & EV1_RNW) == 0U;
    out->addr = ev[2];
}

bool smmu_event_is_dma_fault(u8 type)
{
    return type >= SMMU_EV_F_TRANSLATION && type <= SMMU_EV_F_PERMISSION;
}

#define IDR0_S2P        (1U << 0)
#define IDR0_TTF_AA64   (2U << 2)
#define IDR0_COHACC     (1U << 4)
#define IDR0_ST_LEVEL(r) (((r) >> 27) & 3U)  /* 1: two-level */
#define IDR0_TTENDIAN(r) (((r) >> 21) & 3U)  /* 3: big-endian only */
#define IDR1_SIDSIZE(r) ((r) & 0x3FU)
#define IDR1_EVENTQS(r) (((r) >> 16) & 0x1FU)
#define IDR1_CMDQS(r)   (((r) >> 21) & 0x1FU)
#define IDR1_PRESET     (3U << 29)          /* QUEUES_PRESET, TABLES_PRESET */
#define IDR5_OAS(r)     ((r) & 7U)          /* 2: 40 bits */
#define IDR5_GRAN4K     (1U << 4)

const char *smmu_idr_unusable(u32 idr0, u32 idr1, u32 idr5)
{
    if ((idr0 & IDR0_S2P) == 0U)
        return "no stage 2";
    if (IDR0_ST_LEVEL(idr0) != 1U)
        return "no two-level stream table";
    if ((idr0 & IDR0_TTF_AA64) == 0U || IDR0_TTENDIAN(idr0) == 3U ||
        (idr5 & IDR5_GRAN4K) == 0U || IDR5_OAS(idr5) < 2U)
        return "no little-endian AArch64 4 KB tables with a 40-bit output";
    /* A non-coherent SMMU would need cache maintenance on every table write. */
    if ((idr0 & IDR0_COHACC) == 0U)
        return "not coherent";
    if (IDR1_SIDSIZE(idr1) < SMMU_SID_BITS)
        return "StreamIDs do not cover the root bus";
    if ((idr1 & IDR1_PRESET) != 0U ||
        IDR1_CMDQS(idr1) < SMMU_CMDQ_LOG2 || IDR1_EVENTQS(idr1) < SMMU_EVTQ_LOG2)
        return "fixed or too small tables and queues";
    return NULL;
}

u32 smmu_sid_bits(u32 idr1)
{
    return IDR1_SIDSIZE(idr1) < SMMU_SID_MAX ? IDR1_SIDSIZE(idr1) : SMMU_SID_MAX;
}
