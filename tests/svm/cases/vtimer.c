/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "vtimer" (M2.5): hardware-forwarded virtual-timer injection.
 *
 * Flow: install the shared vectors and enable the ICC_* interface, arm the
 * EL1 virtual timer (CNTV_TVAL/CTL), unmask PSTATE.I, and wait: PPI 27
 * resets disabled, so nothing arrives until GICR_ISENABLER0 enables it.
 * The timer PPI (INTID 27) fires, is taken at EL2, and is hardware-forwarded
 * back into this guest's vGIC (ICH_LR0.HW=1). svm_irq_handler disarms the
 * timer (dropping the level-sensitive line), priority-drops (EOIR1) and
 * deactivates (DIR) the virtual INTID — releasing the physical INTID via
 * the LR HW linkage.
 *
 * Then EOImode=1 (ICC_CTLR_EL1): EOIR only drops priority and the trapped
 * DIR must deactivate. Three more timer IRQs and three self-SGIs each need
 * the previous one deactivated -- an Active LR or physical PPI blocks the
 * next.
 *
 * Along the way the trapped ICC_RPR_EL1 reads idle (0xFF) outside the
 * handler and the timer's priority (0xA0, the reset value) inside it, and
 * ICC_CTLR_EL1 reports the implemented priority bits. Last, SPI 40 and
 * SGI 3 get priorities by byte write and PMR lets only the higher one in,
 * and a high-priority SGI takes a list register held by a lower pending
 * one, and a high-priority SPI is taken over a full flush of lower SGIs;
 * a priority raised (SGI and SPI) or lowered while listed takes effect
 * at once, the vtimer's in LR0 as well. Finally, with SPI 40 and SGIs 4 and 5
 * made Active by hand filling the list registers, the guest's DIR on SPI 40
 * lets a waiting SGI 6 in at once, and the vtimer pended by hand through
 * GICR_ISPENDR0 arrives, also while it is Active, and GICR_ICPENDR0
 * takes it back, also once EL2 has listed it from the timer's line. Last,
 * ICC_SGI0R_EL1 and ICC_ASGI1R_EL1 raise Group 0 SGIs only (DS=1): SGI 10,
 * Group 1 here, must come from neither, and from ICC_SGI1R_EL1 once.
 * Then an SGI and SPI 40 pended while Group 0, and an SGI pended while the
 * distributor is off, each arrive straight from the write that makes them
 * deliverable (IGROUPR0, IGROUPR1, GICD_CTLR). And the reverse: listed
 * with IRQs masked, SPI 40 disabled by GICD_ICENABLER1 or moved to Group 0,
 * an SGI disabled by GICR_ICENABLER0 or moved to Group 0, one with
 * GICD_CTLR off: each is not taken once IRQs open, still reads pending,
 * and arrives once re-enabled. Last, the vtimer PPI disabled by
 * GICR_ICENABLER0 does not arrive when the timer fires, and does once
 * GICR_ISENABLER0 enables it again (the line is still high). And a handler
 * that ends the vtimer by GICR_ICACTIVER0 instead of DIR, as a crash kernel
 * does: the timer must fire again. Last, the timer firing while the guest's
 * Group 1 is off (group_off_cases).
 * Then HVC HC_GUEST_DONE.
 *
 * Before the priority steps, SPI 40 routed to this vCPU: made pending by
 * GICD_ISPENDR while disabled and cancelled by GICD_ICPENDR, it must not
 * arrive once enabled; made pending again, it must.
 *
 * Run: SVM_BIN=build/svm/svm-vtimer.bin make run   (HV_GUEST=svm build)
 */
#include "../svm_lib.h"

#define VTIMER_INTID    27U
#define SGI_INTID       3U
#define SPI_INTID       40U
#define PPI_INTID       23U     /* no source but GICR_ISPENDR0 */
#define GICD            0x08000000UL

static volatile unsigned g_timer, g_sgi, g_spi, g_ppi;
static volatile unsigned g_sgin[16];     /* SGIs but 3: eviction steps */
static volatile unsigned g_spi_active;   /* ISACTIVER1 read in the handler */
static volatile unsigned g_sgi_active;   /* GICR_ISACTIVER0, likewise */
static volatile unsigned int *g_rd_sgi;  /* this vCPU's GICR SGI frame */
static volatile unsigned g_icact;        /* handler: ICACTIVER SPI 40 first */
static volatile unsigned g_act_after;    /* ISACTIVER1 read right after it */
static volatile unsigned long g_rpr;
static volatile unsigned long g_rpr_spi; /* ICC_RPR_EL1 in SPI 40's handler */
static volatile unsigned g_repend;       /* handler: pend the vtimer again (1),
                                            also take it back (2) */
static volatile unsigned g_repend_rd;    /* ISPENDR0 bit 27 read: after the
                                            pend (bit 0), after the unpend (bit 1) */
static volatile unsigned g_vt_icact;     /* handler: ICACTIVER0 ends the vtimer, no DIR */
static volatile unsigned g_periodic;     /* handler: arm the vtimer again, 1 ms */
static volatile unsigned g_grp_off;      /* handler: Group 1 off before the EOIR */

static void arm_1ms(void)
{
    unsigned long freq;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 1000UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
}

static void group1(unsigned long on)
{
    __asm__ volatile("msr ICC_IGRPEN1_EL1, %0\n\tisb" :: "r"(on));
}

