/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * vGICv3 distributor (GICD) + redistributor (GICR cpu0) MMIO trap-and-emulate.
 *
 * Built on the M3.1 MMIO bus (struct mmio_access). Shadow-only: the guest's
 * GICD/GICR register accesses never touch the physical GIC. The one physical
 * interrupt the guest consumes (vtimer PPI 27) is owned by gic_init() and
 * hardware-forwarded by el2_irq_handler (M2.5/ADR-0001); device SPIs are
 * software-injected via vgic_inject_spi to the vCPU GICD_IROUTER names.
 * One distributor shadow per VM, one redistributor frame per vCPU.
 */
#include <types.h>
#include <printk.h>
#include <board.h>
#include <vm.h>
#include <vm_config.h>
#include <spinlock.h>
#include <sched.h>               /* sched_wake */
#include <gic_v3.h>
#include <mmio.h>                /* struct mmio_access, mmio_handler_t, bus */
#include "vgic_v3_mmio.h"
#include "vgic_debug.h"
#include <arch/barrier.h>
#include <vgic.h>        /* vgic_flush, vgic_spi_any */
#include "vgic_sgi.h"
#include "vgic_its.h"

/* GICD/GICR shadows and their lock live in struct vm_arch (<arch/vm.h>). */

/* GICD_TYPER for a single-cpu, 1024-INTID, GICv3 distributor.
 *   ITLinesNumber[4:0] = 31  -> (31+1)*32 = 1024 INTIDs
 *   CPUNumber[7:5]     = 0    -> 1 cpu (ncpu-1)
 *   IDbits[23:19]      = 9    -> 10-bit INTID space
 *   A3V[24] = 1, No1N[25] = 1
 * a VM with a vITS has LPIs (LPIS[17]) and 14 ID bits, so INTIDs
 * up to 16383 (VGIC_LPI_BASE + VGIC_LPI_NR).
 */
static u32 vgicd_typer(const struct vm *m)
{
    if (vits_present(m))
        return 31U | (13U << 19) | (1U << 17) | (1U << 24) | (1U << 25);
    return 31U | (0U << 5) | (9U << 19) | (1U << 24) | (1U << 25);
}

/* Helper: index of a per-32-INTID register word from an offset range. */
static u32 reg_index(u64 off, u32 base)
{
    return (u32)((off - base) / 4U);
}

#define PRIO_RESET 0xA0A0A0A0U

/* IPRIORITYR is byte-accessible: a byte access reads or replaces its own
 * lane of the word, a word access the whole of it. */
static u32 prio_read(u32 word, u64 off, u8 size)
{
    return size == 1U ? (word >> ((u32)(off & 3U) * 8U)) & 0xFFU : word;
}

static void prio_write(u32 *word, u64 off, u32 val, u8 size)
{
    u32 sh = (u32)(off & 3U) * 8U;

    if (size == 1U)
        val = (__atomic_load_n(word, __ATOMIC_RELAXED) & ~(0xFFU << sh)) | ((val & 0xFFU) << sh);
    __atomic_store_n(word, val, __ATOMIC_RELAXED);
}

static u32 vgicd_read(struct vm *m, struct vgicv3_dist *d, u64 off, u8 size)
{
    /* IROUTER is 64-bit; Linux may also read it as two 32-bit halves. */
    if (off >= VGICD_IROUTER_BASE && off <= VGICD_IROUTER_END) {
        u64 aligned = off & ~0x7ULL;
        u32 idx = (u32)((aligned - VGICD_IROUTER_BASE) / 8U);
        u64 full = (idx < 988U) ? d->irouter[idx] : 0ULL;
        if (size == 8U)
            return (u32)full;                 /* low half; caller width=8 */
        return (off & 0x4ULL) ? (u32)(full >> 32) : (u32)full;
    }

    switch (off) {
    /* ARE RAO; DS RAO, as KVM's and as TYPER.SecurityExtn=0 requires: a
     * guest sees one security state, so it programs priorities and PMR in
     * the same (unshifted) view. Under DS=0 Linux shifts the distributor's
     * priorities but not PMR, and its pseudo-NMI masking fails.
     * shortcut: either enable bit enables Group 1 (Group 0 is not
     * modelled; list registers are Group 1); revisit if a guest uses
     * Group 0 or FIQs. */
    case VGICD_CTLR:  return d->ctlr | VGICD_CTLR_ARE_NS | VGICD_CTLR_DS;
    case VGICD_TYPER: return vgicd_typer(m);
    case VGICD_IIDR:  return 0x0000043BU;                       /* ARM */
    case VGICD_PIDR2: return VGIC_PIDR2_GICV3;
    default: break;
    }

    if (off >= VGICD_IGROUPR_BASE && off <= VGICD_IGROUPR_END)
        return d->igroupr[reg_index(off, VGICD_IGROUPR_BASE)];
    if (off >= VGICD_ISENABLER_BASE && off <= VGICD_ISENABLER_END)
        return d->enabled[reg_index(off, VGICD_ISENABLER_BASE)];
    if (off >= VGICD_ICENABLER_BASE && off <= VGICD_ICENABLER_END)
        return d->enabled[reg_index(off, VGICD_ICENABLER_BASE)];
    /* Pending and active read the SPIs' state where it lives (word 0,
     * SGIs and PPIs, is RES0 with ARE). */
    if (off >= VGICD_ISPENDR_BASE && off <= VGICD_ISPENDR_END)
        return vgic_spi_state(m, reg_index(off, VGICD_ISPENDR_BASE), false);
    if (off >= VGICD_ICPENDR_BASE && off <= VGICD_ICPENDR_END)
        return vgic_spi_state(m, reg_index(off, VGICD_ICPENDR_BASE), false);
    if (off >= VGICD_ISACTIVER_BASE && off <= VGICD_ISACTIVER_END)
        return vgic_spi_state(m, reg_index(off, VGICD_ISACTIVER_BASE), true);
    if (off >= VGICD_ICACTIVER_BASE && off <= VGICD_ICACTIVER_END)
        return vgic_spi_state(m, reg_index(off, VGICD_ICACTIVER_BASE), true);
    if (off >= VGICD_IPRIORITYR_BASE && off <= VGICD_IPRIORITYR_END)
        return reg_index(off, VGICD_IPRIORITYR_BASE) < 8U ? 0U :   /* SGI/PPI: RAZ */
               prio_read(d->ipriorityr[reg_index(off, VGICD_IPRIORITYR_BASE)], off, size);
    if (off >= VGICD_ICFGR_BASE && off <= VGICD_ICFGR_END)
        return d->icfgr[reg_index(off, VGICD_ICFGR_BASE)];

    return 0U;   /* RAZ */
}

