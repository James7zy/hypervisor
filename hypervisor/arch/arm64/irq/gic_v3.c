/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Physical GICv3 driver (QEMU virt, single CPU).
 *
 * The hypervisor owns the physical GIC; the guest sees only the virtual CPU
 * interface (ICC_* redirected to ICV_* by the hardware). M2.5 enables just
 * enough of the distributor/redistributor to deliver the virtual-timer PPI
 * (INTID 27) to EL2, then hardware-forwards it (see vgic_inject_hw / ADR-0001).
 */
#include <types.h>
#include <board.h>
#include <printk.h>
#include <arch/sysreg.h>
#include <gic_v3.h>
#include <cpu.h>

static inline void mmio_write32(unsigned long addr, u32 val)
{
    *(volatile u32 *)addr = val;
}

static inline u32 mmio_read32(unsigned long addr)
{
    return *(volatile u32 *)addr;
}

static inline void mmio_write8(unsigned long addr, u8 val)
{
    *(volatile u8 *)addr = val;
}

static inline void mmio_write64(unsigned long addr, u64 val)
{
    *(volatile u64 *)addr = val;
}

/* Wait until `bit` of a GIC register reads 0: microseconds on a working GIC.
 * After GIC_WAIT_S seconds the GIC is dead: this pCPU halts and keeps its
 * locks (as its_send), since a caller that went on could hand over a line
 * that is still enabled. */
#define GIC_WAIT_S 10U
static void wait_clear(unsigned long reg, u32 bit, const char *what)
{
    const u64 hz = cpu_arch_timer_freq();
    const u64 end = cpu_arch_now() + GIC_WAIT_S * (hz != 0U ? hz : 1000000000U); /* 0: not set by firmware */
    u64 now;
    u32 v;

    do {
        now = cpu_arch_now();   /* first: after a stall the register gets one more look */
        v = mmio_read32(reg);
        if ((v & bit) == 0U)
            return;
    } while (now < end);
    printk("[hv] BUG: GIC: %s stuck (0x%lx reads 0x%x), halting\n", what, reg, (unsigned)v);
    cpu_arch_halt();
}

void gic_rdist_wake(u32 cpu)
{
    const unsigned long waker = BOARD_GIC_RDIST_BASE + (unsigned long)cpu * 0x20000UL + GICR_WAKER;

    mmio_write32(waker, mmio_read32(waker) & ~GICR_WAKER_PROC_SLEEP);
    wait_clear(waker, GICR_WAKER_CHILD_ASLEEP, "GICR_WAKER.ChildrenAsleep");
}

/* Two assumptions real hardware can break: the GICR at index `cpu` is that
 * PE's (redistributors in core order), and the kick SGI is ours -- with
 * GICD_CTLR.DS = 0 (any EL3 firmware), it may keep an SGI Secure and kicks
 * there are lost. IGROUPR cannot tell: with DS = 0 it is RAZ/WI from the
 * Non-secure side. A Secure interrupt's enable bit is too, so reading back
 * the one just set does. */
void gic_rdist_check(u32 cpu)
{
    const unsigned long rd = BOARD_GIC_RDIST_BASE + (unsigned long)cpu * 0x20000UL;
    const u64 aff = *(volatile u64 *)(rd + GICR_TYPER) >> 32;
    const u32 kick = BOARD_KICK_SGI;

    if (aff != gic_typer_aff(BOARD_PCPU_MPIDR(cpu)) ||
        (mmio_read32(rd + GICR_SGI_OFFSET + GICR_ISENABLER0) & (1U << kick)) == 0U) {
        printk("[hv] BUG: pCPU%u GICR affinity 0x%lx, kick SGI %u enabled %u\n",
               (unsigned)cpu, (unsigned long)aff, (unsigned)kick,
               (unsigned)((mmio_read32(rd + GICR_SGI_OFFSET + GICR_ISENABLER0) >> kick) & 1U));
        cpu_arch_halt();
    }
}

