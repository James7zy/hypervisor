/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_GIC_V3_H
#define HV_GIC_V3_H

#include <types.h>

/* GICD (distributor) register offsets. */
#define GICD_CTLR              0x0000U
#define GICD_CTLR_ENGRP1NS     (1U << 1)   /* Enable Group 1 NS */
#define GICD_CTLR_ARE_NS       (1U << 4)   /* Affinity Routing Enable, NS */
#define GICD_CTLR_RWP          (1U << 31)  /* Register Write Pending      */
/* SPI configuration (INTID >= 32). Index by INTID; see ARM IHI0069. */
#define GICD_IGROUPR           0x0080U     /* 32 INTIDs per 32-bit word    */
#define GICD_ISENABLER         0x0100U     /* 32 INTIDs per 32-bit word    */
#define GICD_ICENABLER         0x0180U     /* 32 INTIDs per 32-bit word    */
#define GICD_ISPENDR           0x0200U     /* 32 INTIDs per 32-bit word    */
#define GICD_ICPENDR           0x0280U     /* 32 INTIDs per 32-bit word    */
#define GICD_ICACTIVER         0x0380U     /* 32 INTIDs per 32-bit word    */
#define GICD_ICFGR             0x0C00U     /* 2 bits per INTID, odd = edge */
#define GICD_IPRIORITYR        0x0400U     /* byte per INTID               */
#define GICD_IROUTER           0x6000U     /* 64-bit per INTID (from 32)   */

/* GICR (redistributor) register offsets, relative to RD_base. */
#define GICR_CTLR              0x0000U
#define GICR_WAKER             0x0014U
#define GICR_WAKER_PROC_SLEEP  (1U << 1)
#define GICR_WAKER_CHILD_ASLEEP (1U << 2)

/* SGI/PPI frame sits 64 KiB above RD_base. */
#define GICR_SGI_OFFSET        0x10000U
#define GICR_IGROUPR0          0x0080U
#define GICR_TYPER             0x0008U     /* 64-bit; [63:32] its PE's affinity */
#define GICR_ISENABLER0        0x0100U
#define GICR_IPRIORITYR        0x0400U     /* byte-addressable, one byte per INTID */

/* ICC_CTLR_EL1.EOImode — split priority-drop (EOIR) / deactivate (DIR). */
#define ICC_CTLR_EL1_EOIMODE   (1ULL << 1)

/* Enable the physical GICv3: distributor, CPU0 redistributor, the virtual
 * timer PPI (INTID 27), and the EL2 physical CPU interface with EOImode=1. */
void gic_init(void);

/* Acknowledge the highest-priority pending Group-1 IRQ (ICC_IAR1_EL1). */
u32  gic_ack_irq(void);

/* Priority-drop only (ICC_EOIR1_EL1) — leaves the INTID Active. */
void gic_priority_drop(u32 intid);

/* Deactivate (ICC_DIR_EL1) — valid only with EOImode=1. */
void gic_deactivate(u32 intid);

/* Enable/disable a private INTID (SGI/PPI, 0..31) at cpu `cpu`'s physical
 * redistributor SGI frame. The vtimer PPI follows the guest's own enable of
 * its virtual PPI: masked while that is off. */
void gic_ppi_set_enable(u32 cpu, u32 intid, bool enable);

/* Physical Active state of a PPI at `cpu`'s redistributor (M11 C): read /
 * force it, for HW-linked PPIs whose active state belongs to a vCPU; and
 * its Pending state, for one a guest pends by hand while it is Active. */
bool gic_ppi_get_active(u32 cpu, u32 intid);
void gic_ppi_set_pending(u32 cpu, u32 intid, bool pending);
void gic_ppi_set_active(u32 cpu, u32 intid, bool active);

/* Force pCPU `cpu` into EL2 by sending it the physical kick SGI. The INTID
 * used (BOARD_KICK_SGI) is an implementation detail of this driver: callers
 * express the intent ("make that pCPU take an EL2 interrupt now"), not the
 * mechanism, so nothing above this layer needs to know a physical INTID.
 *
 * Carries no payload — it neither marks a virtual SGI pending nor publishes
 * any vGIC state. Callers that need the target to observe new shared state
 * must publish that state BEFORE calling: the DSB that orders it before the
 * SGI is in here. What the target then does with the kick is decided entirely
 * in el2_irq_handler. */
void gic_kick_pcpu(u32 cpu);

/* The EL2 timer's priority; every other physical interrupt has 0xA0. Which of
 * several pending at one priority comes first is the GIC's choice (IHI 0069
 * 4.8): kicks without a gap could keep a time slice from ending. EL2 takes
 * its interrupts masked, one after the other: this orders them, nests none. */
#define GIC_PRIO_HYP_TIMER 0x90U
#define GIC_SPURIOUS       1023U    /* an acknowledge with nothing to take */
#define CNTP_PPI        30U     /* EL1 physical timer: both boards, the guest FDTs */

/* ICC_SGI1R_EL1's target fields for the PE `mpidr` (Arm IHI0069): its
 * Aff3.Aff2.Aff1 and a TargetList bit for its Aff0, below 16 on every board
 * here (RS = 0). */
static inline u64 gic_sgi1r_target(u64 mpidr)
{
    return (((mpidr >> 8) & 0xFFULL) << 16) | (((mpidr >> 16) & 0xFFULL) << 32) |
           (((mpidr >> 32) & 0xFFULL) << 48) | (1ULL << (mpidr & 0xFULL));
}

/* GICD_IROUTER's target fields for `mpidr`: Aff3 at [39:32], Aff2..Aff0 as
 * in MPIDR; Interrupt_Routing_Mode (bit 31) and the MT/U bits stay 0. */
static inline u64 gic_irouter_aff(u64 mpidr)
{
    return mpidr & 0xFF00FFFFFFULL;
}

/* GICR_TYPER[63:32]: Aff3.Aff2.Aff1.Aff0 of the redistributor's PE. */
static inline u64 gic_typer_aff(u64 mpidr)
{
    return (((mpidr >> 32) & 0xFFULL) << 24) | (mpidr & 0xFFFFFFULL);
}

/* Wake pCPU `cpu`'s redistributor: clear ProcessorSleep, wait until
 * ChildrenAsleep reads 0; halts if it never does. Called on the PE itself. */
void gic_rdist_wake(u32 cpu);

/* Halt unless pCPU `cpu`'s redistributor (BOARD_GIC_RDIST_BASE + cpu * 128 KB)
 * belongs to that PE and the kick SGI there is Non-secure (its enable bit
 * reads back set). Called once the frame is configured, on the PE itself. */
void gic_rdist_check(u32 cpu);

/* a passed-through SPI. config: Group 1 NS, priority 0xA0,
 * level or edge, routed to `pcpu`, enabled. route: retarget only, a
 * disabled SPI (see vgic_post_run). enable: let it reach its PE again.
 * disable: stop it reaching any PE, complete when it returns (RWP);
 * halts if it never completes.
 * clear_active: deactivate it at the distributor, from any PE.
 * set_pending: pend it at the distributor, as if the source fired.
 * clear_pending: drop a pending state not yet acknowledged. */
void gic_spi_config(u32 intid, bool level, u32 pcpu);
void gic_spi_route(u32 intid, u32 pcpu);
void gic_spi_enable(u32 intid);
void gic_spi_disable(u32 intid);
void gic_spi_clear_active(u32 intid);
void gic_spi_set_pending(u32 intid);
void gic_spi_clear_pending(u32 intid);
bool gic_spi_pending(u32 intid);

#endif /* HV_GIC_V3_H */