/* a passthrough SPI's binding against its reroute and the guest's
 * pending writes (vgicd_spi_bind) */
static struct spinlock pt_lock = SPINLOCK_INIT;

/* work deferred past the VM's vgic_lock — a kick or an injection must
 * never run while it is held (spinlock.h rule; and a flush takes
 * spi_lock, which is taken under vgic_lock here). */
struct vgic_post {
    struct vm   *m;
    struct vcpu *drain;      /* re-drain this vCPU's pending SGIs */
    bool spi_enabled;        /* refill every vCPU holding a pending SPI */
    u32  reroute;            /* this SPI's IROUTER changed (0: none) */
    bool moved;              /* ... and a pending copy went to its target */
    u32  pend_base;          /* GICD_ISPENDR: SPIs pend_base + n, for each */
    u32  pend;               /* bit n set, are made pending */
    bool lpis_enabled;       /* a GICR_CTLR set EnableLPIs */
    bool refill;             /* ICPENDR/ICACTIVER emptied a list register */
    u32  asked;              /* ... or asked these vCPUs' pCPUs (bit = idx) */
    u32  wake;               /* ICACTIVER asked these: a level line still high,
                              * or a pend its Active copy held, is due once
                              * they run. Not asked: a read of the state is too.
                              * And these have a line held (spi_rearm),
                              * or their PPI 30 enabled. */
    u32  nd;                 /* level lines they completed, for resample */
    u32  done[3U * VCPUS_PER_VM];
    u32  reprio;             /* IPRIORITYR, enable/group/CTLR: re-list these vCPUs (bit = idx) */
    u32  lvl_base;           /* ICPENDR: software level lines lvl_base + n, */
    u32  lvl;                /* bit n set, discarded while waiting unlisted */
};

/* ICPENDR/ICACTIVER on the copies already in list registers: every vCPU
 * of m for the distributor (one NULL), `one` for its redistributor. */
static void lr_clear(struct vm *m, struct vcpu *one, u32 base, u32 mask, bool active,
                     struct vgic_post *post)
{
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        struct vcpu *v = one != NULL ? one : &m->vcpu[i];

        bool asked = false;

        post->nd += vgic_lr_clear_vcpu(v, base, mask, active, &post->done[post->nd],
                                       &post->refill, &asked);
        if (asked)
            post->asked |= 1U << v->vcpu_idx;
        if (asked && active)
            post->wake |= 1U << v->vcpu_idx;
        if (one != NULL)
            break;
    }
}

static void vgic_post_flush(struct vcpu *v)
{
    if (v == current_vcpu())
        vgic_flush(v);
    else
        vgic_kick(v);
}

/* The caller's enable (its unlock is only a store-release) is seen by others
 * before the pending sets are read here, as GICR_IGROUPR0. */
