/* SPDX-License-Identifier: BSD-3-Clause */
#include "id_filter.h"
#include <arch/vdebug.h>

#define F(lsb) (0xFULL << (lsb))

/*
 * The bits a guest sees. A register or a bit not listed reads 0, so a new
 * field of the architecture stays hidden until it is added here. A new
 * value of a shown field does not: id_most[] caps those EL2 cannot give.
 * A field is listed only if the guest can use all its registers and
 * instructions, directly or as EL2 emulates them, and EL2 switches their
 * state between VMs; by default as KVM. Hidden features trap to UNDEF or
 * read 0 (MDCR_EL2, CPTR_EL2, HCR_EL2, and the enable bits HCRX_EL2_INIT and
 * FGT_EL2_INIT leave 0) or have state that would leak across VMs.
 * FP, AdvSIMD, TGRAN4, TGRAN64 and DoubleLock are signed: 0xF is absent and
 * 0 present, so hiding one would announce it (the hidden MTPMU and E2H0
 * are signed too, but say nothing without PMUVer or EL2). Field positions:
 * ARM DDI0487, as in Linux arch/arm64/tools/sysreg.
 */
static const struct {
    u32 enc;
    u64 show;
} id_show[] = {
    /* ID_PFR0_EL1: all but AMU */
    { ID_ENC(1U, 0U), 0xFF0FFFFFULL },
    /* ID_PFR1_EL1 */
    { ID_ENC(1U, 1U), 0xFFFFFFFFULL },
    /* ID_DFR0_EL1: CopDbg, CopSDbg, MMapDbg */
    { ID_ENC(1U, 2U), 0x00000FFFULL },
    /* ID_MMFR0_EL1 to ID_MMFR3_EL1 */
    { ID_ENC(1U, 4U), 0xFFFFFFFFULL },
    { ID_ENC(1U, 5U), 0xFFFFFFFFULL },
    { ID_ENC(1U, 6U), 0xFFFFFFFFULL },
    { ID_ENC(1U, 7U), 0xFFFFFFFFULL },
    /* ID_ISAR0_EL1 to ID_ISAR5_EL1, ID_MMFR4_EL1, ID_ISAR6_EL1 */
    { ID_ENC(2U, 0U), 0x0FFFFFFFULL },
    { ID_ENC(2U, 1U), 0xFFFFFFFFULL },
    { ID_ENC(2U, 2U), 0xFFFFFFFFULL },
    { ID_ENC(2U, 3U), 0xFFFFFFFFULL },
    { ID_ENC(2U, 4U), 0xFFFFFFFFULL },
    { ID_ENC(2U, 5U), 0xFF0FFFFFULL },
    { ID_ENC(2U, 6U), 0xFFFFFFFFULL },
    { ID_ENC(2U, 7U), 0x0FFFFFFFULL },
    /* MVFR0_EL1 to MVFR2_EL1 */
    { ID_ENC(3U, 0U), 0xFFFFFFFFULL },
    { ID_ENC(3U, 1U), 0xFFFFFFFFULL },
    { ID_ENC(3U, 2U), 0x000000FFULL },
    /* ID_PFR2_EL1: CSV3, SSBS, RAS_frac */
    { ID_ENC(3U, 4U), 0x00000FFFULL },
    /* ID_MMFR5_EL1: ETS */
    { ID_ENC(3U, 6U), 0x0000000FULL },
    /* ID_AA64PFR0_EL1: EL0 to EL3, FP, AdvSIMD, GIC, RAS, SEL2, DIT, CSV2,
     * CSV3 */
    { ID_ENC(4U, 0U), 0xFF0F00F0FFFFFFFFULL },
    /* ID_AA64PFR1_EL1: BT, SSBS, RAS_frac */
    { ID_ENC(4U, 1U), 0x000000000000F0FFULL },
    /* ID_AA64DFR0_EL1: DebugVer, BRPs, WRPs, CTX_CMPs, DoubleLock */
    { ID_ENC(5U, 0U), 0x000000F0F0F0F00FULL },
    /* ID_AA64ISAR0_EL1: all but [27:24], once TME */
    { ID_ENC(6U, 0U), 0xFFFFFFFFF0FFFFF0ULL },
    /* ID_AA64ISAR1_EL1: all but APA, API, GPA, GPI (PAuth), LS64 */
    { ID_ENC(6U, 1U), 0x0FFFFFFF00FFF00FULL },
    /* ID_AA64ISAR2_EL1: WFxT, RPRES, MOPS, BC, CLRBHB, RPRFM, CSSC, LUT,
     * ATS1A */
    { ID_ENC(6U, 2U), 0xFFFF0000F0FF00FFULL },
    /* ID_AA64ISAR3_EL1: FAMINMAX, LSFE, LSUI, FPRCVT */
    { ID_ENC(6U, 3U), 0x00000000FF0F00F0ULL },
    /* ID_AA64MMFR0_EL1: every field */
    { ID_ENC(7U, 0U), 0xFF00FFFFFFFFFFFFULL },
    /* ID_AA64MMFR1_EL1: all but LO, nTLBPA */
    { ID_ENC(7U, 1U), 0xFFF0FFFFFFF0FFFFULL },
    /* ID_AA64MMFR2_EL1: all but NV */
    { ID_ENC(7U, 2U), 0xFFFF0FFFF0FFFFFFULL },
};

