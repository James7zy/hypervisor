/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "smmu" (HV-028/ARM): VM1 drives QEMU's edu device, whose DMA
 * goes through the SMMUv3 with VM1's domain (IPA 0x40200000 + 2 MB ->
 * PA 0xC0200000). The board profile maps the device's ECAM page and its
 * 1 MB BAR window into VM1; the guest sets the BAR and bus mastering itself.
 *
 *   1. inside the domain: RAM -> edu buffer -> RAM; the copy must arrive.
 *   2. outside: aim the copy at PA_OF(dst), dst's own backing address.
 *      Untranslated (SMMU bypass, or no SMMU) it would land in dst; through
 *      the domain that IOVA is unmapped, so dst stays untouched and the
 *      hypervisor reports the fault (the gate expects its line).
 * VM0 runs smmu_unassigned: a second edu at 00:03.0 whose StreamID nobody
 * was given. VM0's RAM is identity-mapped, so an untranslated copy would
 * arrive in its own RAM; the aborting default STE must stop it.
 */
#include "../svm_lib.h"

#ifdef SMMU_UNASSIGNED
#define ECAM      (0x3f000000UL + (0x18UL << 12))   /* 00:03.0 */
#define BAR       0x10100000UL
#else
#define ECAM      (0x3f000000UL + (0x10UL << 12))   /* 00:02.0 */
#define BAR       0x10000000UL
#endif
#define PA_OF(a)  ((a) - 0x40200000UL + 0xC0200000UL)
#define EDU_BUF   0x40000UL                         /* the device's own buffer */
#define SRC       0x40300000UL                      /* inside VM1's 2 MB */
#define DST       0x40301000UL
#define DST_OUT   0x40302000UL

static unsigned int r32(unsigned long a) { return *(volatile unsigned int *)a; }
static void w32(unsigned long a, unsigned int v) { *(volatile unsigned int *)a = v; }
static unsigned long r64(unsigned long a) { return *(volatile unsigned long *)a; }
static void w64(unsigned long a, unsigned long v) { *(volatile unsigned long *)a = v; }

static void wait_ms(unsigned long ms)
{
    unsigned long start, now, freq;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(start) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    do
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
    while (now - start < freq / 1000UL * ms);
}

/* One edu DMA (cmd bit 1: buffer -> RAM); it runs from a 100 ms timer. */
static int dma(unsigned long src, unsigned long dst, unsigned long cmd)
{
    w64(BAR + 0x80, src);
    w64(BAR + 0x88, dst);
    w64(BAR + 0x90, 8);
    w64(BAR + 0x98, cmd | 1UL);
    for (unsigned long n = 0; n < 2000000000UL; n++)
        if ((r64(BAR + 0x98) & 1UL) == 0UL)
            return 0;
    return -1;
}

void SVM_ENTRY _start(void)
{
    if (r32(ECAM) != 0x11e81234U) {
        svm_puts("[svm] smmu: no edu device\n");
        svm_done(1);
    }
    w32(ECAM + 0x10, (unsigned int)BAR);            /* BAR0 */
    w32(ECAM + 0x04, 0x6U);                         /* memory space, bus master */
    if (r32(BAR) != 0x010000edU) {
        svm_puts("[svm] smmu: edu BAR not reachable\n");
        svm_done(1);
    }
    w64(SRC, 0x5a5a1234c0ffee11UL);
    w64(DST, 0);
    w64(DST_OUT, 0);
    __asm__ volatile("dsb sy" ::: "memory");

#ifdef SMMU_UNASSIGNED
    int rc = dma(SRC, EDU_BUF, 0) | dma(EDU_BUF, DST, 2);

    wait_ms(1000);          /* print after VM1 (done at ~0.5 s): one console */
    if (rc != 0)
        svm_puts("[svm] smmu: DMA never completed\n");
    else if (r64(DST) == 0UL)
        svm_puts("[svm] smmu: VM0's unassigned device: DMA aborted\n");
    else
        svm_puts("[svm] smmu: VM0's unassigned device: DMA ARRIVED\n");
    svm_done(0);
#endif
    if (dma(SRC, EDU_BUF, 0) != 0 || dma(EDU_BUF, DST, 2) != 0)
        svm_puts("[svm] smmu: DMA never completed\n");
    else if (r64(DST) == 0x5a5a1234c0ffee11UL)
        svm_puts("[svm] smmu: DMA inside the domain arrived\n");
    else
        svm_puts("[svm] smmu: DMA inside the domain lost\n");

    if (dma(EDU_BUF, PA_OF(DST_OUT), 2) != 0)
        svm_puts("[svm] smmu: DMA never completed\n");
    else if (r64(DST_OUT) == 0UL)
        svm_puts("[svm] smmu: DMA to its own backing PA blocked\n");
    else
        svm_puts("[svm] smmu: DMA to its own backing PA LANDED\n");
    wait_ms(100);           /* the hypervisor polls the event queue at 100 Hz */
    svm_done(0);
}
