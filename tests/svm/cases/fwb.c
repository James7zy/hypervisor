/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "fwb": the combined (stage 1 + Stage-2) memory type of guest
 * RAM. Stage 1 maps the same RAM page three times, in 1 GB blocks:
 *   VA 0x40000000 -> IPA 0x40000000  Normal WB   (code, stack, the page)
 *   VA 0x80000000 -> IPA 0x40000000  Device-nGnRnE
 *   VA 0xC0000000 -> IPA 0x40000000  Normal Non-cacheable
 * plus VA 0 -> IPA 0 Device for the vuart. With the MMU on, the guest asks
 * EL2 (fwb_hook.h) to translate the page through each alias: with FEAT_S2FWB
 * the Stage-2 forces write-back and all three read 0xff.
 */
#include "../svm_lib.h"

#define SVM_FWB_HVC     0x8600FFFBUL

#define S1_BLOCK        0x1ULL
#define S1_ATTRIDX(i)   ((u64)(i) << 2)
#define S1_AF           (1ULL << 10)
#define S1_SH_ISH       (3ULL << 8)
#define S1_SH_OSH       (2ULL << 8)
#define S1_XN           (1ULL << 54)

/* MAIR_EL1: 0 Device-nGnRE, 1 Normal WB RA/WA, 2 Device-nGnRnE, 3 Normal NC. */
#define MAIR_EL1_VALUE  (0x04ULL | (0xFFULL << 8) | (0x00ULL << 16) | (0x44ULL << 24))
/* TCR_EL1: T0SZ=25, IRGN0/ORGN0=WBWA, SH0=ISH, TG0=4K, IPS=40-bit, EPD1. */
#define TCR_EL1_VALUE   (25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | \
                         (2ULL << 32) | (1ULL << 23))

static u64 l1_table[512] __attribute__((aligned(4096)));
static u64 probe_page[512] __attribute__((aligned(4096)));

void SVM_ENTRY _start(void)
{
    u64 wb = (u64)(uintptr_t)probe_page, sctlr;

    l1_table[0] = 0x00000000ULL | S1_BLOCK | S1_ATTRIDX(0) | S1_AF | S1_SH_OSH | S1_XN;
    l1_table[1] = 0x40000000ULL | S1_BLOCK | S1_ATTRIDX(1) | S1_AF | S1_SH_ISH;
    l1_table[2] = 0x40000000ULL | S1_BLOCK | S1_ATTRIDX(2) | S1_AF | S1_SH_OSH | S1_XN;
    l1_table[3] = 0x40000000ULL | S1_BLOCK | S1_ATTRIDX(3) | S1_AF | S1_SH_ISH | S1_XN;
    __asm__ volatile("msr mair_el1, %0\n\tmsr tcr_el1, %1\n\tmsr ttbr0_el1, %2\n\t"
                     "isb\n\ttlbi vmalle1\n\tdsb nsh\n\tisb"
                     :: "r"((u64)MAIR_EL1_VALUE), "r"((u64)TCR_EL1_VALUE),
                        "r"((u64)(uintptr_t)l1_table) : "memory");
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(sctlr | 1ULL) : "memory");

    svm_puts("SVM: fwb: MMU on, asking EL2\n");
    /* the Device alias, the NC alias, the page itself */
    (void)svm_hvc4(SVM_FWB_HVC, wb + 0x40000000UL, wb + 0x80000000UL, wb);
    svm_done(svm_hvc(PSCI_VERSION, 0));
}
