/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_ARCH_SYSREG_H
#define HV_ARCH_SYSREG_H

#include <types.h>

#define HCR_EL2_VM   (1ULL << 0)
#define HCR_EL2_FMO  (1ULL << 3)
#define HCR_EL2_IMO  (1ULL << 4)
#define HCR_EL2_AMO  (1ULL << 5)
#define HCR_EL2_TWI  (1ULL << 13)
#define HCR_EL2_TWE  (1ULL << 14)
#define HCR_EL2_TID3 (1ULL << 18)
#define HCR_EL2_TSC  (1ULL << 19)
#define HCR_EL2_TIDCP (1ULL << 20)  /* guest IMPDEF registers trap */
#define HCR_EL2_TACR (1ULL << 21)   /* guest ACTLR_EL1 traps */
#define HCR_EL2_TSW  (1ULL << 22)   /* guest DC ISW/CSW/CISW trap */
#define HCR_EL2_TVM  (1ULL << 26)   /* guest EL1 MMU-control writes trap */
#define HCR_EL2_RW   (1ULL << 31)
#define HCR_EL2_TLOR (1ULL << 35)   /* guest LORegion registers trap */
#define HCR_EL2_TERR (1ULL << 36)
#define HCR_EL2_FWB  (1ULL << 46)   /* stage 2 forces write-back (S2FWB) */

/* Non-VHE host idle routes physical IRQs before the first guest entry. */
#define HCR_EL2_HOST_BASE (HCR_EL2_RW | HCR_EL2_FMO | HCR_EL2_IMO | HCR_EL2_AMO)
/* No TWE: a trapped wfe only stepped over the instruction. */
#define HCR_EL2_GUEST_BASE (HCR_EL2_HOST_BASE | HCR_EL2_VM | HCR_EL2_TWI | \
                            HCR_EL2_TID3 | HCR_EL2_TSC | HCR_EL2_TSW | \
                            HCR_EL2_TIDCP | HCR_EL2_TACR)
_Static_assert(HCR_EL2_HOST_BASE == 0x80000038ULL, "host HCR baseline");
_Static_assert(HCR_EL2_GUEST_BASE == 0x807c2039ULL, "guest HCR baseline");

/* MDCR_EL2: trap guest PMU (TPM/TPMCR), debug-register (TDA/TDOSA/TDRA),
 * SPE (TPMS) and TRFCR_EL1 (TTRF) access, the last two RES0 on a CPU
 * without the feature; at boot on every pCPU, then per vCPU
 * (vcpu_mdcr: a real-time VM may have the PMU). Not TDE: that would also
 * take the guest's own BRK (Linux WARN/BUG) to EL2. HPMN[4:0] keeps the
 * value firmware or reset left (PMCR_EL0.N): 0 needs FEAT_HPMN0. */
#define MDCR_EL2_HPMN_MASK 0x1FULL
#define MDCR_EL2_TPMCR (1ULL << 5)
#define MDCR_EL2_TPM   (1ULL << 6)
#define MDCR_EL2_TDA   (1ULL << 9)
#define MDCR_EL2_TDOSA (1ULL << 10)
#define MDCR_EL2_TDRA  (1ULL << 11)
#define MDCR_EL2_TPMS  (1ULL << 14)
#define MDCR_EL2_HPMD  (1ULL << 17)   /* PMUv3p1: no event counting at EL2 */
#define MDCR_EL2_TTRF  (1ULL << 19)
#define MDCR_EL2_DEBUG_TRAPS (MDCR_EL2_TPMS | MDCR_EL2_TTRF | \
                              MDCR_EL2_TDA | MDCR_EL2_TDOSA | MDCR_EL2_TDRA)
#define MDCR_EL2_TRAPS (MDCR_EL2_DEBUG_TRAPS | MDCR_EL2_TPMCR | MDCR_EL2_TPM)
/* ID_AA64DFR0_EL1.PMUVer[11:8]: 0 none, 1 PMUv3, 4 PMUv3p1, 0xF IMP DEF */
#define DFR0_PMUVER_MASK  (0xFULL << 8)
#define DFR0_PMUVER(dfr0) (((dfr0) & DFR0_PMUVER_MASK) >> 8)
#define PMCR_N(pmcr)      (((pmcr) >> 11) & 0x1FULL)

