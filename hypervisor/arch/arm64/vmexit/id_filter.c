/* SPDX-License-Identifier: BSD-3-Clause */
#include "id_filter.h"

/*
 * what the guest must see as absent. A feature whose state EL2 does
 * not save, switch or emulate would either trap to read-as-zero on every
 * access (PMU: MDCR_EL2.TPM) or leak across VMs (trace, SPE, TRBE, BRBE,
 * MPAM, AMU, MTE); SVE and SME trap through CPTR_EL2.TZ/TSM with no handler;
 * PAuth keys are not saved. Every field here is unsigned, 0 = not
 * implemented. Field positions: ARM DDI0487, as in Linux
 * arch/arm64/tools/sysreg.
 */
#define F(lsb) (0xFULL << (lsb))

static const struct {
    u32 enc;
    u64 hide;
} id_hide[] = {
    /* ID_AA64PFR0_EL1: SVE, MPAM, AMU */
    { ID_ENC(4U, 0U), F(32) | F(40) | F(44) },
    /* ID_AA64PFR1_EL1: MTE, MPAM_frac, SME */
    { ID_ENC(4U, 1U), F(8) | F(16) | F(24) },
    /* ID_AA64DFR0_EL1: TraceVer, PMUVer, PMSVer, TraceFilt, TraceBuffer, BRBE */
    { ID_ENC(5U, 0U), F(4) | F(8) | F(32) | F(40) | F(44) | F(52) },
    /* ID_AA64ISAR1_EL1: APA, API, GPA, GPI (PAuth) */
    { ID_ENC(6U, 1U), F(4) | F(8) | F(24) | F(28) },
    /* ID_AA64ISAR2_EL1: GPA3, APA3 (PAuth) */
    { ID_ENC(6U, 2U), F(8) | F(12) },
    /* ID_AA64MMFR3_EL1: TCRX, SCTLRX, S1PIE, S1POE, AIE -- registers EL2
     * neither saves nor handles under HCR_EL2.TVM */
    { ID_ENC(7U, 3U), F(0) | F(4) | F(8) | F(16) | F(24) },
};

u64 id_reg_filter(u32 enc, u64 v)
{
    for (u32 i = 0; i < sizeof(id_hide) / sizeof(id_hide[0]); i++)
        if (id_hide[i].enc == enc)
            return v & ~id_hide[i].hide;
    return v;
}