void svm_irq_handler(void)
{
    unsigned long iar;
    unsigned long intid;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    intid = iar & 0xFFFFFFUL;
    if (intid == VTIMER_INTID && g_timer == 0U)
        __asm__ volatile("mrs %0, ICC_RPR_EL1" : "=r"(g_rpr));

    if (intid == VTIMER_INTID) {
        if (g_timer == 0U)
            svm_puts("[svm] virtual timer IRQ received (INTID=27)\n");
        /* Disarm the timer so the level-sensitive line de-asserts. */
        __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(0UL));
        __asm__ volatile("isb");
        if (g_periodic != 0U)
            arm_1ms();
        if (g_grp_off != 0U) {
            g_grp_off = 0U;
            group1(0UL);
        }
        if (g_repend != 0U) {               /* while it is Active */
            unsigned mode = g_repend;

            g_repend = 0U;
            g_rd_sgi[0x200U / 4U] = 1U << VTIMER_INTID;
            g_repend_rd = (g_rd_sgi[0x200U / 4U] >> VTIMER_INTID) & 1U;
            if (mode == 2U) {
                g_rd_sgi[0x280U / 4U] = 1U << VTIMER_INTID;
                g_repend_rd |= ((g_rd_sgi[0x200U / 4U] >> VTIMER_INTID) & 1U) << 1;
            }
        }
    } else if (intid != SPI_INTID && intid != PPI_INTID && intid >= 16U) {
        svm_puts("[svm] unexpected INTID\n");
    }

    if (intid == SPI_INTID)
        __asm__ volatile("mrs %0, ICC_RPR_EL1" : "=r"(g_rpr_spi));
    if (intid == SPI_INTID)                 /* taken: Active until deactivated */
        g_spi_active = *(volatile unsigned int *)(GICD + 0x304UL) &
                       (1U << (SPI_INTID - 32U));
    if (intid == SPI_INTID && g_icact != 0U) {
        *(volatile unsigned int *)(GICD + 0x384UL) = 1U << (SPI_INTID - 32U);
        g_act_after = *(volatile unsigned int *)(GICD + 0x304UL) &
                      (1U << (SPI_INTID - 32U));
    }
    if (intid == SGI_INTID && g_rd_sgi != 0)
        g_sgi_active = g_rd_sgi[0x300U / 4U] & (1U << SGI_INTID);

    /* Priority-drop then deactivate the virtual INTID. EOImode is independent
     * for the virtual interface; DIR releases the forwarded physical INTID. */
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    if (intid == VTIMER_INTID && g_vt_icact != 0U) {
        g_vt_icact = 0U;
        g_rd_sgi[0x380U / 4U] = 1U << VTIMER_INTID;
    } else {
        __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));
    }
    __asm__ volatile("isb");

    if (intid == VTIMER_INTID)
        g_timer++;
    else if (intid == SGI_INTID)
        g_sgi++;
    else if (intid == SPI_INTID)
        g_spi++;
    else if (intid == PPI_INTID)
        g_ppi++;
    else if (intid < 16U)
        g_sgin[intid]++;
}

static void gicd_w32(unsigned long off, unsigned int v)
{
    *(volatile unsigned int *)(GICD + off) = v;
}

static void arm_timer(unsigned long freq)
{
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(freq / 100UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0"  :: "r"(1UL));   /* ENABLE, unmasked */
    __asm__ volatile("isb");
}

/* ---- the vtimer fires while Group 1 is off --------------------------- */
/* ICC_IGRPEN1_EL1 does not trap, so EL2 never learns when the guest opens
 * its group: the timer must wait in the list register and go on by itself
 * from there. Nothing between the fire and the count writes ISENABLER0,
 * which would hide a timer EL2 left masked. Waits are for an event, with a
 * limit far above what a loaded host needs. */
#define VT_BIT      (1U << VTIMER_INTID)
#define VT_TICKS    20U                 /* wanted within a second: 1 ms period */
#define PSCI_CPU_SUSPEND_64  0xC4000001UL

static unsigned long g_freq;

static unsigned long vct(void)
{
    unsigned long t;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t));
    return t;
}

static unsigned long vt_ctl(void)
{
    unsigned long v;

    __asm__ volatile("isb\n\tmrs %0, CNTV_CTL_EL0" : "=r"(v));
    return v;
}

static void wait_ms(unsigned long ms)
{
    for (unsigned long t0 = vct(); vct() - t0 < ms * g_freq / 1000UL; )
        ;
}

/* GICR_ISPENDR0 shows the vtimer, within a second */
static unsigned int vt_pends(void)
{
    for (unsigned long t0 = vct(); vct() - t0 < g_freq; )
        if ((g_rd_sgi[0x200U / 4U] & VT_BIT) != 0U)
            return 1U;
    return 0U;
}

/* n more vtimer interrupts, within a second */
static unsigned int vt_ticks(unsigned int n)
{
    const unsigned int from = g_timer;

    for (unsigned long t0 = vct(); vct() - t0 < g_freq; )
        if (g_timer - from >= n)
            return 1U;
    return 0U;
}

/* Timer off, PPI 27 enabled, Group 1 on, nothing left over: also after a
 * failed step, so each step fails on its own. */
static void vt_quiet(void)
{
    g_periodic = 0U;
    group1(1UL);
    for (unsigned long t0 = vct(); (vt_ctl() & 1UL) != 0UL && vct() - t0 < g_freq / 10UL; )
        ;                                   /* the last one disarms it */
    __asm__ volatile("msr CNTV_CTL_EL0, xzr\n\tisb");
    g_rd_sgi[0x100U / 4U] = VT_BIT;         /* ISENABLER0 */
    wait_ms(2UL);
}

/* The most loop turns in one of 25 windows of 2 ms: a busy host spoils
 * some windows, an interrupt storm all of them. */
static unsigned long best_loops(void)
{
    unsigned long best = 0UL;

    for (unsigned int w = 0U; w < 25U; w++) {
        unsigned long n = 0UL;

        for (unsigned long t0 = vct(); vct() - t0 < g_freq / 500UL; )
            n++;
        if (n > best)
            best = n;
    }
    return best;
}

static void verdict(unsigned int ok, const char *pass, const char *fail)
{
    svm_puts(ok != 0U ? pass : fail);
}

