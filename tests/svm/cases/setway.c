/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "setway": guest set/way cache maintenance under HCR_EL2.TSW.
 *
 *  1. dc cisw -> the hypervisor cleans the whole VM to PoC and starts
 *     tracking the caches (HCR_EL2.TVM).
 *  2. dc csw, dc isw -> already tracking: no second clean.
 *  3. MAIR/TCR/TTBR0 writes trap under TVM; they must land (read back).
 *  4. SCTLR_EL1 M|C -> "caches on": clean again, stop tracking.
 *  5. dc cisw -> tracking was off: clean again.
 * The hypervisor prints one "[hv] ... cleaned" line per clean; the gate
 * counts them (two "set/way", one "caches on").
 */
#include "../svm_lib.h"

#define S1_BLOCK        0x1ULL
#define S1_ATTRIDX(i)   ((u64)(i) << 2)
#define S1_AF           (1ULL << 10)
#define S1_SH_ISH       (3ULL << 8)
#define S1_SH_OSH       (2ULL << 8)
#define S1_XN           (1ULL << 54)

/* MAIR_EL1: index 0 Device-nGnRE, index 1 Normal WB RA/WA. */
#define MAIR_EL1_VALUE  (0x04ULL | (0xFFULL << 8))
/* TCR_EL1: T0SZ=25, WBWA, ISH, 4K, IPS 40-bit, EPD1. */
#define TCR_EL1_VALUE   (25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | \
                         (2ULL << 32) | (1ULL << 23))
#define SCTLR_M         (1ULL << 0)
#define SCTLR_C         (1ULL << 2)

static u64 l1_table[512] __attribute__((aligned(4096)));

static void fail(const char *what)
{
    svm_puts("SVM: setway BAD ");
    svm_puts(what);
    svm_puts("\n");
    svm_done(1);
}

void SVM_ENTRY _start(void)
{
    u64 v;

    __asm__ volatile("dc cisw, xzr\n\tdsb sy" ::: "memory");
    svm_puts("SVM: setway first op\n");

    __asm__ volatile("dc csw, xzr\n\tdc isw, xzr\n\tdsb sy" ::: "memory");
    svm_puts("SVM: setway tracked ops\n");

    /* VA 0 -> IPA 0 Device (the vuart), VA 1 GB -> IPA 1 GB Normal (RAM). */
    l1_table[0] = 0x00000000ULL | S1_BLOCK | S1_ATTRIDX(0) | S1_AF | S1_SH_OSH | S1_XN;
    l1_table[1] = 0x40000000ULL | S1_BLOCK | S1_ATTRIDX(1) | S1_AF | S1_SH_ISH;
    __asm__ volatile("msr mair_el1, %0\n\tmsr tcr_el1, %1\n\tmsr ttbr0_el1, %2\n\tisb"
                     :: "r"((u64)MAIR_EL1_VALUE), "r"((u64)TCR_EL1_VALUE),
                        "r"((u64)(uintptr_t)l1_table) : "memory");
    __asm__ volatile("mrs %0, mair_el1" : "=r"(v));
    if (v != MAIR_EL1_VALUE)
        fail("MAIR_EL1");
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(v));
    if (v != TCR_EL1_VALUE)
        fail("TCR_EL1");
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(v));
    if (v != (u64)(uintptr_t)l1_table)
        fail("TTBR0_EL1");
    svm_puts("SVM: setway TVM writes landed\n");

    __asm__ volatile("tlbi vmalle1\n\tdsb nsh\n\tisb\n\tmrs %0, sctlr_el1" : "=r"(v));
    v |= SCTLR_M | SCTLR_C;
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(v) : "memory");
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(v));
    if ((v & (SCTLR_M | SCTLR_C)) != (SCTLR_M | SCTLR_C))
        fail("SCTLR_EL1");
    svm_puts("SVM: setway caches on\n");

    __asm__ volatile("dc cisw, xzr\n\tdsb sy" ::: "memory");
    svm_puts("SVM: setway done\n");
    svm_done(0);
}
