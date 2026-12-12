/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "vgicfuzz": the virtual GIC's MMIO is a trust boundary every
 * guest reaches. With IRQs masked, this guest makes 20000 pseudo-random
 * accesses (xorshift, fixed seed: a failure replays) to the distributor
 * and to all redistributor frames, 1/2/4/8 bytes aligned to the size,
 * read or write, any value. A GICR offset is a frame, its RD or SGI page
 * and, five times in eight, a register offset from the table below (a
 * uniform offset over 512 KB would almost never hit one); twice in eight
 * anywhere in the page's first 4 KB, once anywhere at all. Any width or
 * offset in the windows must be handled (RAZ/WI where nothing is
 * decoded, as KVM does), never an abort: the hypervisor
 * must neither crash nor report an unhandled exit (the forbid list).
 *
 * Then it puts the GIC back as a driver would after a reset -- every SPI
 * and PPI disabled, unpended and deactivated, its redistributor awake --
 * unmasks, takes whatever the fuzzing left pending, and must still get
 * 5 virtual timer interrupts on PPI 27: the emulation is still coherent.
 */
#include "../svm_lib.h"

#define GICD          0x08000000UL
#define GICD_SIZE     0x10000UL
#define GICR          0x080A0000UL
#define GICR_SIZE     0x80000UL     /* 4 frames of 128 KB: NR_CPUS */
#define SGI_BASE      0x10000UL
#define VTIMER_INTID  27U
#define ACCESSES      20000U
#define ROUNDS        5U

/* RD: CTLR, WAKER, PROPBASER, PENDBASER; SGI: IGROUPR0, I[SC]ENABLER0,
 * I[SC]PENDR0, I[SC]ACTIVER0, IPRIORITYR, ICFGR0/1 (either page gets all). */
static const unsigned short gicr_regs[16] = {
    0x000, 0x014, 0x070, 0x078, 0x080, 0x100, 0x180, 0x200,
    0x280, 0x300, 0x380, 0x400, 0x408, 0x418, 0xC00, 0xC04,
};

static volatile unsigned int g_timer;
static volatile unsigned int g_other;

static unsigned long g_seed = 0x9E3779B97F4A7C15UL;

static unsigned long rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 7;
    g_seed ^= g_seed << 17;
    return g_seed;
}

static void w32(unsigned long a, unsigned int v)
{
    *(volatile unsigned int *)a = v;
}

static void access(unsigned long a, unsigned int size, int write, unsigned long v)
{
    switch (size) {
    case 1:
        if (write) *(volatile unsigned char *)a = (unsigned char)v;
        else (void)*(volatile unsigned char *)a;
        break;
    case 2:
        if (write) *(volatile unsigned short *)a = (unsigned short)v;
        else (void)*(volatile unsigned short *)a;
        break;
    case 4:
        if (write) *(volatile unsigned int *)a = (unsigned int)v;
        else (void)*(volatile unsigned int *)a;
        break;
    default:
        if (write) *(volatile unsigned long *)a = v;
        else (void)*(volatile unsigned long *)a;
        break;
    }
}

void svm_irq_handler(void)
{
    unsigned long iar;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    if ((iar & 0xFFFFFFUL) == 1023UL)
        return;
    if ((iar & 0xFFFFFFUL) == VTIMER_INTID) {
        __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(0UL));    /* line drops */
        __asm__ volatile("isb");
        g_timer++;
    } else {
        g_other++;              /* left pending by the fuzzing: just complete */
    }
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));
    __asm__ volatile("isb");
}

static void gic_clean(void)
{
    unsigned long rd = GICR;    /* vCPU 0's frame: vCPU 1 stays OFF */

    w32(GICD, 0U);              /* GICD_CTLR off while the lines are reset */
    for (unsigned long r = 1; r < 32; r++) {    /* SPIs 32..1019 */
        w32(GICD + 0x180UL + r * 4UL, ~0U);     /* ICENABLER */
        w32(GICD + 0x280UL + r * 4UL, ~0U);     /* ICPENDR */
        w32(GICD + 0x380UL + r * 4UL, ~0U);     /* ICACTIVER */
    }
    w32(rd + SGI_BASE + 0x180UL, ~0U);          /* ICENABLER0 */
    w32(rd + SGI_BASE + 0x280UL, ~0U);          /* ICPENDR0 */
    w32(rd + SGI_BASE + 0x380UL, ~0U);          /* ICACTIVER0 */
    *(volatile unsigned char *)(rd + SGI_BASE + 0x400UL + VTIMER_INTID) = 0xA0U;
    __asm__ volatile("dsb sy" ::: "memory");
    svm_gic_el1_init();         /* CTLR, WAKER, SGI groups and enables */
    w32(rd + SGI_BASE + 0x80UL, ~0U);           /* IGROUPR0: PPIs Group 1 too */
    w32(rd + SGI_BASE + 0x100UL, 1U << VTIMER_INTID);   /* ISENABLER0 */
    __asm__ volatile("dsb sy; isb" ::: "memory");
}

void SVM_ENTRY _start(void)
{
    unsigned long freq;

    svm_gic_el1_init();         /* PSTATE.I stays masked while fuzzing */
    for (unsigned int i = 0; i < ACCESSES; i++) {
        unsigned long r = rnd(), v = rnd();
        unsigned int size = 1U << (r & 3U);
        int gicd = (r & 4UL) != 0UL;
        unsigned long off = (r >> 8) % (gicd ? GICD_SIZE : GICR_SIZE);

        if (!gicd && ((r >> 4) & 7UL) != 0UL)       /* frame and page */
            off = ((r >> 8) & 3UL) * 0x20000UL + ((r >> 10) & 1UL) * SGI_BASE +
                  (((r >> 4) & 7UL) < 3UL ? (r >> 11) % 0x1000UL
                                          : gicr_regs[(r >> 11) & 15UL] + ((r >> 15) & 7UL));

        access((gicd ? GICD : GICR) + (off & ~(unsigned long)(size - 1U)),
               size, (r & 8UL) != 0UL, v);
    }
    svm_puts("[svm] vgicfuzz: 20000 accesses survived\n");

    gic_clean();
    __asm__ volatile("msr daifclr, #2");
    for (volatile unsigned int spin = 0; spin < 100000U; spin++)
        ;                       /* drain what the fuzzing left pending */
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    for (unsigned int i = 0; i < ROUNDS; i++) {
        unsigned int before = g_timer;

        __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 1000UL));
        __asm__ volatile("msr CNTV_CTL_EL0, %0"  :: "r"(1UL));
        __asm__ volatile("isb");
        while (g_timer == before)
            __asm__ volatile("wfi");
    }
    svm_puts("[svm] vgicfuzz: virtual timer still delivered\n");
    svm_done(g_timer);
}