/*
 * The most a shown field reads; all of them are unsigned.
 * shortcut: a CPU with more than 6 breakpoints or 4 watchpoints (none
 * of qemu virt's cortex-a72/a76 or RK3588's A76/A55) has its extra
 * pairs neither switched nor cleared: from an UNKNOWN reset value an
 * enabled one fires in a guest that cannot see it, and its
 * context-aware breakpoints lie past the 6. Zero the extra pairs once
 * per pCPU, or raise VDEBUG_BRPS / WRPS, when such a CPU is a target.
 */
static const struct {
    u32 enc;
    u32 lsb;
    u64 most;
} id_most[] = {
    /* CSV2, AArch32 and 64-bit: CSV2_2's SCXTNUM_ELx trap (HCR_EL2.EnSCXT) */
    { ID_ENC(1U, 0U), 16U, 1U },
    { ID_ENC(4U, 0U), 56U, 1U },
    /* CopDbg, CopSDbg, DebugVer: Debugv8p8, as v8p9 has MDSELR_EL1 */
    { ID_ENC(1U, 2U), 0U, 10U },
    { ID_ENC(1U, 2U), 4U, 10U },
    { ID_ENC(5U, 0U), 0U, 10U },
    /* PerfMon, PMUVer: PMUv3p8, as v3p9 has PMUACR_EL1 and PMZR_EL0 */
    { ID_ENC(1U, 2U), 24U, 8U },
    { ID_ENC(5U, 0U), 8U, 8U },
    /* the pairs EL2 switches (vdebug), less 1; the context-aware ones are
     * the highest-numbered, so no more of them */
    { ID_ENC(5U, 0U), DFR0_BRPS_LSB, VDEBUG_BRPS - 1U },
    { ID_ENC(5U, 0U), DFR0_WRPS_LSB, VDEBUG_WRPS - 1U },
    { ID_ENC(5U, 0U), DFR0_CTX_CMPS_LSB, VDEBUG_BRPS - 1U },
    /* HAFDBS: HAFT (3) needs TCR2_EL1 */
    { ID_ENC(7U, 1U), 0U, 2U },
    /* PARange 56 bits (7) and VARange LVA3 (2) need D128 */
    { ID_ENC(7U, 0U), 0U, 6U },
    { ID_ENC(7U, 2U), 16U, 1U },
};

u64 id_reg_filter(u32 enc, u64 v, bool pmu)
{
    u64 show = 0;

    for (u32 i = 0; i < sizeof(id_show) / sizeof(id_show[0]); i++)
        if (id_show[i].enc == enc)
            show = id_show[i].show;
    /* PMUVer and PerfMon; 0xF is an IMPLEMENTATION DEFINED PMU, not PMUv3 */
    if (pmu && enc == ID_ENC(5U, 0U) && (v & F(8)) != F(8))
        show |= F(8);
    if (pmu && enc == ID_ENC(1U, 2U) && (v & F(24)) != F(24))
        show |= F(24);
    v &= show;
    for (u32 i = 0; i < sizeof(id_most) / sizeof(id_most[0]); i++) {
        const u32 lsb = id_most[i].lsb;

        if (id_most[i].enc == enc && ((v >> lsb) & 0xFULL) > id_most[i].most)
            v = (v & ~F(lsb)) | (id_most[i].most << lsb);
    }
    return v;
}
