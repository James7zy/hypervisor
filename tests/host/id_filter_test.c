/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: the ID-register hide table (arch/arm64, asm-free). Each
 * hidden field reads 0 whatever the hardware reports, every other bit of the
 * register survives, and registers outside the table pass through unchanged.
 */
#include "id_filter.h"
#include "host_test.h"

int tests_run;
int tests_failed;

#define ALL ~0ULL
#define F(lsb) (0xFULL << (lsb))

static void hides(u32 enc, u64 fields)
{
    TEST_ASSERT(id_reg_filter(enc, ALL) == (ALL & ~fields));
    TEST_ASSERT(id_reg_filter(enc, 0) == 0);
}

int main(void)
{
    /* ID_AA64PFR0_EL1: SVE[35:32] MPAM[43:40] AMU[47:44] hidden, CSV2[59:56]
     * capped at 1; GIC, FP, AdvSIMD, EL0-3 and RAS stay. */
    TEST_ASSERT(id_reg_filter(ID_ENC(4U, 0U), ALL) ==
                ((ALL & ~(F(32) | F(40) | F(44) | F(56))) | (1ULL << 56)));
    TEST_ASSERT(id_reg_filter(ID_ENC(4U, 0U), 0) == 0);
    /* CSV2[59:56] at most 1: CSV2_2's SCXTNUM_ELx UNDEF */
    TEST_ASSERT(id_reg_filter(ID_ENC(4U, 0U), 2ULL << 56) == (1ULL << 56));
    TEST_ASSERT(id_reg_filter(ID_ENC(4U, 0U), 1ULL << 56) == (1ULL << 56));
    /* ID_AA64PFR1_EL1: MTE[11:8] MPAM_frac[19:16] SME[27:24] GCS[47:44]
     * THE[51:48] PFAR[63:60]; SSBS, NMI stay. */
    hides(ID_ENC(4U, 1U), F(8) | F(16) | F(24) | F(44) | F(48) | F(60));
    /* ID_AA64DFR0_EL1: everything but DebugVer and the BRP/WRP counts,
     * those capped at the 6 breakpoints and 4 watchpoints EL2 switches
     * (BRPs[15:12], WRPs[23:20], CTX_CMPs[31:28], each pairs - 1). */
    { const u64 counts = F(12) | F(20) | F(28);
      TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), ALL) ==
                  ((ALL & ~(F(4) | F(8) | F(32) | F(40) | F(44) | F(52) | counts)) |
                   (5ULL << 12) | (3ULL << 20) | (5ULL << 28)));
      TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0) == 0);
      /* at the cap or below: as the CPU has them */
      TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0x50305006ULL) == 0x50305006ULL);
      TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0x00001006ULL) == 0x00001006ULL);
      /* one past: 7 breakpoints, 5 watchpoints, 7 context-aware */
      TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0x60406006ULL) == 0x50305006ULL);
      /* 16 breakpoints, 2 context-aware; 16 watchpoints */
      TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0x10F0F006ULL) == 0x10305006ULL);
    }
    TEST_ASSERT((id_reg_filter(ID_ENC(5U, 0U), 0x0000000000F0F006ULL) & 0xFU) == 6U);
    /* PAuth (since M11 C T6); ISAR1 also LS64[63:60]. */
    hides(ID_ENC(6U, 1U), F(4) | F(8) | F(24) | F(28) | F(60));
    hides(ID_ENC(6U, 2U), F(8) | F(12));
    /* ID_AA64MMFR1_EL1: LO[19:16] (cortex-a76 reports 1). */
    hides(ID_ENC(7U, 1U), F(16));
    TEST_ASSERT(id_reg_filter(ID_ENC(7U, 1U), 0x10212122ULL) == 0x10202122ULL);
    /* ID_AA64MMFR3_EL1: TCRX, SCTLRX, S1PIE, S1POE, S2POE[23:20], AIE. */
    hides(ID_ENC(7U, 3U), F(0) | F(4) | F(8) | F(16) | F(20) | F(24));

    /* cortex-a72's DFR0 (PMUv3, DebugVer v8): PMUVer reads 0. */
    TEST_ASSERT(id_reg_filter(ID_ENC(5U, 0U), 0x10305106ULL) == 0x10305006ULL);

    /* Not in the table: MIDR, MPIDR, ISAR0, MMFR0, DFR1, ID_DFR0 (AArch32). */
    for (u32 enc = 0; enc < 0x80U; enc++) {
        if (enc == ID_ENC(4U, 0U) || enc == ID_ENC(4U, 1U) || enc == ID_ENC(5U, 0U) ||
            enc == ID_ENC(6U, 1U) || enc == ID_ENC(6U, 2U) || enc == ID_ENC(7U, 1U) ||
            enc == ID_ENC(7U, 3U))
            continue;
        TEST_ASSERT(id_reg_filter(enc, 0x123456789ABCDEF0ULL) == 0x123456789ABCDEF0ULL);
    }

    printf("id_filter %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