void gic_init(void)
{
    const unsigned long dist = BOARD_GIC_DIST_BASE;
    const unsigned long rd   = BOARD_GIC_RDIST_BASE;
    const unsigned long sgi  = rd + GICR_SGI_OFFSET;
    const u32 ppi = BOARD_VTIMER_IRQ;

    /* 1. Distributor: affinity routing + Group 1 NS. */
    mmio_write32(dist + GICD_CTLR, GICD_CTLR_ARE_NS | GICD_CTLR_ENGRP1NS);

    /* 2. Wake CPU0 redistributor. */
    gic_rdist_wake(0);

    /* 3. Configure the virtual-timer PPI in the SGI/PPI frame:
     *    Group 1 NS, priority 0xA0, enabled. */
    mmio_write32(sgi + GICR_IGROUPR0,
                 mmio_read32(sgi + GICR_IGROUPR0) | (1U << ppi));
    mmio_write8(sgi + GICR_IPRIORITYR + ppi, 0xA0);
    mmio_write32(sgi + GICR_ISENABLER0, (1U << ppi));

    /* 3a. Cross-core kick-SGI (M3.5) on CPU0's GICR: Group 1 NS, prio 0xA0,
     *     enabled. Lets another pCPU force CPU0 into EL2 to drain its pending
     *     SGI bitmap. (secondary_main enables the same INTID on its own GICR.) */
    {
        const u32 kick = BOARD_KICK_SGI;
        mmio_write32(sgi + GICR_IGROUPR0,
                     mmio_read32(sgi + GICR_IGROUPR0) | (1U << kick));
        mmio_write8(sgi + GICR_IPRIORITYR + kick, 0xA0);
        mmio_write32(sgi + GICR_ISENABLER0, (1U << kick));
        gic_rdist_check(0);
    }

    /* 3a'. vGIC maintenance PPI (M11 C T2: SGI LR-slot refill on EOI) and
     *      the EL2 background timer PPI (M11 C T4). secondary_main enables
     *      both on its own GICR. */
    {
        const u32 maint = BOARD_VGIC_MAINT_IRQ;
        const u32 hyp   = BOARD_HYP_TIMER_IRQ;
        mmio_write32(sgi + GICR_IGROUPR0,
                     mmio_read32(sgi + GICR_IGROUPR0) | (1U << maint) | (1U << hyp));
        mmio_write8(sgi + GICR_IPRIORITYR + maint, 0xA0);
        mmio_write8(sgi + GICR_IPRIORITYR + hyp, GIC_PRIO_HYP_TIMER);
        mmio_write32(sgi + GICR_ISENABLER0, (1U << maint) | (1U << hyp));
        /* the PMU overflow PPI and the EL1 physical timer's: configured,
         * enabled only for a vCPU that has them passed through
         * (vgic_pmu_reset, vgic_cntp_enable); secondary_main does the same. */
        mmio_write32(sgi + GICR_IGROUPR0,
                     mmio_read32(sgi + GICR_IGROUPR0) | (1U << BOARD_PMU_IRQ) |
                     (1U << CNTP_PPI));
        mmio_write8(sgi + GICR_IPRIORITYR + BOARD_PMU_IRQ, 0xA0);
        mmio_write8(sgi + GICR_IPRIORITYR + CNTP_PPI, 0xA0);
    }

#ifdef CONFIG_DEBUG_UART
    /* 3b. PL011 UART SPI (INTID 33) in the distributor: Group 1 NS, priority
     *     0xA0, routed to CPU0 (Aff=0), enabled. The guest's ttyAMA0 driver is
     *     interrupt-driven; this physical SPI is taken to EL2 (HCR_EL2.IMO) and
     *     injected into the guest's vGIC by el2_irq_handler so the guest reads
     *     the RX byte from the passed-through PL011 DR. */
    {
        const u32 spi  = BOARD_PL011_IRQ;
        const u32 word = spi / 32U;          /* register index               */
        const u32 bit  = spi % 32U;          /* bit within the 32-bit word    */
        mmio_write32(dist + GICD_IGROUPR + word * 4U,
                     mmio_read32(dist + GICD_IGROUPR + word * 4U) | (1U << bit));
        mmio_write8(dist + GICD_IPRIORITYR + spi, 0xA0);
        mmio_write64(dist + GICD_IROUTER + spi * 8U, 0ULL);   /* Aff3.2.1.0 = 0 */
        mmio_write32(dist + GICD_ISENABLER + word * 4U, (1U << bit));
    }
#endif  /* release: the Service VM's passthrough configures it */

    /* 4. EL2 physical CPU interface. */
    SYSREG_WRITE(ICC_SRE_EL2, 0xFULL);          /* SRE|DFB|DIB|Enable */
    asm volatile("isb");
    SYSREG_WRITE(ICC_PMR_EL1, 0xFFULL);         /* allow all priorities */
    SYSREG_WRITE(ICC_IGRPEN1_EL1, 1ULL);        /* enable Group 1 */
    SYSREG_WRITE(ICC_CTLR_EL1,
                 SYSREG_READ(ICC_CTLR_EL1) | ICC_CTLR_EL1_EOIMODE);
    asm volatile("isb");

    printk("[hv] GIC: initialized (dist=0x%lx rdist=0x%lx PPI=%u)\n",
           dist, rd, (unsigned)ppi);
}

u32 gic_ack_irq(void)
{
    u32 iar = (u32)(SYSREG_READ(ICC_IAR1_EL1) & 0xFFFFFFULL);

    /* this ack may cover a later kick too: no read before it is complete */
    asm volatile("dsb sy\n\tisb" ::: "memory");
    return iar;
}

void gic_priority_drop(u32 intid)
{
    SYSREG_WRITE(ICC_EOIR1_EL1, intid);
}

void gic_deactivate(u32 intid)
{
    SYSREG_WRITE(ICC_DIR_EL1, intid);
}

#define SGI1R_INTID_SHIFT   24

void gic_kick_pcpu(u32 cpu)
{
    u64 sgi = ((u64)BOARD_KICK_SGI << SGI1R_INTID_SHIFT) |
              gic_sgi1r_target(BOARD_PCPU_MPIDR(cpu));
    /* A kick asks the target to look at what this CPU just stored (a
     * pending bit, a priority, a vCPU state). The SGI is a system-register
     * write: no DMB or store-release orders it after those stores, only a
     * DSB does (as Linux's gic_ipi_send_mask). */
    asm volatile("dsb ishst; msr ICC_SGI1R_EL1, %0; isb" :: "r"(sgi) : "memory");
}