/* CPTR_EL2, E2H=0: the RES1 bits [13:12] and [9:0], plus TTA (system-register
 * trace) and TAM (activity monitors): neither is switched per VM, so a guest
 * access traps to handle_sysreg_trap's default, which UNDEFs it.
 * TFP and TCPAC clear: guest FP/SIMD runs untrapped (eager save/restore). */
#define CPTR_EL2_TTA  (1ULL << 20)
#define CPTR_EL2_TAM  (1ULL << 30)
#define CPTR_EL2_INIT (0x33FFULL | CPTR_EL2_TTA | CPTR_EL2_TAM)
_Static_assert(CPTR_EL2_INIT == 0x401033FFULL, "CPTR_EL2 traps trace and AMU");

#define SYSREG_READ(reg) ({                              \
    u64 __v;                                             \
    __asm__ volatile("mrs %0, " #reg : "=r"(__v));       \
    __v;                                                 \
})

#define SYSREG_WRITE(reg, val) do {                      \
    u64 __v = (u64)(val);                                \
    __asm__ volatile("msr " #reg ", %0" :: "r"(__v));    \
} while (0)

#define MDCR_EL2_INIT() SYSREG_WRITE(MDCR_EL2, \
    (SYSREG_READ(MDCR_EL2) & MDCR_EL2_HPMN_MASK) | MDCR_EL2_TRAPS)

/* VPIDR_EL2 is what a guest's MIDR_EL1 read returns (never trapped), and
 * resets UNKNOWN: each pCPU gives its own MIDR, as Linux's EL2 setup does
 * (__init_el2_nvhe_idregs); the guest picks its errata workarounds by it.
 * VMPIDR_EL2 is per vCPU (vcpu_arch_load/resume). */
#define VPIDR_EL2_INIT() SYSREG_WRITE(VPIDR_EL2, SYSREG_READ(MIDR_EL1))

/* FEAT_S2FWB: ID_AA64MMFR2_EL1.FWB[43:40] (by encoding: the name needs
 * an armv8.4 assembler). Read once, by stage2_init on the boot pCPU; the
 * guests' HCR_EL2.FWB follows stage2_fwb_attr, so the two cannot disagree
 * (a system mixing FWB and non-FWB cores runs without it only if the boot
 * core lacks it -- as in Linux, FWB is assumed system-wide). */
static inline bool cpu_has_s2fwb(void)
{
    return ((SYSREG_READ(S3_0_C0_C7_2) >> 40) & 0xFULL) != 0ULL;
}
/* HCRX_EL2 exists with FEAT_HCX, ID_AA64MMFR1_EL1.HCX[43:40] (both by
 * encoding: the names need an armv8.7 assembler). Its reset value is
 * UNKNOWN, so every pCPU writes it in full. MSCEn lets EL1 and EL0 run the
 * FEAT_MOPS memcpy/memset instructions the ID filter reports: clear, they
 * are UNDEFINED and a guest libc that picked them by HWCAP dies of SIGILL.
 * Every other bit stays 0: its feature is hidden or absent, or 0 is the
 * no-trap value (FEAT_XS, FEAT_CMOW on -cpu max). MRRS, MSRR and FPMR
 * trap, to UNDEF: the ID filter hides D128 and FPMR.
 * ponytail: MCE2 stays 0, so a MOPS option-mismatch exception would go to
 * the guest's EL1; it cannot happen while vCPUs never change pCPU. Once
 * they can migrate, set MCE2 and handle EC 0x27 at EL2 as KVM does. */
/* ACTLR_EL2 and HACR_EL2 are IMPLEMENTATION DEFINED and keep what
 * firmware left; on Cortex-A55/A76 an ACTLR_EL2 bit lets EL1 write the
 * core's and the cluster's control registers (CPUACTLR, CPUPWRCTLR,
 * CLUSTER*) without a trap. Every pCPU writes both 0: no such write
 * reaches the hardware even if TIDCP were cleared. EL2 never powers a
 * core down, so the boot paths (cpu_arch_init, secondary_main) are all
 * the paths a pCPU comes up by. */