static void group_off_cases(void)
{
    unsigned int at, held, more, n;
    unsigned long idle, high;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(g_freq));

    /* PPI 27 enabled, the timer fires, Group 1 on: in this order */
    vt_quiet();
    g_rd_sgi[0x180U / 4U] = VT_BIT;         /* ICENABLER0 */
    group1(0UL);
    g_rd_sgi[0x100U / 4U] = VT_BIT;         /* ISENABLER0 */
    at = g_timer;
    g_periodic = 1U;
    arm_1ms();
    held = vt_pends();
    wait_ms(5UL);                           /* room for a wrong delivery */
    held &= vt_pends() & (g_timer == at ? 1U : 0U);
    group1(1UL);
    more = vt_ticks(VT_TICKS);
    verdict(held, "[svm] a vtimer fired with Group 1 off reads pending and is not taken\n",
            "[svm] FAIL: a vtimer fired with Group 1 off does not pend, or is taken\n");
    verdict(more, "[svm] a vtimer fired before Group 1 is on keeps ticking after\n",
            "[svm] FAIL: the vtimer stops: it fired before Group 1 was on\n");

    /* Group 1 turned off by the timer's handler, the timer armed again */
    vt_quiet();
    g_periodic = 1U;
    arm_1ms();
    held = vt_ticks(3U);
    g_grp_off = 1U;
    for (unsigned long t0 = vct(); g_grp_off != 0U && vct() - t0 < g_freq; )
        ;
    at = g_timer;
    held &= (g_grp_off == 0U ? 1U : 0U) & vt_pends();
    wait_ms(5UL);
    held &= g_timer == at ? 1U : 0U;
    group1(1UL);
    more = vt_ticks(VT_TICKS);
    verdict(held & more,
            "[svm] a vtimer whose handler turned Group 1 off keeps ticking once it is on\n",
            "[svm] FAIL: the vtimer stops: its handler turned Group 1 off for a while\n");

    /* ICPENDR0 while the line is high: a level PPI pends again */
    vt_quiet();
    group1(0UL);
    g_periodic = 1U;
    arm_1ms();
    held = vt_pends();
    g_rd_sgi[0x280U / 4U] = VT_BIT;         /* ICPENDR0 */
    wait_ms(1UL);
    held &= vt_pends() & ((vt_ctl() & 4UL) != 0UL ? 1U : 0U);
    group1(1UL);
    more = vt_ticks(VT_TICKS);
    verdict(held, "[svm] GICR_ICPENDR0 with Group 1 off: a vtimer line still high pends again\n",
            "[svm] FAIL: GICR_ICPENDR0 with Group 1 off loses a vtimer line still high\n");
    verdict(more, "[svm] a vtimer unpended with Group 1 off keeps ticking once it is on\n",
            "[svm] FAIL: the vtimer stops: it was unpended with Group 1 off\n");

    /* the line high and not taken: no storm at EL2, CPU_SUSPEND returns */
    vt_quiet();
    idle = best_loops();
    group1(0UL);
    arm_1ms();
    held = vt_pends();
    high = best_loops();
    verdict(held & (high >= idle / 4UL ? 1U : 0U),
            "[svm] a vtimer held by Group 1 leaves the guest its CPU time\n",
            "[svm] FAIL: a vtimer held by Group 1 takes the guest's CPU time\n");
    for (n = 0U; n < 100U; n++)
        (void)svm_hvc4(PSCI_CPU_SUSPEND_64, 0UL, 0UL, 0UL);
    verdict(vt_pends(), "[svm] CPU_SUSPEND returns with a vtimer held by Group 1\n",
            "[svm] FAIL: CPU_SUSPEND lost a vtimer held by Group 1\n");

    /* asleep first, then it fires (20 ms) */
    vt_quiet();
    group1(0UL);
    __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(g_freq / 50UL));
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(1UL));
    n = 0U;
    do {
        (void)svm_hvc4(PSCI_CPU_SUSPEND_64, 0UL, 0UL, 0UL);
        n++;
    } while ((vt_ctl() & 4UL) == 0UL);
    verdict((n < 100U ? 1U : 0U) & vt_pends(),
            "[svm] a vtimer firing with Group 1 off ends a CPU_SUSPEND\n",
            "[svm] FAIL: CPU_SUSPEND does not sleep until a vtimer with Group 1 off\n");
    vt_quiet();
}

