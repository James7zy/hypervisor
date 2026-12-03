/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "traps" (m11-pre-a slice 3): the new HCR_EL2 trap set, made
 * observable in order:
 *
 *  1. midr_el1 read -- HCR.TID3 traps ID-group reads; the handler forwards
 *     a value whose top byte is the ARM implementer (0x41).
 *  2. wfi -- HCR.TWI traps it (QEMU: target/arm/tcg/op_helper.c
 *     check_wfx_trap reports ELR AT the instruction); the handler advances
 *     past it as a no-op. Reaching the next print proves the return path.
 *  3. wfe -- not trapped since HV-009 (TWE clear); it returns in place.
 *  4. HV-009 ID filter: ID_AA64DFR0_EL1.PMUVer reads 0 (cortex-a72 has
 *     PMUv3, so only the hide table makes it 0), and MDSCR_EL1 -- a debug
 *     register (Op0=2) trapped by MDCR_EL2.TDA, sharing CRn=0 with the ID
 *     group -- reads 0, not the ID_ISAR2_EL1 value the old decode forwarded.
 *
 * Not covered: HCR.TSC/handle_smc. Without EL3, QEMU forces TSC to RES0
 * (target/arm/helper.c hcr_write) and a guest smc UNDEFs at EL1 -- it never
 * reaches EL2, so smc interception is static-verified until real hardware
 * with EL3 (M15, RK3588).
 */
#include "../svm_lib.h"

static int midr_impl_ok(void)
{
    unsigned long midr;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    return (midr >> 24) == 0x41UL;   /* implementer 0x41 = ARM Ltd */
}

static volatile int g_fired;

/* Minimal vtimer wake handler (M11 B2): disarm + EOI; the wfi-block wake. */
void svm_irq_handler(void)
{
    unsigned long iar, intid;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    intid = iar & 0xFFFFFFUL;

    if (intid == 27U) {
        __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(0UL));
        __asm__ volatile("isb");
        svm_puts("SVM: timer woke\n");
    }

    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0"        :: "r"(iar));
    __asm__ volatile("isb");
    g_fired = 1;
}

void SVM_ENTRY _start(void)
{
    svm_puts(midr_impl_ok() ? "SVM: TID3 MIDR forwarded (impl=0x41)\n"
                            : "SVM: TID3 MIDR BAD\n");
    /* HV-034: alone on its pCPU, a bare wfi is not trapped -- it sleeps on
     * the hardware until an interrupt. Arm the virtual timer as the wake
     * source, then sleep. */
    {
        unsigned long freq;
        svm_gic_el1_init();
        __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
        __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 100UL));
        __asm__ volatile("msr CNTV_CTL_EL0, %0"  :: "r"(1UL));
        __asm__ volatile("isb");
        __asm__ volatile("msr daifclr, #2");
        while (!g_fired)
            __asm__ volatile("wfi");
        __asm__ volatile("msr daifset, #2");
    }
    svm_puts("SVM: wfi slept and woke (idle passthrough)\n");
    __asm__ volatile("sevl; wfe");     /* sevl: the wfe returns at once */
    svm_puts("SVM: wfe returned in place\n");
    {
        unsigned long dfr0, mdscr;
        __asm__ volatile("mrs %0, id_aa64dfr0_el1" : "=r"(dfr0));
        __asm__ volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
        svm_puts(((dfr0 >> 8) & 0xFUL) == 0UL ? "SVM: ID filter hides PMU\n"
                                              : "SVM: ID filter PMU BAD\n");
        svm_puts(mdscr == 0UL ? "SVM: MDSCR_EL1 is not an ID register\n"
                              : "SVM: MDSCR_EL1 BAD\n");
    }
    svm_done(0);
}
