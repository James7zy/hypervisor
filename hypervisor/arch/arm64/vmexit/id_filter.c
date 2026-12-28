/* SPDX-License-Identifier: BSD-3-Clause */
#include "id_filter.h"
#include <arch/vdebug.h>

/*
 * what the guest must see as absent. A feature whose state EL2 does
 * not save, switch or emulate would either UNDEF on every access (PMU:
 * MDCR_EL2.TPM, handle_sysreg_trap's default) or leak across VMs (trace, SPE, TRBE, BRBE,
 * MPAM, AMU, MTE); SVE and SME trap through CPTR_EL2.TZ/TSM to UNDEF;
 * PAuth keys are not saved and PACGA traps to UNDEF;
 * LORegions' LORSA/LOREA/LORN/LORC_EL1 are not
 * saved and trap (HCR_EL2.TLOR) to UNDEF; the registers of GCS, THE, PFAR, LS64_ACCDATA
 * and S2POE are neither saved nor switched and UNDEF through the zeroed
 * fine-grained trap registers (FGT_EL2_INIT). Every
 * field here is unsigned, 0 = not implemented. Field positions: ARM
 * DDI0487, as in Linux arch/arm64/tools/sysreg.
 */
#define F(lsb) (0xFULL << (lsb))

static const struct {
    u32 enc;
    u64 hide;
} id_hide[] = {
    /* ID_AA64PFR0_EL1: SVE, MPAM, AMU */
    { ID_ENC(4U, 0U), F(32) | F(40) | F(44) },
    /* ID_AA64PFR1_EL1: MTE, MPAM_frac, SME, GCS, THE, PFAR */
    { ID_ENC(4U, 1U), F(8) | F(16) | F(24) | F(44) | F(48) | F(60) },
    /* ID_AA64DFR0_EL1: TraceVer, PMUVer, PMSVer, TraceFilt, TraceBuffer, BRBE */
    { ID_ENC(5U, 0U), F(4) | F(8) | F(32) | F(40) | F(44) | F(52) },
    /* ID_AA64ISAR1_EL1: APA, API, GPA, GPI (PAuth), LS64 */
    { ID_ENC(6U, 1U), F(4) | F(8) | F(24) | F(28) | F(60) },
    /* ID_AA64ISAR2_EL1: GPA3, APA3 (PAuth) */
    { ID_ENC(6U, 2U), F(8) | F(12) },
    /* ID_AA64MMFR1_EL1: LO (LORegions) */
    { ID_ENC(7U, 1U), F(16) },
    /* ID_AA64MMFR3_EL1: TCRX, SCTLRX, S1PIE, S1POE, S2POE, AIE -- registers
     * EL2 neither saves nor handles under HCR_EL2.TVM */
    { ID_ENC(7U, 3U), F(0) | F(4) | F(8) | F(16) | F(20) | F(24) },
};

/* the unsigned field at lsb capped at max - 1 (for DFR0's counts, which
 * hold pairs - 1: at most max pairs) */
static u64 count_cap(u64 v, u32 lsb, u32 max)
{
    if (((v >> lsb) & 0xFULL) < max)
        return v;
    return (v & ~F(lsb)) | ((u64)(max - 1U) << lsb);
}

u64 id_reg_filter(u32 enc, u64 v)
{
    for (u32 i = 0; i < sizeof(id_hide) / sizeof(id_hide[0]); i++)
        if (id_hide[i].enc == enc)
            v &= ~id_hide[i].hide;
    /* CSV2 at most 1: SCXTNUM_EL0/EL1 (CSV2_2) trap (HCR_EL2.EnSCXT clear)
     * and UNDEF, as in KVM.
     * shortcut: ID_AA64PFR1_EL1.CSV2_frac 2 (CSV2_1p2) also offers them and
     * is not capped, as in KVM 6.12; 0 on QEMU 9.2.4 max and RK3588. Cap it
     * at 1 when a target reports 2. */
    if (enc == ID_ENC(4U, 0U))
        v = count_cap(v, 56U, 2U);
    /* only the breakpoint and watchpoint pairs EL2 switches (vdebug);
     * the context-aware ones are the highest-numbered, so no more of them.
     * shortcut: a CPU with more than 6 breakpoints or 4 watchpoints (none
     * of qemu virt's cortex-a72/a76 or RK3588's A76/A55) has its extra
     * pairs neither switched nor cleared: from an UNKNOWN reset value an
     * enabled one fires in a guest that cannot see it, and its
     * context-aware breakpoints lie past the 6. Zero the extra pairs once
     * per pCPU, or raise VDEBUG_BRPS / WRPS, when such a CPU is a target. */
    if (enc == ID_ENC(5U, 0U)) {
        v = count_cap(v, DFR0_BRPS_LSB, VDEBUG_BRPS);
        v = count_cap(v, DFR0_WRPS_LSB, VDEBUG_WRPS);
        v = count_cap(v, DFR0_CTX_CMPS_LSB, VDEBUG_BRPS);
    }
    return v;
}