void SVM_ENTRY _start(void)
{
    unsigned long freq;

    svm_puts("[svm] EL1 init\n");

    svm_gic_el1_init_timer_off();
    svm_puts("[svm] GIC EL1 configured\n");

    unsigned long rpr, ctlr0;
    __asm__ volatile("mrs %0, ICC_RPR_EL1" : "=r"(rpr));
    __asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr0));
    if (rpr != 0xFFUL)
        svm_puts("[svm] RPR not idle\n");
    /* PRIbits[10:8] = implemented bits - 1; this vGIC needs at least 5. */
    if (((ctlr0 >> 8) & 7UL) >= 4UL)
        svm_puts("[svm] CTLR reports the priority bits\n");
    /* GICD_CTLR: ARE and DS read as one, and a write of DS=0 keeps it. */
    unsigned int dctlr = *(volatile unsigned int *)GICD;
    *(volatile unsigned int *)GICD = dctlr & ~0x40U;
    if ((dctlr & 0x50U) == 0x50U && (*(volatile unsigned int *)GICD & 0x50U) == 0x50U)
        svm_puts("[svm] GICD_CTLR: ARE and DS read as one\n");

    /* Arm the EL1 virtual timer to fire in ~1/100 s. */
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(freq));
    arm_timer(freq);
    svm_puts("[svm] virtual timer armed\n");

    /* Unmask PSTATE.I so the forwarded virtual IRQ is taken. */
    __asm__ volatile("msr daifclr, #2");

    /* PPI 27 resets disabled (GICR_ISENABLER0 reads 0): the firing timer
     * is held, still high, until the guest enables it -- as a GIC does. */
    {
        unsigned long aff0, t0, t;
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(aff0));
        volatile unsigned int *rd0 = (volatile unsigned int *)
            (0x080A0000UL + (aff0 & 0xFFUL) * 0x20000UL + 0x10000UL);

        __asm__ volatile("isb; mrs %0, CNTVCT_EL0" : "=r"(t0));
        do                                  /* three timer periods */
            __asm__ volatile("isb; mrs %0, CNTVCT_EL0" : "=r"(t));
        while (t - t0 < 3UL * (freq / 100UL));
        if (g_timer == 0U && (rd0[0x100U / 4U] & (1U << VTIMER_INTID)) == 0U)
            svm_puts("[svm] vtimer held while PPI 27 is disabled from reset\n");
        rd0[0x100U / 4U] = 1U << VTIMER_INTID;              /* ISENABLER0 */
    }

    while (g_timer == 0U)
        __asm__ volatile("wfi");
    if (g_rpr == 0xA0UL)
        svm_puts("[svm] RPR: 0xA0 in the handler\n");

    unsigned long ctlr, aff;
    __asm__ volatile("msr ICC_CTLR_EL1, %0\n\tisb" :: "r"(2UL));  /* EOImode */
    __asm__ volatile("mrs %0, ICC_CTLR_EL1" : "=r"(ctlr));
    if ((ctlr & 2UL) == 0UL)
        svm_puts("[svm] EOImode did not stick\n");
    for (unsigned k = 2U; k <= 4U; k++) {
        arm_timer(freq);
        while (g_timer < k)
            __asm__ volatile("wfi");
    }
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(aff));
    for (unsigned k = 1U; k <= 3U; k++) {
        __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb"
                         :: "r"(((unsigned long)SGI_INTID << 24) |
                                (1UL << (aff & 0xFUL))));
        while (g_sgi < k)
            __asm__ volatile("wfi");
    }
    svm_puts("[svm] EOImode=1: 3 timer and 3 SGI IRQs, each deactivated by DIR\n");

    unsigned int bit = 1U << (SPI_INTID - 32U), seen;
    *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * SPI_INTID) =
        aff & 0xFFUL;                       /* IROUTER: this vCPU */
    gicd_w32(0x084UL, bit);                 /* IGROUPR1: Group 1 */
    gicd_w32(0x204UL, bit);                 /* ISPENDR1, still disabled */
    unsigned int held = *(volatile unsigned int *)(GICD + 0x204UL) & bit;
    gicd_w32(0x284UL, bit);                 /* ICPENDR1 cancels it */
    unsigned int dropped = *(volatile unsigned int *)(GICD + 0x204UL) & bit;
    gicd_w32(0x104UL, bit);                 /* ISENABLER1 */
    (void)*(volatile unsigned int *)(GICD + 0x104UL);  /* one more trap */
    seen = g_spi;
    gicd_w32(0x204UL, bit);                 /* ISPENDR1, enabled */
    while (g_spi == seen)
        __asm__ volatile("wfi");
    if (seen == 0U && g_spi == 1U)
        svm_puts("[svm] GICD_ISPENDR delivers SPI 40, ICPENDR cancels it\n");
    /* The reads follow the state: pending while it waits, not after the
     * cancel; Active in the handler; neither once deactivated. */
    if (held != 0U && dropped == 0U && g_spi_active != 0U &&
        (*(volatile unsigned int *)(GICD + 0x204UL) & bit) == 0U &&
        (*(volatile unsigned int *)(GICD + 0x304UL) & bit) == 0U)
        svm_puts("[svm] GICD_ISPENDR/ISACTIVER read SPI 40's live state\n");

    /* The same for SGI 3 at this vCPU's redistributor: GICR_ISPENDR0 pends
     * it while disabled, ICPENDR0 cancels it, ISPENDR0 then ISENABLER0
     * delivers it once, Active in the handler, neither afterwards. */
    volatile unsigned int *rd = (volatile unsigned int *)
        (0x080A0000UL + (aff & 0xFFUL) * 0x20000UL + 0x10000UL);
    unsigned int sbit = 1U << SGI_INTID;

    g_rd_sgi = rd;
    rd[0x180U / 4U] = sbit;                 /* ICENABLER0 */
    rd[0x200U / 4U] = sbit;                 /* ISPENDR0, disabled */
    held = rd[0x200U / 4U] & sbit;
    rd[0x280U / 4U] = sbit;                 /* ICPENDR0 cancels it */
    dropped = rd[0x200U / 4U] & sbit;
    seen = g_sgi;
    rd[0x200U / 4U] = sbit;                 /* ISPENDR0 again */
    rd[0x100U / 4U] = sbit;                 /* ISENABLER0 delivers it */
    for (unsigned long spins = 200000000UL; g_sgi == seen && --spins; )
        ;                                   /* bounded: a lost SGI fails, not hangs */
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong second one */
    if (held != 0U && dropped == 0U && g_sgi == seen + 1U && g_sgi_active != 0U &&
        (rd[0x200U / 4U] & sbit) == 0U && (rd[0x300U / 4U] & sbit) == 0U)
        svm_puts("[svm] GICR_ISPENDR0/ISACTIVER0 pend and read SGI 3's live state\n");

    /* IRQs masked, both enabled: ISPENDR puts each in a list register,
     * where ICPENDR must still reach it -- neither is taken on unmask. */
    unsigned int sspi = g_spi, ssgi = g_sgi, inlr, gone;
    __asm__ volatile("msr daifset, #2\n\tisb");
    gicd_w32(0x204UL, bit);
    rd[0x200U / 4U] = sbit;
    inlr = (*(volatile unsigned int *)(GICD + 0x204UL) & bit) != 0U &&
           (rd[0x200U / 4U] & sbit) != 0U;
    gicd_w32(0x284UL, bit);
    rd[0x280U / 4U] = sbit;
    gone = (*(volatile unsigned int *)(GICD + 0x204UL) & bit) == 0U &&
           (rd[0x200U / 4U] & sbit) == 0U;
    __asm__ volatile("msr daifclr, #2\n\tisb");
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong delivery */
    if (inlr && gone && g_spi == sspi && g_sgi == ssgi)
        svm_puts("[svm] ICPENDR clears SPI 40 and SGI 3 from the list registers\n");

    /* ICACTIVER in the handler deactivates the listed copy. */
    g_icact = 1U;
    gicd_w32(0x204UL, bit);
    for (unsigned long spins = 200000000UL; g_spi == sspi && --spins; )
        ;
    g_icact = 0U;
    if (g_spi == sspi + 1U && g_act_after == 0U &&
        (*(volatile unsigned int *)(GICD + 0x304UL) & bit) == 0U)
        svm_puts("[svm] ICACTIVER deactivates SPI 40 in its handler\n");

    /* ISACTIVER: SPI 40 made Active by hand reads Active, and a pend
     * waits behind it until ICACTIVER, then is taken once. */
    sspi = g_spi;
    gicd_w32(0x304UL, bit);
    unsigned int act = *(volatile unsigned int *)(GICD + 0x304UL) & bit;
    gicd_w32(0x204UL, bit);
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong delivery */
    unsigned int waited = g_spi == sspi;
    gicd_w32(0x384UL, bit);
    for (unsigned long spins = 200000000UL; g_spi == sspi && --spins; )
        ;
    if (act != 0U && waited && g_spi == sspi + 1U &&
        (*(volatile unsigned int *)(GICD + 0x304UL) & bit) == 0U)
        svm_puts("[svm] ISACTIVER holds SPI 40 until ICACTIVER\n");

    /* PPI 23 pended by hand: held while disabled, taken once enabled. */
    unsigned int pbit = 1U << PPI_INTID;
    rd[0x080U / 4U] |= pbit;                /* IGROUPR0: Group 1 */
    rd[0x200U / 4U] = pbit;                 /* ISPENDR0, disabled */
    held = rd[0x200U / 4U] & pbit;
    rd[0x100U / 4U] = pbit;                 /* ISENABLER0 delivers it */
    for (unsigned long spins = 200000000UL; g_ppi == 0U && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    if (held != 0U && g_ppi == 1U && (rd[0x200U / 4U] & pbit) == 0U)
        svm_puts("[svm] GICR_ISPENDR0 pends PPI 23, taken once enabled\n");

    /* Priorities by byte: SPI 40 at 0x80, SGI 3 at 0xC0. Under PMR 0xA0
     * only SPI 40 is taken, at its own running priority; SGI 3 waits for
     * the mask to open. */
    volatile unsigned char *dprio = (volatile unsigned char *)(GICD + 0x400UL);
    volatile unsigned char *rprio = (volatile unsigned char *)rd + 0x400UL;
    dprio[SPI_INTID] = 0x80U;
    rprio[SGI_INTID] = 0xC0U;
    unsigned int bytes = dprio[SPI_INTID] == 0x80U && rprio[SGI_INTID] == 0xC0U &&
                         ((rd[0x400U / 4U] >> 24) & 0xFFU) == 0xC0U &&
                         ((rd[0x400U / 4U] >> 16) & 0xFFU) == 0xA0U;   /* SGI 2: reset */
    sspi = g_spi;
    ssgi = g_sgi;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xA0UL));
    rd[0x200U / 4U] = sbit;
    gicd_w32(0x204UL, bit);
    for (unsigned long spins = 200000000UL; g_spi == sspi && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong SGI */
    unsigned int masked = g_sgi == ssgi;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (unsigned long spins = 200000000UL; g_sgi == ssgi && --spins; )
        ;
    if (bytes && g_spi == sspi + 1U && g_rpr_spi == 0x80UL && masked && g_sgi == ssgi + 1U)
        svm_puts("[svm] IPRIORITYR: SPI 40 at 0x80 taken under PMR 0xA0, SGI 3 at 0xC0 waits\n");

    /* Under PMR 0x90, SGIs 4..6 at 0xA0 fill the three list registers
     * and wait; SGI 7 at 0x80 must still get in -- one of them makes room
     * -- and the three follow once the mask opens. */
    rprio[7] = 0x80U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0x90UL));
    for (unsigned long s = 4UL; s <= 7UL; s++)
        __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb"
                         :: "r"((s << 24) | (1UL << (aff & 0xFUL))));
    for (unsigned long spins = 200000000UL; g_sgin[7] == 0U && --spins; )
        ;
    unsigned int hi = g_sgin[7], low = g_sgin[4] + g_sgin[5] + g_sgin[6];
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (unsigned long spins = 200000000UL;
         g_sgin[4] + g_sgin[5] + g_sgin[6] < 3U && --spins; )
        ;
    if (hi == 1U && g_sgin[7] == 1U && low == 0U &&
        g_sgin[4] == 1U && g_sgin[5] == 1U && g_sgin[6] == 1U)
        svm_puts("[svm] SGI 7 at 0x80 evicts a pending 0xA0 from full LRs under PMR 0x90\n");

    /* Eleven SGIs at 0xA0 under PMR 0x90: three listed, eight queued --
     * as many as one flush takes. SPI 40 at 0x80 pended after them must
     * still be taken over them, and get in before the mask opens. */
    static const unsigned char many[11] = { 0, 1, 2, 8, 9, 10, 11, 12, 13, 14, 15 };
    unsigned int sbefore = g_spi, got = 0U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0x90UL));
    for (unsigned k = 0U; k < 11U; k++)
        __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb"
                         :: "r"(((unsigned long)many[k] << 24) | (1UL << (aff & 0xFUL))));
    gicd_w32(0x204UL, bit);                 /* ISPENDR1: SPI 40 */
    for (unsigned long spins = 200000000UL; g_spi == sbefore && --spins; )
        ;
    unsigned int spi_in = g_spi == sbefore + 1U;
    for (unsigned k = 0U; k < 11U; k++)
        got += g_sgin[many[k]];
    unsigned int quiet = got == 0U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (unsigned long spins = 200000000UL; got < 11U && --spins; ) {
        got = 0U;
        for (unsigned k = 0U; k < 11U; k++)
            got += g_sgin[many[k]];
    }
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a late duplicate */
    unsigned int each = 1U;
    for (unsigned k = 0U; k < 11U; k++)
        each = each && g_sgin[many[k]] == 1U;
    if (spi_in && quiet && each)
        svm_puts("[svm] SPI 40 at 0x80 taken over eight queued 0xA0 SGIs under PMR 0x90\n");

    /* SGI 9 at 0xA0 listed and masked by PMR 0x90; raised to 0x80 by a
     * byte write, it must be taken before the mask opens. */
    unsigned int s9 = g_sgin[9];
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0x90UL));
    __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"((9UL << 24) | (1UL << (aff & 0xFUL))));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    unsigned int held9 = g_sgin[9] == s9;
    rprio[9] = 0x80U;
    for (unsigned long spins = 200000000UL; g_sgin[9] == s9 && --spins; )
        ;
    unsigned int raised = g_sgin[9] == s9 + 1U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    if (held9 && raised && g_sgin[9] == s9 + 1U)
        svm_puts("[svm] SGI 9 listed at 0xA0, raised to 0x80, taken under PMR 0x90\n");

    /* The distributor's path: SPI 40 at 0xA0 listed and masked by PMR
     * 0x90; raised to 0x80 by a GICD byte write, it must be taken before
     * the mask opens. */
    unsigned int s40 = g_spi;
    dprio[SPI_INTID] = 0xA0U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0x90UL));
    gicd_w32(0x204UL, bit);                 /* ISPENDR1: SPI 40 */
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    unsigned int held40 = g_spi == s40;
    dprio[SPI_INTID] = 0x80U;
    for (unsigned long spins = 200000000UL; g_spi == s40 && --spins; )
        ;
    unsigned int raised40 = g_spi == s40 + 1U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    if (held40 && raised40 && g_spi == s40 + 1U)
        svm_puts("[svm] SPI 40 listed at 0xA0, raised to 0x80, taken under PMR 0x90\n");

    /* Lowering: SGI 10 listed at 0x80 while PSTATE.I holds it off, then
     * lowered to 0xA0. Under PMR 0x90 it must now stay out when PSTATE.I
     * clears, and come in once the mask opens. */
    unsigned int s10 = g_sgin[10];
    rprio[10] = 0x80U;
    __asm__ volatile("msr daifset, #2\n\tisb");
    __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"((10UL << 24) | (1UL << (aff & 0xFUL))));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    rprio[10] = 0xA0U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0x90UL));
    __asm__ volatile("msr daifclr, #2\n\tisb");
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    unsigned int held10 = g_sgin[10] == s10;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (unsigned long spins = 200000000UL; g_sgin[10] == s10 && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    if (held10 && g_sgin[10] == s10 + 1U)
        svm_puts("[svm] SGI 10 listed at 0x80, lowered to 0xA0, held by PMR 0x90\n");

    /* The vtimer in LR0: fired at 0xA0 under PMR 0x90, it waits; raised
     * to 0x80 by a GICR byte write, it must be taken before the mask opens. */
    unsigned int t0 = g_timer;
    unsigned long tctl;
    rprio[VTIMER_INTID] = 0xA0U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0x90UL));
    arm_timer(freq);
    do                                      /* ISTATUS: the line is up */
        __asm__ volatile("isb\n\tmrs %0, CNTV_CTL_EL0" : "=r"(tctl));
    while ((tctl & 4UL) == 0UL);
    unsigned int tbit = 1U << VTIMER_INTID, listed = 0U;
    for (unsigned long spins = 200000000UL; listed == 0U && --spins; )
        listed = rd[0x200U / 4U] & tbit;    /* EL2 has listed it in LR0 */
    unsigned int heldt = listed != 0U && g_timer == t0;
    rprio[VTIMER_INTID] = 0x80U;
    for (unsigned long spins = 200000000UL; g_timer == t0 && --spins; )
        ;
    unsigned int raisedt = g_timer == t0 + 1U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (unsigned long spins = 200000000UL; g_timer == t0 && --spins; )
        ;                                   /* a failed run still drains it */
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a late duplicate */
    if (heldt && raisedt && g_timer == t0 + 1U)
        svm_puts("[svm] vtimer listed at 0xA0, raised to 0x80, taken under PMR 0x90\n");

    /* SPI 40, SGI 4 and SGI 5 made Active by hand fill the three list
     * registers; SGI 6 at 0x80 cannot evict an Active one and waits. The
     * guest's own DIR (EOImode=1) on SPI 40 frees a slot, and SGI 6 must
     * be listed there at once, not at some later exit. */
    unsigned int s6 = g_sgin[6], at_once = 0U;
    rprio[6] = 0x80U;
    gicd_w32(0x304UL, bit);                 /* ISACTIVER1: SPI 40 */
    rd[0x300U / 4U] = (1U << 4) | (1U << 5);    /* ISACTIVER0: SGI 4, 5 */
    __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"((6UL << 24) | (1UL << (aff & 0xFUL))));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong delivery */
    unsigned int queued = g_sgin[6] == s6;
    __asm__ volatile("msr ICC_DIR_EL1, %0\n\tisb" :: "r"((unsigned long)SPI_INTID));
    for (volatile unsigned long i = 0; i < 1000UL && at_once == 0U; i++)
        at_once = g_sgin[6] != s6;          /* well inside a 10 ms tick */
    __asm__ volatile("msr ICC_DIR_EL1, %0\n\tisb" :: "r"(4UL));
    __asm__ volatile("msr ICC_DIR_EL1, %0\n\tisb" :: "r"(5UL));
    for (unsigned long spins = 200000000UL; g_sgin[6] == s6 && --spins; )
        ;                                   /* a failed run still drains it */
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a late duplicate */
    if (queued && at_once && g_sgin[6] == s6 + 1U &&
        (*(volatile unsigned int *)(GICD + 0x304UL) & bit) == 0U &&
        (rd[0x300U / 4U] & ((1U << 4) | (1U << 5))) == 0U)
        svm_puts("[svm] DIR on an Active SPI 40 frees the slot SGI 6 was waiting for\n");

    /* The vtimer pended by hand through GICR_ISPENDR0: with LR0 free it
     * is taken once; pended again in its own handler, while its list
     * register is Active, it comes back once after the deactivate. */
    unsigned int tp = g_timer, tbit2 = 1U << VTIMER_INTID;
    rd[0x200U / 4U] = tbit2;
    for (unsigned long spins = 200000000UL; g_timer == tp && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a late duplicate */
    if (g_timer == tp + 1U)
        svm_puts("[svm] GICR_ISPENDR0 pends the vtimer PPI, taken once\n");
    tp = g_timer;
    g_repend = 1U;
    arm_timer(freq);
    for (unsigned long spins = 200000000UL; g_timer < tp + 2U && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    if (g_timer == tp + 2U && g_repend == 0U && g_repend_rd == 1U)
        svm_puts("[svm] vtimer pended again while Active, taken after its deactivate\n");
    /* The same, taken back through GICR_ICPENDR0 before the deactivate:
     * it reads pending, then not, and does not come again. */
    tp = g_timer;
    g_repend_rd = 0U;
    g_repend = 2U;
    arm_timer(freq);
    for (unsigned long spins = 200000000UL; g_timer == tp && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong second one */
    if (g_timer == tp + 1U && g_repend == 0U && g_repend_rd == 1U)
        svm_puts("[svm] vtimer pended while Active reads pending, and GICR_ICPENDR0 takes it back\n");
    /* Pended by hand with IRQs masked, then cleared by GICR_ICPENDR0: it
     * must not arrive once they are unmasked. */
    tp = g_timer;
    __asm__ volatile("msr daifset, #2\n\tisb");
    rd[0x200U / 4U] = tbit2;
    unsigned int tpend = rd[0x200U / 4U] & tbit2;
    rd[0x280U / 4U] = tbit2;
    unsigned int tgone = (rd[0x200U / 4U] & tbit2) == 0U;
    __asm__ volatile("msr daifclr, #2\n\tisb");
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong delivery */
    if (tpend != 0U && tgone && g_timer == tp)
        svm_puts("[svm] GICR_ICPENDR0 clears a hand-pended vtimer\n");
    /* Fired, listed by EL2 and held by PMR, then disarmed and unpended: it
     * must not arrive, and the timer must still fire once after that. */
    tp = g_timer;
    rprio[VTIMER_INTID] = 0xA0U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0x90UL));
    arm_timer(freq);
    unsigned int tlisted = 0U;
    for (unsigned long spins = 200000000UL; tlisted == 0U && --spins; )
        tlisted = rd[0x200U / 4U] & tbit2;  /* EL2 has listed it in LR0 */
    __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(0UL));
    rd[0x280U / 4U] = tbit2;
    unsigned int tdrop = (rd[0x200U / 4U] & tbit2) == 0U;
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(0xFFUL));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong delivery */
    unsigned int tnone = g_timer == tp;
    arm_timer(freq);
    for (unsigned long spins = 200000000UL; g_timer == tp && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a late duplicate */
    if (tlisted != 0U && tdrop && tnone && g_timer == tp + 1U)
        svm_puts("[svm] GICR_ICPENDR0 clears a listed vtimer, which fires again after\n");

    unsigned int g0before = g_sgin[10];
    const unsigned long sgi10 = (10UL << 24) | (1UL << (aff & 0xFUL));
    __asm__ volatile("msr S3_0_C12_C11_7, %0\n\tisb" :: "r"(sgi10));   /* ICC_SGI0R_EL1 */
    __asm__ volatile("msr S3_0_C12_C11_6, %0\n\tisb" :: "r"(sgi10));   /* ICC_ASGI1R_EL1 */
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong delivery */
    unsigned int g0none = g_sgin[10] == g0before;
    __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"(sgi10));
    for (unsigned long spins = 200000000UL; g_sgin[10] == g0before && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    if (g0none && g_sgin[10] == g0before + 1U)
        svm_puts("[svm] ICC_SGI0R/ASGI1R raise no Group 1 SGI, ICC_SGI1R does\n");

    /* the write that makes a pending interrupt deliverable delivers it:
     * nothing else exits to EL2 within the short window after it. */
    volatile unsigned int *const gctlr = (volatile unsigned int *)GICD;
    volatile unsigned int *const dgrp1 = (volatile unsigned int *)(GICD + 0x084UL);
    const unsigned long me = 1UL << (aff & 0xFUL);
    unsigned int g11 = g_sgin[11], g12 = g_sgin[12], gspi = g_spi, ok = 1U;

    rd[0x080U / 4U] &= ~(1U << 11);         /* IGROUPR0: SGI 11 to Group 0 */
    __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"((11UL << 24) | me));
    *dgrp1 &= ~bit;                         /* IGROUPR1: SPI 40 to Group 0 */
    gicd_w32(0x204UL, bit);                 /* ISPENDR1 */
    const unsigned int gsave = *gctlr;
    *gctlr = 0U;                            /* distributor off */
    __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"((12UL << 24) | me));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;
    ok &= g_sgin[11] == g11 && g_sgin[12] == g12 && g_spi == gspi;
    *gctlr = gsave;
    for (volatile unsigned int i = 0; i < 1000U; i++)
        ;
    ok &= g_sgin[12] == g12 + 1U && g_sgin[11] == g11 && g_spi == gspi;
    rd[0x080U / 4U] |= 1U << 11;
    for (volatile unsigned int i = 0; i < 1000U; i++)
        ;
    ok &= g_sgin[11] == g11 + 1U && g_spi == gspi;
    *dgrp1 |= bit;
    for (volatile unsigned int i = 0; i < 1000U; i++)
        ;
    ok &= g_spi == gspi + 1U;
    if (ok)
        svm_puts("[svm] IGROUPR0, IGROUPR1 and GICD_CTLR writes deliver what they enable\n");

    /* each round: pended with IRQs masked (the pend's own flush lists it),
     * made undeliverable by one write, IRQs opened: a GIC retracts it, so
     * it is not taken but still reads pending; re-enabled, it comes once.
     * Nothing but that write may flush between, so each round tests it. */
    unsigned int rok = 1U;
    for (unsigned int k = 0U; k < 5U; k++) {
        const unsigned int sgi = 11U + k;   /* rounds 1..4: SGIs 12..15 */
        const unsigned int before = k == 0U || k == 4U ? g_spi : g_sgin[sgi];

        __asm__ volatile("msr daifset, #2\n\tisb");
        if (k == 0U || k == 4U)
            gicd_w32(0x204UL, bit);         /* ISPENDR1: SPI 40 */
        else
            __asm__ volatile("msr ICC_SGI1R_EL1, %0\n\tisb" :: "r"(((unsigned long)sgi << 24) | me));
        if (k == 0U)
            gicd_w32(0x184UL, bit);         /* GICD_ICENABLER1 */
        else if (k == 1U)
            rd[0x180U / 4U] = 1U << sgi;    /* GICR_ICENABLER0 */
        else if (k == 2U)
            rd[0x080U / 4U] &= ~(1U << sgi); /* GICR_IGROUPR0: Group 0 */
        else if (k == 3U)
            *gctlr = 0U;                    /* distributor off */
        else
            *dgrp1 &= ~bit;                 /* GICD_IGROUPR1: Group 0 */
        __asm__ volatile("msr daifclr, #2\n\tisb");
        for (volatile unsigned long i = 0; i < 2000000UL; i++)
            ;
        unsigned int now = k == 0U || k == 4U ? g_spi : g_sgin[sgi];
        unsigned int pend = k == 0U || k == 4U
            ? *(volatile unsigned int *)(GICD + 0x204UL) & bit
            : rd[0x200U / 4U] & (1U << sgi);
        rok &= now == before && pend != 0U;
        if (k == 0U)
            gicd_w32(0x104UL, bit);         /* GICD_ISENABLER1 */
        else if (k == 1U)
            rd[0x100U / 4U] = 1U << sgi;
        else if (k == 2U)
            rd[0x080U / 4U] |= 1U << sgi;
        else if (k == 3U)
            *gctlr = gsave;
        else
            *dgrp1 |= bit;
        for (unsigned long spins = 200000000UL; --spins; ) {
            now = k == 0U || k == 4U ? g_spi : g_sgin[sgi];
            if (now != before)
                break;
        }
        for (volatile unsigned long i = 0; i < 2000000UL; i++)
            ;                               /* room for a duplicate */
        now = k == 0U || k == 4U ? g_spi : g_sgin[sgi];
        rok &= now == before + 1U;
    }
    if (rok)
        svm_puts("[svm] a listed IRQ made undeliverable is retracted, kept pending, and comes once re-enabled\n");

    unsigned int vt = g_timer, vtok = 1U;
    unsigned long cntv;
    rd[0x180U / 4U] = 1U << VTIMER_INTID;   /* GICR_ICENABLER0: PPI 27 off */
    arm_timer(freq);
    cntv = 0UL;
    for (unsigned long spins = 200000000UL;  /* ISTATUS: the timer fired */
         (cntv & 4UL) == 0UL && g_timer == vt && --spins; )
        __asm__ volatile("mrs %0, CNTV_CTL_EL0" : "=r"(cntv));
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a wrong delivery */
    vtok &= (cntv & 4UL) != 0UL && g_timer == vt;
    rd[0x100U / 4U] = 1U << VTIMER_INTID;   /* GICR_ISENABLER0: on again */
    for (unsigned long spins = 200000000UL; g_timer == vt && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a duplicate */
    vtok &= g_timer == vt + 1U;
    if (vtok)
        svm_puts("[svm] a disabled vtimer PPI is held while the timer fires, and comes once enabled\n");

    /* EOImode=1, so nothing but the handler's GICR_ICACTIVER0 deactivates
     * the first one: left Active, it holds back the second. */
    vt = g_timer;
    g_vt_icact = 1U;
    arm_timer(freq);
    for (unsigned long spins = 200000000UL; g_timer == vt && --spins; )
        ;
    unsigned int icact = g_timer == vt + 1U && g_vt_icact == 0U;
    arm_timer(freq);
    for (unsigned long spins = 200000000UL; g_timer < vt + 2U && --spins; )
        ;
    for (volatile unsigned long i = 0; i < 2000000UL; i++)
        ;                                   /* room for a duplicate */
    if (icact && g_timer == vt + 2U)
        svm_puts("[svm] a vtimer ended by GICR_ICACTIVER0 without a DIR fires again\n");
    else                                    /* deactivated for what follows */
        __asm__ volatile("msr ICC_DIR_EL1, %0\n\tisb" :: "r"((unsigned long)VTIMER_INTID));

    group_off_cases();

    svm_puts("[svm] signalling HVC done\n");
    svm_done(0);
}