void vgic_vm_refill(struct vm *m)
{
    dmb_ish();
    for (u32 i = 0; i < VCPUS_PER_VM; i++) {
        struct vcpu *v = &m->vcpu[i];

        /* No kick to an OFF vCPU's pCPU (see vgic_inject_spi). */
        if (vgic_spi_any(v) &&
            __atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            vgic_post_flush(v);
    }
}

void vgic_vm_reprio(struct vm *m, u32 mask)
{
    for (u32 i = 0; i < VCPUS_PER_VM; i++) {
        struct vcpu *v = &m->vcpu[i];

        if ((mask & (1U << i)) != 0U &&
            __atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            vgic_post_flush(v);
    }
}

/* A read of pending or active state sees a vCPU current on another pCPU
 * through the list registers it last saved (vgic_spi_state): ask those of
 * `only` (bit = idx) to flush, which saves them again, so a guest polling
 * the state -- Linux's synchronize_irq polls ISACTIVER -- sees it at most
 * one kick late, not until that vCPU happens to exit. */
static u32 state_asked(struct vm *m, u32 only)
{
    u32 a = 0U;

    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        struct vcpu *v = &m->vcpu[i];

        if ((only & (1U << i)) != 0U && v != current_vcpu() &&
            __atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            a |= 1U << i;
    }
    return a;
}

/* Under pt_lock: bound SPI `id`, disabled just now, may fire again by what
 * its guest did, not its device. Enabled if its target `t` is current; else
 * held till that is switched in (vgicd_spi_unhold): each time it would take
 * the time of the vCPU that is. What pends meanwhile waits in the Distributor.
 * Both route it to the vCPU they looked at: a sibling may have written
 * IROUTER and not come to the physical route yet, which is another pCPU's. */
static void spi_rearm(struct vm *m, u32 id, u32 phys, u32 t, struct vgic_post *post)
{
    u64 bit = 1ULL << (id % 64U), *w = &m->arch.vgicd.pt_held[id / 64U];

    gic_spi_route(phys, m->config->vcpu_pcpu[t]);
    __atomic_fetch_or(w, bit, __ATOMIC_RELAXED);
    dmb_ish();      /* pairs with vgic_restore's fence, as vgic_kick: it sees the bit, or this sees it */
    if (vgic_is_current(&m->vcpu[t])) {
        __atomic_fetch_and(w, ~bit, __ATOMIC_RELAXED);
        gic_spi_enable(phys);
    } else {
        post->wake |= 1U << t;      /* asleep, it would miss the device's next one */
    }
}

void vgicd_spi_unhold(struct vcpu *v)
{
    struct vgicv3_dist *d = &v->owner->arch.vgicd;

    for (u32 w = 0; w < VGIC_SPI_WORDS; w++) {
        if (__atomic_load_n(&d->pt_held[w], __ATOMIC_RELAXED) == 0ULL)
            continue;
        spin_lock(&pt_lock);
        for (u64 b = d->pt_held[w]; b != 0ULL; b &= b - 1ULL) {
            u32 id = w * 64U + (u32)__builtin_ctzll(b), phys = vgicd_spi_phys(v->owner, id);

            if (vgicd_spi_target(v->owner, id) == v->vcpu_idx) {
                __atomic_fetch_and(&d->pt_held[w], ~(b & -b), __ATOMIC_RELAXED);
                gic_spi_route(phys, v->owner->config->vcpu_pcpu[v->vcpu_idx]);
                gic_spi_enable(phys);
            }
        }
        spin_unlock(&pt_lock);
    }
}

static void vgic_post_run(struct vgic_post *p)
{
    if (p->drain != NULL) {
        vgic_post_flush(p->drain);
        sched_wake(p->drain);         /* a BLOCKED one not current there */
    }
    /* A pending SPI followed its new route (irouter_write). One already in
     * the old vCPU's LRs (pending or active) finishes there; if that vCPU
     * CPU_OFFs first, vgic_cpu_off hands it on. */
    if (p->reroute != 0U) {
        /* A passthrough SPI's physical side follows too, so it is taken
         * on the target's pCPU instead of costing a kick every time.
         * Disabled around the write, as Linux masks around it: by the
         * published summary of GIC-600 erratum 1494863 (all we have; it
         * names r0p2-r1p6, the board's revision is not verified against
         * it), an IROUTER write to an enabled SPI may stall until its next
         * trigger. Meanwhile a pending state (level or edge) waits in the
         * Distributor and an active one stays active. Under pt_lock with
         * the binding (vgicd_spi_bind), and the route read there: a line
         * released meanwhile is not enabled again, and of two racing
         * reroutes the later writes the later route. Costs an RWP wait
         * per route the guest changes, bounded by the GIC; an unchanged
         * one costs none (irouter_write). */
        spin_lock(&pt_lock);
        struct vcpu *t = &p->m->vcpu[vgicd_spi_target(p->m, p->reroute)];
        u32 phys = vgicd_spi_phys(p->m, p->reroute);

        if (phys != 0U) {
            gic_spi_disable(phys);        /* waits for RWP */
            spi_rearm(p->m, p->reroute, phys, t->vcpu_idx, p);
        }
        spin_unlock(&pt_lock);

        if (p->moved)
            vgic_spi_notify(t);
    }
    /* Software-pending SPIs (Linux resends a lost edge this way) go to
     * their route target like any other SPI; a disabled one waits there.
     * A passthrough SPI is pended at its physical source instead, so EL2
     * takes it and links it while Active, as for the device's own edge.
     * Injected after the lock: an ICPENDR serialised just after may run
     * first and miss it -- one spurious edge. A bound one is read again
     * and pended in one pt_lock section: released and bound to another VM
     * meanwhile, it would pend that VM a stray interrupt. An unbound one takes no lock, so a VM's own SPIs never
     * queue behind another VM's reroute; one bound just after it is
     * pended in software, as if the write came first. */
    for (u32 b = 0; b < 32U; b++) {
        u32 id = p->pend_base + b;

        if ((p->pend & (1U << b)) == 0U || id >= 1020U)
            continue;
        u32 phys = vgicd_spi_phys(p->m, id);
        if (phys != 0U) {
            spin_lock(&pt_lock);
            phys = vgicd_spi_phys(p->m, id);    /* 0 if released meanwhile */
            if (phys != 0U)
                gic_spi_set_pending(phys);
            spin_unlock(&pt_lock);
        }
        if (phys == 0U)
            vgic_inject_spi(&p->m->vcpu[vgicd_spi_target(p->m, id)], id);
    }
    for (u32 i = 0; i < p->nd; i++)
        virq_eoi(p->m, p->done[i]);
    for (u32 b = 0; b < 32U; b++)
        if ((p->lvl & (1U << b)) != 0U)
            virq_eoi(p->m, p->lvl_base + b);
    if (p->spi_enabled || p->refill)
        vgic_vm_refill(p->m);
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        if ((p->asked & (1U << i)) != 0U)
            vgic_post_flush(&p->m->vcpu[i]);   /* kicks its pCPU */
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        if ((p->wake & (1U << i)) != 0U)
            sched_wake(&p->m->vcpu[i]);
    vgic_vm_reprio(p->m, p->reprio);
    if (p->lpis_enabled)
        vits_lpis_enabled(p->m);
}

/* the vCPU SPI `intid` (32..1019) is routed to. VMPIDR_EL2.Aff0
 * is vcpu_idx, so Aff3.Aff2.Aff1 = 0 and Aff0 < nr_vcpus names one.
 * IRM=1 (any PE) and affinities no vCPU has go to vCPU0: pending state is
 * per vCPU, there is no distributor-level place to hold it. Lock-free: an
 * aligned 64-bit load is single-copy atomic. */
u32 vgicd_spi_phys(struct vm *m, u32 intid)
{
    return __atomic_load_n(&m->arch.vgicd.pt_phys[intid - 32U],
                           __ATOMIC_RELAXED);
}

/* Bind and unbind whole under pt_lock, so a reroute (vgic_post_run)
 * falls between no two steps: bind routes the line as the register says
 * now, configures and enables it, then publishes it; unbind withdraws it
 * and disables it. A guest's ISPENDR and ICPENDR on a bound SPI read the
 * binding again and act on the line under it too, as EL2 does for a HW
 * list register (vgicd_spi_hw), so none of them reaches a line given to
 * another VM. A leaf: taken under ptdev_lock (vm_arch_ptdev_bind /
 * unbind), under the VM's vgic_lock (vgicd_write, vgic_lr_clear_vcpu) and
 * alone elsewhere, nothing taken inside. */
void vgicd_spi_bind(struct vm *m, u32 intid, u32 phys, bool level)
{
    spin_lock(&pt_lock);
    gic_spi_config(phys, level, m->config->vcpu_pcpu[vgicd_spi_target(m, intid)]);
    __atomic_store_n(&m->arch.vgicd.pt_phys[intid - 32U], (u16)phys,
                     __ATOMIC_RELAXED);
    spin_unlock(&pt_lock);
}

bool vgicd_spi_hw(struct vm *m, u32 vintid, u32 pintid, void (*act)(u32 intid))
{
    bool ok;

    spin_lock(&pt_lock);
    ok = vintid >= 32U && vintid < 1020U && vgicd_spi_phys(m, vintid) == pintid;
    if (ok)
        act(pintid);
    spin_unlock(&pt_lock);
    return ok;
}

void vgicd_spi_unbind(struct vm *m, u32 intid, u32 phys)
{
    spin_lock(&pt_lock);
    __atomic_store_n(&m->arch.vgicd.pt_phys[intid - 32U], 0U, __ATOMIC_RELAXED);
    __atomic_fetch_and(&m->arch.vgicd.pt_held[intid / 64U], ~(1ULL << (intid % 64U)), __ATOMIC_RELAXED);
    gic_spi_disable(phys);
    spin_unlock(&pt_lock);
}

u32 vgicd_spi_target(struct vm *m, u32 intid)
{
    u64 r = __atomic_load_n(&m->arch.vgicd.irouter[intid - 32U],
                            __ATOMIC_RELAXED);

    if ((r & (1ULL << 31)) != 0ULL || (r & 0xFF00FFFF00ULL) != 0ULL ||
        (r & 0xFFU) >= (u64)m->config->nr_vcpus)
        return 0U;
    return (u32)(r & 0xFFU);
}

/* the vCPUs (bit = idx) SPIs idx * 32 + n, bit n of `bits`, are routed to:
 * those whose LRs may hold one a disable must retract (vgic_flush). */
static u32 spi_targets(struct vm *m, u32 idx, u32 bits)
{
    u32 t = 0U;

    for (u32 b = 0; idx != 0U && b < 32U; b++)
        if ((bits & (1U << b)) != 0U && idx * 32U + b < 1020U)
            t |= 1U << vgicd_spi_target(m, idx * 32U + b);
    return t;
}

/* SPI idx + 32's IROUTER becomes `val`, under the vgic_lock. A reroute
 * only if that changes its target: an unchanged route touches no hardware. */
static void irouter_write(struct vm *m, u32 idx, u64 val, struct vgic_post *post)
{
    u32 was = vgicd_spi_target(m, idx + 32U);

    /* vgicd_spi_target reads it unlocked on delivery; relaxed: it takes
     * nothing else from this write, and old or new target is a route the
     * GIC allows an interrupt already in flight. */
    __atomic_store_n(&m->arch.vgicd.irouter[idx], val, __ATOMIC_RELAXED);
    if (vgicd_spi_target(m, idx + 32U) != was) {
        post->reroute = idx + 32U;
        post->moved = vgic_spi_follow(m, idx + 32U);
    }
}

static void vgicd_write(struct vgicv3_dist *d, u64 off, u32 val, u8 size,
                        struct vm *m, struct vgic_post *post)
{
    if (off >= VGICD_IROUTER_BASE && off <= VGICD_IROUTER_END) {
        u64 aligned = off & ~0x7ULL;
        u32 idx = (u32)((aligned - VGICD_IROUTER_BASE) / 8U);
        if (idx >= 988U)
            return;
        if (size == 8U) {
            /* 64-bit path: caller passes the full value via vgicd_write64. */
            return;   /* handled in the 8-byte branch of the handler */
        }
        if (off & 0x4ULL)
            irouter_write(m, idx, (d->irouter[idx] & 0x00000000FFFFFFFFULL) | ((u64)val << 32),
                          post);
        else
            irouter_write(m, idx, (d->irouter[idx] & 0xFFFFFFFF00000000ULL) | (u64)val, post);
        return;
    }

    switch (off) {
    case VGICD_CTLR:
        /* turned on: what waited pending is deliverable; off: what is
         * listed is not (vgic_flush retracts it). Re-list everyone. */
        if (((d->ctlr & 0x3U) == 0U) != ((val & 0x3U) == 0U))
            post->reprio = (1U << VCPUS_PER_VM) - 1U;
        __atomic_store_n(&d->ctlr, (val & ~VGICD_CTLR_DS) | VGICD_CTLR_ARE_NS, __ATOMIC_RELAXED);
        return;
    case VGICD_TYPER: /* fallthrough */
    case VGICD_IIDR:  /* fallthrough */
    case VGICD_PIDR2: return;   /* RO */
    default: break;
    }

    if (off >= VGICD_IGROUPR_BASE && off <= VGICD_IGROUPR_END) {
        u32 idx = reg_index(off, VGICD_IGROUPR_BASE);

        if ((val & ~d->igroupr[idx]) != 0U)
            post->spi_enabled = true;   /* made Group 1: as ISENABLER */
        post->reprio |= spi_targets(m, idx, d->igroupr[idx] & ~val);
        __atomic_store_n(&d->igroupr[idx], val, __ATOMIC_RELAXED);
        return;
    }
    if (off >= VGICD_ISENABLER_BASE && off <= VGICD_ISENABLER_END) {
        u32 idx = reg_index(off, VGICD_ISENABLER_BASE);

        __atomic_store_n(&d->enabled[idx], d->enabled[idx] | val, __ATOMIC_RELAXED);
        /* anything waiting on a vCPU may now be enabled. */
        post->spi_enabled = true;
        return;
    }
    if (off >= VGICD_ICENABLER_BASE && off <= VGICD_ICENABLER_END) {
        u32 idx = reg_index(off, VGICD_ICENABLER_BASE);

        post->reprio |= spi_targets(m, idx, d->enabled[idx] & val);
        __atomic_store_n(&d->enabled[idx], d->enabled[idx] & ~val, __ATOMIC_RELAXED);
        return;
    }
    if (off >= VGICD_ISPENDR_BASE && off <= VGICD_ISPENDR_END) {
        u32 idx = reg_index(off, VGICD_ISPENDR_BASE);

        if (idx != 0U) {          /* word 0 is SGIs/PPIs: RES0 with ARE */
            post->pend_base = idx * 32U;
            post->pend = val;
        }
        return;
    }
    if (off >= VGICD_ICPENDR_BASE && off <= VGICD_ICPENDR_END) {
        u32 idx = reg_index(off, VGICD_ICPENDR_BASE);

        /* A pending SPI the guest discarded must leave the pending set too,
         * on whichever vCPU it was routed to. For a passthrough SPI, also
         * at the distributor: drop a pending not yet acknowledged, and
         * deactivate one EL2 acknowledged for that discarded copy -- no
         * list register will ever release it -- disabled till its vCPU
         * runs, for it may fire again at once (spi_rearm). A software level line owes
         * its resample, as from a list register: still high, it is
         * pending again. One already in a list register is left to the
         * guest's deactivate. Per bound bit, the binding is read again and
         * the line acted on in one pt_lock section, under vgic_lock: a line
         * released meanwhile and bound to another VM is left alone, one
         * released takes the software path. An unbound one, and word 0,
         * take no lock, as in vgic_post_run. `was` is read
         * before it (the pending sets take spi_lock, and pt_lock stays a
         * leaf); the line acted on is still always this VM's own.
         * shortcut: bound, or released and bound back, in between, `was`
         * is the old binding's, so a copy the new one pended may be
         * deactivated early -- this VM's own line, a level one taken
         * twice; clear the pending sets inside if pt_lock may stop being
         * a leaf. */
        /* the lists first: a clear recorded for another pCPU's kick
         * (lr_clr) before the sets are cleared, so a copy its flush moves
         * back into a set in between sees the record or is cleared below */
        lr_clear(m, NULL, idx * 32U, idx != 0U ? val : 0U, false, post);
        for (u32 b = 0; b < 32U; b++) {
            u32 id = idx * 32U + b;
            bool was = false;

            if ((val & (1U << b)) == 0U)
                continue;
            for (u32 i = 0; i < VCPUS_PER_VM; i++)
                was = vgic_spi_clear(&m->vcpu[i], id) || was;
            u32 phys = (id >= 32U && id < 1020U) ? vgicd_spi_phys(m, id) : 0U;
            if (phys != 0U) {
                spin_lock(&pt_lock);
                phys = vgicd_spi_phys(m, id);   /* 0 if released meanwhile */
                if (phys != 0U) {
                    gic_spi_clear_pending(phys);
                    if (was) {
                        gic_spi_disable(phys);
                        gic_spi_clear_active(phys);
                        spi_rearm(m, id, phys, vgicd_spi_target(m, id), post);
                    }
                }
                spin_unlock(&pt_lock);
            }
            if (phys == 0U && was && id >= 32U) {
                u64 bit = 1ULL << (id % 64U);
                u64 old = __atomic_fetch_and(&d->resample[id / 64U], ~bit, __ATOMIC_RELAXED);

                if ((old & bit) != 0ULL) {
                    post->lvl_base = idx * 32U;
                    post->lvl |= 1U << b;
                }
            }
        }
        return;
    }
    /* ICACTIVER deactivates the copies in list registers. ISACTIVER makes
     * an SPI routed to the writing vCPU Active in its own list.
     * shortcut: one routed elsewhere, or passed through, is ignored (only
     * a KVM host sets Active by hand, on its own CPU); act on the target's
     * list as ICACTIVER does if a guest sets another CPU's. The current
     * route decides: a copy still listed on the old target after a
     * reroute gets a second, Active-only one here. */
    if (off >= VGICD_ICACTIVER_BASE && off <= VGICD_ICACTIVER_END) {
        u32 idx = reg_index(off, VGICD_ICACTIVER_BASE);

        lr_clear(m, NULL, idx * 32U, idx != 0U ? val : 0U, true, post);
        return;
    }
    if (off >= VGICD_ISACTIVER_BASE && off <= VGICD_ISACTIVER_END) {
        u32 idx = reg_index(off, VGICD_ISACTIVER_BASE);
        u32 own = 0U;
        struct vcpu *cur = current_vcpu();

        for (u32 b = 0; idx != 0U && b < 32U; b++) {
            u32 id = idx * 32U + b;

            if ((val & (1U << b)) != 0U && id < 1020U && vgicd_spi_phys(m, id) == 0U &&
                &m->vcpu[vgicd_spi_target(m, id)] == cur)
                own |= 1U << b;
        }
        if (own != 0U)
            vgic_activate(idx * 32U, own);
        return;
    }
    if (off >= VGICD_IPRIORITYR_BASE && off <= VGICD_IPRIORITYR_END) {
        if (reg_index(off, VGICD_IPRIORITYR_BASE) >= 8U) {           /* SGI/PPI: WI */
            prio_write(&d->ipriorityr[reg_index(off, VGICD_IPRIORITYR_BASE)], off, val, size);
            post->reprio = (1U << VCPUS_PER_VM) - 1U;
        }
        return;
    }
    if (off >= VGICD_ICFGR_BASE && off <= VGICD_ICFGR_END) {
        d->icfgr[reg_index(off, VGICD_ICFGR_BASE)] = val; return;
    }
    /* else WI */
}

static int vgicd_mmio_handler(struct mmio_access *acc, void *ctx)
{
    (void)ctx;

    /* Which VM faulted: the current vCPU's owner. */
    struct vm *m = current_vcpu()->owner;
    struct vgicv3_dist *d = &m->arch.vgicd;

    vgic_dbg("GICD %s off=0x%lx size=%d data=0x%lx\n",
             acc->is_write ? "wr" : "rd", (unsigned long)acc->offset,
             (int)acc->size, (unsigned long)acc->data);

    struct vgic_post post = { .m = m };

    spin_lock(&m->arch.vgic_lock);
    /* 64-bit IROUTER access, including the complete shadow read/write. */
    if (acc->size == 8U &&
        acc->offset >= VGICD_IROUTER_BASE && acc->offset <= VGICD_IROUTER_END) {
        u32 idx = (u32)(((acc->offset & ~0x7ULL) - VGICD_IROUTER_BASE) / 8U);
        if (idx < 988U) {
            if (acc->is_write)
                irouter_write(m, idx, acc->data, &post);
            else
                acc->data = d->irouter[idx];
        } else if (!acc->is_write) {
            acc->data = 0;
        }
        goto out;
    }

    if (acc->is_write) {
        vgicd_write(d, acc->offset, (u32)acc->data, acc->size, m, &post);
    } else {
        acc->data = vgicd_read(m, d, acc->offset, acc->size);
        /* I{S,C}PENDR, I{S,C}ACTIVER past word 0 (SGIs/PPIs: RES0) */
        if (acc->offset >= VGICD_ISPENDR_BASE && acc->offset <= VGICD_ICACTIVER_END &&
            (acc->offset & 0x7CU) != 0U)
            post.asked = state_asked(m, (1U << VCPUS_PER_VM) - 1U);
    }
out:
    spin_unlock(&m->arch.vgic_lock);
    vgic_post_run(&post);
    return 0;
}

/* ── reset of the whole virtual GIC (create and VM reset) ── */
/* every register the guest programs back to its reset value: the
 * distributor's control, groups, enables, priorities, configuration and
 * routes, and each redistributor whole. The hypervisor's own state in the
 * distributor -- passthrough bindings, resample bits -- is kept. */
static void regs_reset(struct vm_arch *a)
{
    struct vgicv3_dist *d = &a->vgicd;

    d->ctlr = 0U;
    __builtin_memset(d->igroupr, 0, sizeof(d->igroupr));
    __builtin_memset(d->enabled, 0, sizeof(d->enabled));
    __builtin_memset(d->icfgr, 0, sizeof(d->icfgr));
    __builtin_memset(d->irouter, 0, sizeof(d->irouter));
    /* priorities reset to 0xA0 (architecturally UNKNOWN): a guest that
     * never sets one is delivered as before priorities were emulated. */
    for (u32 i = 0; i < 256U; i++)          /* words 0..7: RAZ/WI under ARE */
        d->ipriorityr[i] = i < 8U ? 0U : PRIO_RESET;
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        a->vgicr[i] = (struct vgicv3_redist){
            .waker = VGICR_WAKER_PROCESSOR_SLEEP | VGICR_WAKER_CHILDREN_ASLEEP,
            .pendbaser = vits_table_attrs(0ULL, VITS_GICR_INNER, VITS_GICR_OUTER),
        };
        for (u32 j = 0; j < 8U; j++)
            a->vgicr[i].ipriorityr[j] = PRIO_RESET;
    }
}

/* a created VM starts with a reset distributor and
 * redistributors (the lock is left alone). */
void vgic_vm_init(struct vm *m)
{
    m->arch.vgicd = (struct vgicv3_dist){ 0 };
    regs_reset(&m->arch);
    vits_vm_init(m);
}

void vgic_vm_reset(struct vm *m)
{
    spin_lock(&m->arch.vgic_lock);
    regs_reset(&m->arch);
    spin_unlock(&m->arch.vgic_lock);
    if (!vits_present(m))
        return;
    spin_lock(&m->arch.its.lock);       /* against the DM's MSIs */
    vits_vm_init(m);
    spin_unlock(&m->arch.its.lock);
}

/* GICR_TYPER for redistributor `cpu` (M3.5: one per vCPU, Aff0 = cpu):
 *   Aff (affinity value)     at bits [63:32] = cpu  (matches VMPIDR_EL2 Aff0)
 *   Processor_Number [23:8]  = cpu
 *   Last (bit 4)             = 1 only on the final redistributor in the range
 */
static u64 vgicr_typer(const struct vm *m, u32 cpu)
{
    /* PLPIS (bit 0) with a vITS; CommonLPIAff = 0, one PROPBASER. */
    u64 t = ((u64)cpu << 32) | ((u64)cpu << 8) | (vits_present(m) ? 1ULL : 0ULL);
    if (cpu == (u32)m->config->nr_vcpus - 1U)
        t |= (1ULL << 4);   /* Last */
    return t;
}

static u64 vgicr_read_rd(struct vm *m, struct vgicv3_redist *r, u32 cpu, u64 off,
                         u8 size)
{
    /* the 64-bit LPI table registers, whole or by halves. */
    if (vits_present(m) && off >= VGICR_PROPBASER && off < VGICR_PENDBASER + 8U) {
        u64 v = off < VGICR_PENDBASER ? vits_propbaser(m) : r->pendbaser;

        return size == 8U ? v : (u32)(v >> ((off & 4U) * 8U));
    }
    switch (off) {
    case VGICR_CTLR:    return r->ctlr;
    case VGICR_IIDR:    return 0x0000043BU;
    /* GICR_TYPER is 64-bit; the Affinity_Value is in bits [63:32]. A 64-bit
     * read MUST return the full value (Linux's gic_populate_rdist matches the
     * cpu's MPIDR affinity against the high word; truncating to 32 bits drops
     * it and a secondary with Aff0 != 0 fails to find its redistributor). */
    case VGICR_TYPER:   return (size == 8U) ? vgicr_typer(m, cpu)
                                            : (vgicr_typer(m, cpu) & 0xFFFFFFFFULL);
    case VGICR_TYPER + 4: return (vgicr_typer(m, cpu) >> 32);  /* high half (32-bit) */
    case VGICR_STATUSR: return 0U;
    case VGICR_WAKER:   return r->waker;
    case VGICR_PIDR2:   return VGIC_PIDR2_GICV3;
    default:            return 0U;   /* RAZ */
    }
}

static void vgicr_write_rd(struct vm *m, struct vgicv3_redist *r, u64 off, u64 val,
                           u8 size, struct vgic_post *post)
{
    if (vits_present(m) && off >= VGICR_PROPBASER && off < VGICR_PENDBASER + 8U) {
        u64 old = off < VGICR_PENDBASER ? vits_propbaser(m) : r->pendbaser;
        u64 sh = (off & 4U) * 8U;
        u64 v = size == 8U ? val : (old & ~(0xFFFFFFFFULL << sh)) | ((val & 0xFFFFFFFFULL) << sh);

        v = vits_table_attrs(v, VITS_GICR_INNER, VITS_GICR_OUTER);
        if (off < VGICR_PENDBASER)
            vits_set_propbaser(m, v);
        else
            r->pendbaser = v & ~(1ULL << 62);    /* PTZ is write-only */
        return;
    }
    switch (off) {
    case VGICR_CTLR:
        /* EnableLPIs 0 -> 1 reads the configuration table. */
        if (vits_present(m) && (val & 1U) != 0U && (r->ctlr & 1U) == 0U)
            post->lpis_enabled = true;
        __atomic_store_n(&r->ctlr, (u32)(vits_present(m) ? val & 1U : val), __ATOMIC_RELAXED);
        break;
    case VGICR_WAKER:
        /* Handshake: guest clears ProcessorSleep, then polls ChildrenAsleep
         * until it reads 0. Clearing ProcessorSleep clears ChildrenAsleep. */
        if ((val & VGICR_WAKER_PROCESSOR_SLEEP) == 0U)
            r->waker = 0U;
        else
            r->waker = VGICR_WAKER_PROCESSOR_SLEEP |
                       VGICR_WAKER_CHILDREN_ASLEEP;
        break;
    default:
        break;   /* WI */
    }
}

static u32 vgicr_read_sgi(struct vcpu *v, struct vgicv3_redist *r, u64 off, u8 size)
{
    switch (off) {
    case VGICR_IGROUPR0:   return r->igroupr0;
    case VGICR_ISENABLER0: return r->isenabler0;
    case VGICR_ICENABLER0: return r->isenabler0;
    case VGICR_ISPENDR0:   return vgic_ppi_state(v, false);
    case VGICR_ICPENDR0:   return vgic_ppi_state(v, false);
    case VGICR_ISACTIVER0: return vgic_ppi_state(v, true);
    case VGICR_ICACTIVER0: return vgic_ppi_state(v, true);
    case VGICR_ICFGR0:     return 0xAAAAAAAAU;   /* SGIs edge-triggered, RO */
    case VGICR_ICFGR1:     return r->icfgr1;
    default:
        if (off >= VGICR_IPRIORITYR_BASE && off <= VGICR_IPRIORITYR_END)
            return prio_read(r->ipriorityr[(u32)((off - VGICR_IPRIORITYR_BASE) / 4U)], off, size);
        return 0U;
    }
}

static void vgicr_write_sgi(u32 pcpu, struct vgicv3_redist *r, u64 off, u32 val, u8 size,
                            struct vm *m, u32 cpu, struct vgic_post *post)
{
    switch (off) {
    case VGICR_IGROUPR0: {
        if ((r->igroupr0 & ~val) != 0U)
            post->reprio |= 1U << cpu;      /* to Group 0: retract (vgic_flush) */
        /* a pending SGI/PPI made Group 1 is deliverable now, as ISENABLER0:
         * store, full barrier, then look. The sender pends, then its target
         * reads the enables: one side sees the other. Without the barrier
         * our look may pass our store, and nobody kicks the target.
         * No kick to an OFF vCPU's parked pCPU (as ISPENDR0) */
        const u32 newly = val & ~r->igroupr0;

        __atomic_store_n(&r->igroupr0, val, __ATOMIC_RELAXED);
        dmb_ish();
        if (((__atomic_load_n(&m->vcpu[cpu].arch.sgi_pending, __ATOMIC_RELAXED) |
              (u32)__atomic_load_n(&m->vcpu[cpu].arch.spi_pend[0], __ATOMIC_RELAXED)) &    /* PPI 23, 30 */
             newly) != 0U &&
            __atomic_load_n(&m->vcpu[cpu].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            post->drain = &m->vcpu[cpu];
        break;
    }
    case VGICR_ISENABLER0:
        __atomic_store_n(&r->isenabler0, r->isenabler0 | val, __ATOMIC_RELAXED);
        dmb_ish();   /* before the look at the pending sets, as IGROUPR0 */
        if ((val & (1U << CNTP_PPI)) != 0U) {
            post->wake |= 1U << cpu;        /* asleep, its CNTP counts from now (vtimer_wake_arm) */
            if (m->config->rt)
                vgic_cntp_enable(&m->vcpu[cpu]);
        }
        /* When the guest enables its vtimer PPI (27), (re-)enable the physical
         * PPI on this cpu's redistributor, now or at its next switch-in: it
         * was masked since reset (PPI 27 resets disabled) or by ICENABLER0. */
        if (val & (1U << BOARD_VTIMER_IRQ))
            vgic_vtimer_mask(&m->vcpu[cpu], pcpu, false);
        {
            u32 pend = __atomic_load_n(&m->vcpu[cpu].arch.sgi_pending,
                                       __ATOMIC_RELAXED) |
                       (u32)__atomic_load_n(&m->vcpu[cpu].arch.spi_pend[0],
                                            __ATOMIC_RELAXED) |  /* the PMU's PPI */
                       /* a hand-pended vtimer: disabled, it let v sleep */
                       ((u32)__atomic_load_n(&m->vcpu[cpu].arch.timer_ppi_pend,
                                             __ATOMIC_RELAXED) << BOARD_VTIMER_IRQ);

            if ((pend & val) != 0U)
                post->drain = &m->vcpu[cpu];   /* re-drain after unlock */
        }
        break;
    case VGICR_ICENABLER0:
        if ((r->isenabler0 & val) != 0U)
            post->reprio |= 1U << cpu;      /* retract a listed copy (vgic_flush) */
        /* the vtimer is forwarded from its physical PPI, not the pending
         * sets: mask that for this vCPU, so a firing timer waits, still
         * high, until ISENABLER0 unmasks it. One already in LR0 (HW) stays.
         * Only on its own frame: v's pCPU may be running another vCPU, of
         * another VM too. Another frame's mask is only recorded: it lands
         * at that vCPU's next switch-in (vgic_restore) or timer PPI (the
         * handler holds it then); Linux disables PPI 27 on its own frame. */
        if ((val & (1U << BOARD_VTIMER_IRQ)) != 0U) {
            if (&m->vcpu[cpu] == current_vcpu())
                vgic_vtimer_mask(current_vcpu(), current_vcpu_id(), true);
            else
                __atomic_store_n(&m->vcpu[cpu].arch.timer_ppi_masked, true,
                                 __ATOMIC_RELAXED);
        }
        __atomic_store_n(&r->isenabler0, r->isenabler0 & ~val, __ATOMIC_RELAXED);
        if ((val & (1U << CNTP_PPI)) != 0U && m->config->rt)
            vgic_cntp_enable(&m->vcpu[cpu]);
        break;
    case VGICR_ISPENDR0:
        /* an SGI pends as if sent, a PPI the same way. The vtimer's
         * is not queued: it lives in LR0 alone, and one vINTID must never
         * sit in two LRs. shortcut: only on its own frame, as ISACTIVER0;
         * another vCPU's LR0 is not live here. */
        if ((val & (1U << BOARD_VTIMER_IRQ)) != 0U && &m->vcpu[cpu] == current_vcpu())
            vgic_vtimer_set_pending(current_vcpu(), true);
        val &= ~(1U << BOARD_VTIMER_IRQ);
        if (val != 0U) {
            vgic_lr_clr_withdraw(&m->vcpu[cpu], 0U, val);
            vgic_sgi_putback(&m->vcpu[cpu], val);
            /* no kick to an OFF vCPU's parked pCPU (see vgic_inject_spi) */
            if (__atomic_load_n(&m->vcpu[cpu].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
                post->drain = &m->vcpu[cpu];
        }
        break;
    case VGICR_ICPENDR0:
        if ((val & (1U << BOARD_VTIMER_IRQ)) != 0U && &m->vcpu[cpu] == current_vcpu())
            vgic_vtimer_set_pending(current_vcpu(), false);   /* own frame, as ISPENDR0 */
        lr_clear(m, &m->vcpu[cpu], 0U, val, false, post);   /* first, as GICD_ICPENDR */
        vgic_sgi_clear_pending(&m->vcpu[cpu], val);
        break;
    case VGICR_ICACTIVER0:
        /* the vtimer's is in LR0, which lr_clear does not look at.
         * shortcut: only on its own frame, as ISPENDR0; Linux writes no
         * other. For another's, ask its pCPU, as lr_clear does. */
        if ((val & (1U << BOARD_VTIMER_IRQ)) != 0U && &m->vcpu[cpu] == current_vcpu())
            vgic_vtimer_clear_active(current_vcpu());
        lr_clear(m, &m->vcpu[cpu], 0U, val, true, post);
        break;
    case VGICR_ISACTIVER0:     /* its own frame only, as GICD_ISACTIVER */
        if (&m->vcpu[cpu] == current_vcpu())
            vgic_activate(0U, val & ~(1U << BOARD_VTIMER_IRQ));
        break;
    case VGICR_ICFGR0:     break;   /* SGIs RO */
    case VGICR_ICFGR1:     r->icfgr1 = val; break;
    default:
        if (off >= VGICR_IPRIORITYR_BASE && off <= VGICR_IPRIORITYR_END) {
            prio_write(&r->ipriorityr[(u32)((off - VGICR_IPRIORITYR_BASE) / 4U)], off, val,
                       size);
            post->reprio = 1U << cpu;
        }
        break;   /* else WI */
    }
}

static int vgicr_mmio_handler(struct mmio_access *acc, void *ctx)
{
    (void)ctx;

    vgic_dbg("GICR %s off=0x%lx size=%d data=0x%lx\n",
             acc->is_write ? "wr" : "rd", (unsigned long)acc->offset,
             (int)acc->size, (unsigned long)acc->data);

    /* Which VM faulted: the current vCPU's owner. */
    struct vm *m = current_vcpu()->owner;

    /* Which redistributor frame (VM-local vCPU index): offset / VGICR_STRIDE. */
    u32 cpu = (u32)(acc->offset / VGICR_STRIDE);
    if (cpu >= (u32)m->config->nr_vcpus) {
        if (!acc->is_write)
            acc->data = 0;
        return 0;
    }
    struct vgicv3_redist *r = &m->arch.vgicr[cpu];
    u64 foff = acc->offset - (u64)cpu * VGICR_STRIDE;   /* within this frame */

    bool sgi = (foff >= VGICR_SGI_OFFSET);
    u64  off = sgi ? (foff - VGICR_SGI_OFFSET) : foff;

    struct vgic_post post = { .m = m };

    spin_lock(&m->arch.vgic_lock);
    if (acc->is_write) {
        if (sgi)
            vgicr_write_sgi(m->config->vcpu_pcpu[cpu], r, off,
                            (u32)acc->data, acc->size, m, cpu, &post);
        else
            vgicr_write_rd(m, r, off, acc->data, acc->size, &post);
    } else {
        acc->data = sgi ? vgicr_read_sgi(&m->vcpu[cpu], r, off, acc->size)
                        : vgicr_read_rd(m, r, cpu, off, acc->size);
        if (sgi && (off & ~0x183ULL) == VGICR_ISPENDR0)   /* I{S,C}PENDR0, I{S,C}ACTIVER0 */
            post.asked = state_asked(m, 1U << cpu);
    }
    spin_unlock(&m->arch.vgic_lock);
    vgic_post_run(&post);
    return 0;
}

void vgicv3_mmio_init(void)
{
    int rd = 0, rr = 0;

    /* every VM gets the same two windows on its own bus. */
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        rd |= mmio_bus_register(&vm[i], BOARD_GIC_DIST_BASE, VGICD_SIZE,
                                vgicd_mmio_handler, NULL);
        rr |= mmio_bus_register(&vm[i], BOARD_GIC_RDIST_BASE, VGICR_SIZE,
                                vgicr_mmio_handler, NULL);
    }
    vits_mmio_init();
    if (rd != 0 || rr != 0)
        printk("[hv] vGICv3: bus full, registration failed (d=%d r=%d)\n",
               rd, rr);
    else
        printk("[hv] vGICv3: GICD 0x%lx/0x%lx GICR 0x%lx/0x%lx registered\n",
               (unsigned long)BOARD_GIC_DIST_BASE, (unsigned long)VGICD_SIZE,
               (unsigned long)BOARD_GIC_RDIST_BASE, (unsigned long)VGICR_SIZE);
}

u32 vgicv3_priv_enabled(const struct vm *m, u32 vcpu)
{
    const struct vgicv3_redist *r = &m->arch.vgicr[vcpu];

    if ((__atomic_load_n(&m->arch.vgicd.ctlr, __ATOMIC_RELAXED) & 0x3U) == 0U)
        return 0U;
    return __atomic_load_n(&r->isenabler0, __ATOMIC_RELAXED) &
           __atomic_load_n(&r->igroupr0, __ATOMIC_RELAXED);
}

/* can `intid` be delivered to (vmid, vcpu) now? Advisory, lock-free:
 * the shadow words are written under the VM's vgic_lock but an aligned u32 load
 * cannot tear, and a stale answer costs at most one extra delivery (pending
 * state is never dropped by this filter). GICD_CTLR (DS=1 layout):
 * EnableGrp0 (bit0) or EnableGrp1 (bit1) counts as "group 1 enabled" --
 * a guest assuming the Non-secure layout writes bit0 for Group 1 (Linux
 * writes both). */
bool vgicv3_irq_enabled(u32 vmid, u32 vcpu, u32 intid)
{
    const struct vgicv3_dist *d;
    u32 word, bit;

    if (vmid >= (u32)NR_VMS || vcpu >= (u32)VCPUS_PER_VM || intid >= 1024U)
        return false;
    word = intid / 32U;
    bit = 1U << (intid % 32U);
    if (intid < 32U)
        return (vgicv3_priv_enabled(&vm[vmid], vcpu) & bit) != 0U;
    d = &vm[vmid].arch.vgicd;
    if ((__atomic_load_n(&d->ctlr, __ATOMIC_RELAXED) & 0x3U) == 0U)
        return false;
    return (__atomic_load_n(&d->enabled[word], __ATOMIC_RELAXED) & bit) != 0U &&
           (__atomic_load_n(&d->igroupr[word], __ATOMIC_RELAXED) & bit) != 0U;
}
