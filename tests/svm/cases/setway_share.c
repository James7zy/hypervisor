/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "setway_share": a guest's set/way cleans on a SHARED pCPU.
 * Profile svm_xvm (VM0 vCPU0 and VM1 vCPU1 share pCPU0) with VM0 given
 * 1016 MB of RAM (SVM_MEM_SIZE): about the 1 GB the Service VM maps, and
 * all that fits below EL2's memory at 0x7FC00000. One source, built
 * twice (-DXVM_ID=0/1).
 *
 * VM0 v0 turns its MMU and caches on and then repeats, CLEANS times,
 *     dc cisw            (TVM off: EL2 cleans all of VM0's RAM, TVM on)
 *     msr sctlr_el1, x   (the same value, caches on: TVM off, no clean)
 * the cheapest loop that makes every second trap a whole-VM clean. The
 * first clean is timed; in the next ones, until one tells, the vtimer is
 * due half that time ahead, with IRQs open: a clean is one instruction to
 * the guest, so the IRQ must arrive after it (ELR_EL1 past the dc), never
 * between its chunks (ELR_EL1 at the dc). A try where the timer fired
 * before the dc (ISTATUS read just before it, or ELR_EL1 at that read; a
 * stalled host) or after the clean tells nothing, and the next clean
 * tries again. Only a timer that fires between that read and the dc, one
 * instruction, could look like a leak.
 *
 * VM1 v1 never yields: it spins on CNTVCT for WINDOW_MS and keeps its
 * longest gap. The EL2 tick takes pCPU0 from each side after a 10 ms
 * quantum, but only on a return to the guest. A clean done in one go
 * keeps VM1 v1 off pCPU0 until it is all clean (about 172 ms on TCG);
 * done in pieces, with a return to the guest between them, the gap stays
 * near one quantum. The 60 ms limit lets the host stall VM1's pCPU for
 * about 50 ms on top of VM0's quantum, and still fails a clean that
 * holds the pCPU unless TCG cleans almost three times faster.
 *
 * Run: make test-qemu-setway-share   (in the `test` aggregate)
 */
#include "../svm_lib.h"

#ifndef XVM_ID
#error "build with -DXVM_ID=0 or 1"
#endif

#define PSCI_CPU_ON_64  0xC4000003UL
#define CLEANS          3
#define WINDOW_MS       2000UL
#define GAP_MS          60UL     /* a quantum is 10 ms */

static unsigned long now(void)
{
    unsigned long c;
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

static unsigned long ms(unsigned long n)
{
    unsigned long f;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return n * (f / 1000UL);
}

#if XVM_ID == 0
#define S1_BLOCK        0x1ULL
#define S1_ATTRIDX(i)   ((u64)(i) << 2)
#define S1_AF           (1ULL << 10)
#define S1_SH_ISH       (3ULL << 8)
#define S1_SH_OSH       (2ULL << 8)
#define S1_XN           (1ULL << 54)
/* As setway.c: index 0 Device-nGnRE, index 1 Normal WB; T0SZ=25, 4K. */
#define MAIR_EL1_VALUE  (0x04ULL | (0xFFULL << 8))
#define TCR_EL1_VALUE   (25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | \
                         (2ULL << 32) | (1ULL << 23))
#define SCTLR_M         (1ULL << 0)
#define SCTLR_C         (1ULL << 2)

static u64 l1_table[512] __attribute__((aligned(4096)));
static volatile u64 g_irq_elr;              /* where the vtimer IRQ came */

/* One set/way clean, the vtimer due `due` ahead with IRQs open over it:
 * 1 the IRQ came after the clean, 2 inside it, 0 the try tells nothing. */
static int clean_vtimer(u64 v, u64 due)
{
    u64 after, ctl;

    g_irq_elr = 0;
    __asm__ volatile("msr CNTV_TVAL_EL0, %2\n\tmov x9, #1\n\tmsr CNTV_CTL_EL0, x9\n\t"
                     "isb\n\tadr %0, 1f\n\tmsr daifclr, #2\n\tmrs %1, CNTV_CTL_EL0\n\t"
                     "dc cisw, xzr\n1:\tmsr daifset, #2\n\tdsb sy\n\tmsr sctlr_el1, %3\n\tisb"
                     : "=&r"(after), "=&r"(ctl) : "r"(due), "r"(v) : "x9", "memory");
    __asm__ volatile("msr CNTV_CTL_EL0, xzr\n\tisb");
    if ((ctl & 4U) != 0U || g_irq_elr == after - 8U)   /* ISTATUS, or at the mrs */
        return 0;
    return g_irq_elr == after ? 1 : g_irq_elr == after - 4U ? 2 : 0;
}

void svm_irq_handler(void)
{
    u64 iar, elr;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1\n\tmrs %1, elr_el1" : "=r"(iar), "=r"(elr));
    if ((iar & 0xFFFFFFULL) == 27U && g_irq_elr == 0U)
        g_irq_elr = elr;
    __asm__ volatile("msr CNTV_CTL_EL0, xzr\n\tisb\n\tmsr ICC_EOIR1_EL1, %0\n\tisb"
                     :: "r"(iar) : "memory");
}

/* VM0 vCPU0 (pCPU0, shared with VM1 v1): the guest that cleans. */
void SVM_ENTRY _start(void)
{
    unsigned long t = now();
    u64 v;

    while (now() < t + ms(100))
        ;                                   /* VM1 v1 is on pCPU0 by now */
    /* VA 0 -> IPA 0 Device (the vuart), VA 1 GB -> IPA 1 GB Normal (RAM). */
    l1_table[0] = 0x00000000ULL | S1_BLOCK | S1_ATTRIDX(0) | S1_AF | S1_SH_OSH | S1_XN;
    l1_table[1] = 0x40000000ULL | S1_BLOCK | S1_ATTRIDX(1) | S1_AF | S1_SH_ISH;
    __asm__ volatile("msr mair_el1, %1\n\tmsr tcr_el1, %2\n\tmsr ttbr0_el1, %3\n\t"
                     "isb\n\ttlbi vmalle1\n\tdsb nsh\n\tisb\n\tmrs %0, sctlr_el1"
                     : "=r"(v) : "r"((u64)MAIR_EL1_VALUE), "r"((u64)TCR_EL1_VALUE),
                       "r"((u64)(uintptr_t)l1_table) : "memory");
    v |= SCTLR_M | SCTLR_C;
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(v) : "memory");

    svm_gic_el1_init();
    u64 t0 = now(), took;
    int seen = 0;

    __asm__ volatile("dc cisw, xzr\n\tdsb sy\n\tmsr sctlr_el1, %0\n\tisb"
                     :: "r"(v) : "memory");
    took = now() - t0;
    for (int i = 1; i < CLEANS; i++) {
        if (seen == 0) {
            seen = clean_vtimer(v, took / 2U);
        } else {
            __asm__ volatile("dc cisw, xzr\n\tdsb sy\n\tmsr sctlr_el1, %0\n\tisb"
                             :: "r"(v) : "memory");
        }
    }
    svm_puts(seen == 1 ? "SWSHARE0: vtimer IRQ after the clean\n" :
             seen == 2 ? "SWSHARE0: CHECK FAILED vtimer IRQ inside the clean\n" :
                         "SWSHARE0: CHECK FAILED vtimer fired before each try\n");
    svm_puts("SWSHARE0: cleans done\n");
    for (;;)
        __asm__ volatile("wfi");             /* BLOCKED: pCPU0 is VM1's */
}
#else
static volatile unsigned char v1_stack[0x4000] __attribute__((aligned(16), used));