void gic_spi_route(u32 intid, u32 pcpu)
{
    mmio_write64(BOARD_GIC_DIST_BASE + GICD_IROUTER + intid * 8U,
                 gic_irouter_aff(BOARD_PCPU_MPIDR(pcpu)));
}

void gic_spi_disable(u32 intid)
{
    mmio_write32(BOARD_GIC_DIST_BASE + GICD_ICENABLER + (intid / 32U) * 4U,
                 1U << (intid % 32U));
    /* The disable is only guaranteed visible once RWP clears (Linux
     * gic_poke_irq does the same); ICFGR must not change before that. */
    wait_clear(BOARD_GIC_DIST_BASE + GICD_CTLR, GICD_CTLR_RWP, "GICD_CTLR.RWP");
}

void gic_spi_enable(u32 intid)
{
    mmio_write32(BOARD_GIC_DIST_BASE + GICD_ISENABLER + (intid / 32U) * 4U,
                 1U << (intid % 32U));
}

void gic_spi_clear_active(u32 intid)
{
    mmio_write32(BOARD_GIC_DIST_BASE + GICD_ICACTIVER + (intid / 32U) * 4U,
                 1U << (intid % 32U));
}

void gic_spi_set_pending(u32 intid)
{
    mmio_write32(BOARD_GIC_DIST_BASE + GICD_ISPENDR + (intid / 32U) * 4U,
                 1U << (intid % 32U));
}

bool gic_spi_pending(u32 intid)
{
    return (mmio_read32(BOARD_GIC_DIST_BASE + GICD_ISPENDR + (intid / 32U) * 4U) &
            (1U << (intid % 32U))) != 0U;
}

void gic_spi_clear_pending(u32 intid)
{
    mmio_write32(BOARD_GIC_DIST_BASE + GICD_ICPENDR + (intid / 32U) * 4U,
                 1U << (intid % 32U));
}

void gic_spi_config(u32 intid, bool level, u32 pcpu)
{
    const unsigned long dist = BOARD_GIC_DIST_BASE;
    const u32 word = intid / 32U, bit = intid % 32U;
    const unsigned long cfg = dist + GICD_ICFGR + (intid / 16U) * 4U;
    const u32 edge = 2U << ((intid % 16U) * 2U);

    /* ICFGR may only change while the interrupt is disabled. */
    gic_spi_disable(intid);
    mmio_write32(dist + GICD_IGROUPR + word * 4U,
                 mmio_read32(dist + GICD_IGROUPR + word * 4U) | (1U << bit));
    mmio_write8(dist + GICD_IPRIORITYR + intid, 0xA0);
    mmio_write32(cfg, level ? (mmio_read32(cfg) & ~edge)
                            : (mmio_read32(cfg) | edge));
    gic_spi_route(intid, pcpu);
    /* A latched pending state from the line's last owner (an edge just
     * before its release, or its ISPENDR racing the release) is not this
     * owner's. Cleared under the new trigger mode: an asserted level line
     * stays pending. */
    gic_spi_clear_pending(intid);
    mmio_write32(dist + GICD_ISENABLER + word * 4U, 1U << bit);
}

void gic_ppi_set_enable(u32 cpu, u32 intid, bool enable)
{
    const unsigned long sgi = BOARD_GIC_RDIST_BASE
                              + (unsigned long)cpu * 0x20000UL   /* GICR stride */
                              + GICR_SGI_OFFSET;
    const unsigned long reg = sgi + (enable ? GICR_ISENABLER0 : 0x0180U /*ICENABLER0*/);
    mmio_write32(reg, (1U << (intid & 0x1FU)));
    asm volatile("dsb sy; isb");
}

static unsigned long gicr_sgi_frame(u32 cpu)
{
    return BOARD_GIC_RDIST_BASE + (unsigned long)cpu * 0x20000UL + GICR_SGI_OFFSET;
}

bool gic_ppi_get_active(u32 cpu, u32 intid)
{
    return (mmio_read32(gicr_sgi_frame(cpu) + 0x0300U /*ISACTIVER0*/) &
            (1U << (intid & 0x1FU))) != 0U;
}

void gic_ppi_set_pending(u32 cpu, u32 intid, bool pending)
{
    mmio_write32(gicr_sgi_frame(cpu) + (pending ? 0x0200U /*ISPENDR0*/
                                                : 0x0280U /*ICPENDR0*/),
                 (1U << (intid & 0x1FU)));
    asm volatile("dsb sy; isb");
}

void gic_ppi_set_active(u32 cpu, u32 intid, bool active)
{
    mmio_write32(gicr_sgi_frame(cpu) + (active ? 0x0300U /*ISACTIVER0*/
                                               : 0x0380U /*ICACTIVER0*/),
                 (1U << (intid & 0x1FU)));
    asm volatile("dsb sy; isb");
}