#define IMPDEF_EL2_INIT() do {                                  \
    SYSREG_WRITE(ACTLR_EL2, 0ULL);                              \
    SYSREG_WRITE(HACR_EL2, 0ULL);                               \
} while (0)

/* The vector table head.S chose for this pCPU: one boot line where guest
 * exits run the branch-history loop (vectors.S), none elsewhere. */
extern char hv_vectors_bhb[];
#define BHB_EL2_REPORT(id) do {                                 \
    if (SYSREG_READ(VBAR_EL2) == (u64)(uintptr_t)hv_vectors_bhb) \
        printk("[hv] pCPU%u: guest exits clear the branch history\n", \
               (unsigned)(id));                                 \
} while (0)

#define HCRX_EL2_MSCEN (1ULL << 11)
#define HCRX_EL2_INIT() do {                                    \
    if (((SYSREG_READ(S3_0_C0_C7_1) >> 40) & 0xFULL) != 0ULL)   \
        SYSREG_WRITE(S3_4_C1_C2_2, HCRX_EL2_MSCEN);             \
} while (0)

/* FEAT_FGT, ID_AA64MMFR0_EL1.FGT[59:56] (1: FGT, 2: FGT2; by encoding).
 * The fine-grained trap registers reset UNKNOWN, and a stray 1 sends a
 * guest's MIDR/MPIDR read, TLBI or ERET to EL2. Every pCPU writes them 0,
 * as Linux's __init_el2_fgt(2): no fine-grained trap. Their nXXX bits then
 * trap -- registers of features EL2 does not switch, hidden by the ID
 * filter (SME, AIE, S1PIE, S1POE, S2POE, GCS, THE, PFAR, LS64, BRBE, SPE,
 * PMUv3p9, Debugv8p9, STEP2, SPMU, SRMASK, PoPS). Only RASv2's ERXGSR_EL1
 * is visible and traps: it reads 0, no error record. HAFGRTR_EL2 exists
 * only with AMU, ID_AA64PFR0_EL1.AMU[47:44]. */
#define FGT_EL2_INIT() do {                                                \
    const u64 fgt_ = (SYSREG_READ(S3_0_C0_C7_0) >> 56) & 0xFULL;          \
    if (fgt_ != 0ULL) {                                                   \
        SYSREG_WRITE(S3_4_C1_C1_4, 0ULL);   /* HFGRTR_EL2 */              \
        SYSREG_WRITE(S3_4_C1_C1_5, 0ULL);   /* HFGWTR_EL2 */              \
        SYSREG_WRITE(S3_4_C1_C1_6, 0ULL);   /* HFGITR_EL2 */              \
        SYSREG_WRITE(S3_4_C3_C1_4, 0ULL);   /* HDFGRTR_EL2 */             \
        SYSREG_WRITE(S3_4_C3_C1_5, 0ULL);   /* HDFGWTR_EL2 */             \
        if (((SYSREG_READ(S3_0_C0_C4_0) >> 44) & 0xFULL) != 0ULL)         \
            SYSREG_WRITE(S3_4_C3_C1_6, 0ULL);   /* HAFGRTR_EL2 */         \
    }                                                                     \
    if (fgt_ >= 2ULL) {                                                   \
        SYSREG_WRITE(S3_4_C3_C1_2, 0ULL);   /* HFGRTR2_EL2 */             \
        SYSREG_WRITE(S3_4_C3_C1_3, 0ULL);   /* HFGWTR2_EL2 */             \
        SYSREG_WRITE(S3_4_C3_C1_7, 0ULL);   /* HFGITR2_EL2 */             \
        SYSREG_WRITE(S3_4_C3_C1_0, 0ULL);   /* HDFGRTR2_EL2 */            \
        SYSREG_WRITE(S3_4_C3_C1_1, 0ULL);   /* HDFGWTR2_EL2 */            \
    }                                                                     \
} while (0)

#endif /* HV_ARCH_SYSREG_H */