static void put_dec(unsigned long v)
{
    char buf[21];
    unsigned int i = sizeof(buf) - 1U;

    buf[i] = '\0';
    do {
        buf[--i] = (char)('0' + (unsigned int)(v % 10UL));
        v /= 10UL;
    } while (v != 0UL);
    svm_puts(&buf[i]);
}

static void secondary_main(void) __attribute__((used, noreturn));

extern char swshare_secondary_entry[];
__asm__(
    ".global swshare_secondary_entry\n"
    "swshare_secondary_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =v1_stack + 0x4000\n"
    "   mov sp, x0\n"
    "   b secondary_main\n"
);

/* VM1 vCPU1 (pCPU0, shared with VM0 v0): the neighbour. */
static void secondary_main(void)
{
    unsigned long last, t, d, gap = 0, ran = 0;
    unsigned long end = now() + ms(WINDOW_MS);

    svm_puts("SWSHARE1: start\n");
    for (last = now(); (t = now()) < end; last = t) {
        d = t - last;
        if (d > gap)
            gap = d;
        if (d < ms(1))
            ran += d;               /* VM1 v1 was on pCPU0 throughout d */
    }
    svm_puts("SWSHARE1: longest gap ");
    put_dec(gap / ms(1));
    svm_puts(" ms, ran ");
    put_dec(ran / ms(1));
    svm_puts(" of ");
    put_dec(WINDOW_MS);
    svm_puts(" ms\n");
    svm_puts(gap < ms(GAP_MS) ? "SWSHARE1: longest gap under 60 ms\n" :
                                "SWSHARE1: CHECK FAILED longest gap\n");
    svm_done(0);
}

/* VM1 vCPU0 (pCPU2, silent): brings v1 up on pCPU0. */
void SVM_ENTRY _start(void)
{
    if (svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)swshare_secondary_entry, 0UL) != 0)
        svm_puts("SWSHARE1: CPU_ON FAILED\n");
    for (;;)
        __asm__ volatile("wfi");
}
#endif
