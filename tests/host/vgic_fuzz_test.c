/* SPDX-License-Identifier: BSD-3-Clause */
/* The whole virtual GIC as the hypervisor builds it -- vgic.c,
 * vgic_v3_mmio.c, vgic_sgi.c, vgic_lr_place.c -- under a seeded random mix
 * of guest GICD/GICR accesses, SGIs, injections (edge, level, passthrough),
 * acknowledges, EOIs and deactivations, vtimer firings, vCPU switches,
 * blocks, CPU_OFF/ON, passthrough binds and releases, kicks, maintenance
 * interrupts and VM resets, on two VMs of two vCPUs sharing two pCPUs.
 * Only the lowest layer is modelled: each pCPU's ICH_* registers, with the
 * guest's virtual CPU interface acting on its list registers as the GIC
 * architecture says, and the physical PPIs and SPIs. VM1 also writes
 * anything anywhere; its reference model sleeps from such a write to its
 * next reset, the other checks stay on.
 *
 * Checked after every step, against a small reference model (per INTID:
 * how many times it was sent since the last discard, and whether it is
 * still owed to the guest):
 *   - ASan/UBSan: no index past an array, member arrays included;
 *   - a vINTID sits in at most one valid list register of a vCPU, and a
 *     hardware-linked one is never Active and Pending;
 *   - a guest is never delivered an interrupt more often than it was sent;
 *   - after a drain (every vCPU on and run, every kick and physical line
 *     taken, the guest acknowledging and completing everything), nothing
 *     sent and still enabled is owed, no level line is still high, nothing
 *     is left Active, no enabled passed-through line physically Active;
 *   - a pending clear another vCPU asks waits for the target's kick: what
 *     the guest there takes before it is its own, nothing after;
 *   - the maintenance interrupt does not storm: one refill ends it;
 *   - a guest access changes nothing of the other VM, and a physical SPI
 *     is touched only for the VM it is bound to (or by the release itself);
 *     a running guest's hardware-linked list register never names a line
 *     bound to another VM;
 *   - the running priority EL2 reports (ICC_RPR) is the guest's own;
 *   - after a VM reset its distributor and redistributors equal a fresh
 *     VM's (passthrough bindings and resample bits kept), its vCPUs hold
 *     no list register or pending SPI.
 * Directed cases first replay what the random mix found.
 * VGICFUZZ_SEED, VGICFUZZ_STEPS, VGICFUZZ_SEEDS: a long run (no directed
 * cases); VGICFUZZ_TRACE: every step printed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <mmio.h>
#include <board.h>
#include <virq.h>
#include "vgic.h"
#include "vgic_sgi.h"
#include "vgic_its.h"
#include "vgic_v3_mmio.h"
#include "gic_v3.h"
#include "host_test.h"
#include <arch/sysreg.h>   /* last: the shim's register file */

int tests_run, tests_failed;

#define NVM   2U
#define NVC   2U
#define NP    2U    /* the pCPUs the VMs share; the others stay idle */
#define PHYS0 64U    /* the passthrough lines: pINTIDs PHYS0 .. PHYS0 + NPHYS - 1 */
#define NPHYS 4U
#define PTV0  104U   /* ... bound to vINTIDs PTV0 .. PTV0 + 3 */
#define LVL0  96U    /* software level lines LVL0 .. LVL0 + 7; edges below */
/* 4 LRs; as many priority as preemption bits: 5 (QEMU's) or 7, by seed */
static u32 prebits;
#define VTR   (((u64)(prebits - 1U) << 29) | ((u64)(prebits - 1U) << 26) | 3ULL)
#define VMCR_VENG1 (1ULL << 1)
#define VMCR_BOOT  ((0xFFULL << 24) | VMCR_VENG1)
#define LR_ST(lr)  ((u32)((lr) >> 62))
#define LR_ID(lr)  ((u32)((lr) & ICH_LR_VINTID_MASK))
#define LR_P(lr)   ((u32)(((lr) >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL))
#define LR_PRIO(lr) ((u32)(((lr) >> ICH_LR_PRIO_SHIFT) & 0xFFULL))

struct vm vm[NR_VMS];
static const struct vm_config cfg[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .vcpu_pcpu = { 1, 0 }, .nr_vcpus = 2 },
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];

/* ---- the hardware ---------------------------------------------------- */
static struct {
    u64 sr[FZ_SR_NR];
    bool ppi_pend[32], ppi_act[32], ppi_en[32];
} pc[NR_CPUS];
static struct { bool pend, act, en; u32 route; } spi[1020];
static u32 kick;           /* pCPUs a kick is pending on */
static u32 me;             /* the pCPU this step runs on */
static bool drv;           /* the bind or release itself acts on a physical SPI */
static u32 own[1020], virt[1020];   /* passthrough table: VM id + 1, its vINTID */
static u32 drain_vm[1020], drain_gen[1020];

static u64 bad, fz_seed, fz_rng;
static bool fz_trace, draining;
static u32 fz_step;

static const char *fz_case;   /* the directed case running, else NULL */
static u32 shown;              /* failures printed for this case or seed */

static void fz_fail(const char *what, int line)
{
    bad++;
    if (shown++ >= 6U)
        return;
    if (fz_case != NULL)
        printf("FAIL %s line %d: %s\n", fz_case, line, what);
    else
        printf("FAIL seed %llu step %u line %d: %s\n", (unsigned long long)fz_seed,
               fz_step, line, what);
}
#define FZ(c) do { if (!(c)) fz_fail(#c, __LINE__); } while (0)

static u64 fz(u64 n)
{
    fz_rng ^= fz_rng << 13;
    fz_rng ^= fz_rng >> 7;
    fz_rng ^= fz_rng << 17;
    return n != 0U ? fz_rng % n : fz_rng;
}

static void on(u32 p)
{
    me = p;
    host_this_percpu = &percpu[p];
}

static u64 *live(u32 p) { return &pc[p].sr[FZ_SR_ICH_LR0_EL2]; }
static struct vcpu *cur(u32 p) { return percpu[p].cur_vcpu; }

u64 fz_sysreg_read(enum fz_sysreg r)
{
    return r == FZ_SR_ICH_VTR_EL2 ? VTR : pc[me].sr[r];
}

void fz_sysreg_write(enum fz_sysreg r, u64 v)
{
    if (r != FZ_SR_ICH_VTR_EL2)
        pc[me].sr[r] = v;
}

/* a physical SPI action: for the VM it is bound to only */
static bool phys_ok(u32 i)
{
    struct vcpu *c = current_vcpu();

    FZ(i >= 32U && i < 1020U);
    if (i < 32U || i >= 1020U)
        return false;
    FZ(drv || (c != NULL && own[i] == c->owner->id + 1U));
    return true;
}

void gic_spi_config(u32 i, bool level, u32 pcpu)
{
    (void)level;
    FZ(pcpu < NP);
    if (phys_ok(i)) {
        spi[i].route = pcpu;
        spi[i].pend = false;
        spi[i].en = true;
    }
}
void gic_spi_route(u32 i, u32 pcpu) { FZ(pcpu < NP); if (phys_ok(i)) spi[i].route = pcpu; }
void gic_spi_enable(u32 i) { if (phys_ok(i)) spi[i].en = true; }
void gic_spi_disable(u32 i) { if (phys_ok(i)) spi[i].en = false; }
void gic_spi_clear_active(u32 i) { if (phys_ok(i)) spi[i].act = false; }
void gic_spi_set_pending(u32 i) { if (phys_ok(i)) spi[i].pend = true; }
void gic_spi_clear_pending(u32 i) { if (phys_ok(i)) spi[i].pend = false; }
bool gic_spi_pending(u32 i)
{
    FZ(i >= 32U && i < 1020U);
    return i >= 32U && i < 1020U && spi[i].pend;
}
void gic_deactivate(u32 i)
{
    if (i < 32U)
        pc[me].ppi_act[i] = false;
    else if (phys_ok(i))
        spi[i].act = false;
}
void gic_priority_drop(u32 i) { (void)i; }
void gic_ppi_set_enable(u32 cpu, u32 i, bool en)
{
    FZ(cpu < NP && i >= 16U && i < 32U);
    if (cpu < NR_CPUS && i < 32U)
        pc[cpu].ppi_en[i] = en;
}
bool gic_ppi_get_active(u32 cpu, u32 i)
{
    FZ(cpu == me && i < 32U);
    return pc[me].ppi_act[i % 32U];
}
void gic_ppi_set_pending(u32 cpu, u32 i, bool p)
{
    FZ(cpu == me && i >= 16U && i < 32U);
    pc[me].ppi_pend[i % 32U] = p;
}
void gic_ppi_set_active(u32 cpu, u32 i, bool a)
{
    FZ(cpu < NR_CPUS && i >= 16U && i < 32U);
    if (cpu < NR_CPUS)
        pc[cpu].ppi_act[i % 32U] = a;
}
void gic_kick_pcpu(u32 cpu)
{
    FZ(cpu < NP);
    kick |= 1U << (cpu % NP);
}

/* ---- the rest of the hypervisor -------------------------------------- */
int printk(const char *fmt, ...) { (void)fmt; return 0; }
void cpu_arch_halt(void) { printf("FAIL: cpu_arch_halt\n"); exit(1); }
static bool vcpu_ok(const struct vcpu *v)
{
    for (u32 i = 0; i < NVM; i++)
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++)
            if (v == &vm[i].vcpu[j])
                return true;
    return false;
}
/* a blocked vCPU becomes runnable; its pCPU re-picks it without a restore */
void sched_wake(struct vcpu *v)
{
    FZ(vcpu_ok(v));
    if (v->state == VCPU_BLOCKED)
        v->state = VCPU_RUNNABLE;
}
/* VM1 has the PMU passed through */
bool vm_arch_pmu(const struct vm *m) { return m == &vm[1]; }
bool vits_present(const struct vm *m) { (void)m; return false; }
void vits_mmio_init(void) {}
void vits_vm_init(struct vm *m) { (void)m; }
u64  vits_propbaser(struct vm *m) { (void)m; FZ(0); return 0; }
void vits_set_propbaser(struct vm *m, u64 v) { (void)m; (void)v; FZ(0); }
void vits_lpis_enabled(struct vm *m) { (void)m; FZ(0); }
bool vits_lpi_enabled(struct vm *m, u32 i) { (void)m; (void)i; FZ(0); return false; }
u8   vits_lpi_prio(struct vm *m, u32 i) { (void)m; (void)i; FZ(0); return 0; }
bool vits_lpi_vcpu(struct vm *m, u32 i, u32 *v) { (void)m; (void)i; (void)v; FZ(0); return false; }
bool vits_lpi_off(struct vm *m, u32 i, u32 f, u32 *t) { (void)m; (void)i; (void)f; (void)t; FZ(0); return false; }

static mmio_handler_t gicd, gicr;
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)len; (void)ctx;
    if (base == BOARD_GIC_DIST_BASE)
        gicd = h;
    else if (base == BOARD_GIC_RDIST_BASE)
        gicr = h;
    return 0;
}

/* ---- the reference model --------------------------------------------- */
/* per VM: SPIs by INTID; per vCPU: SGIs and PPIs. cred: times sent since
 * the last discard, at most that many deliveries; due: sent and not yet
 * delivered or discarded. */
static u8   cred[NVM][1024], credl[NVM][NVC][32];
static bool due[NVM][1024], duel[NVM][NVC][32];
static bool excl[NVM][1024], excll[NVM][NVC][32];   /* made Active by hand */
static bool level[NVM][1024];      /* the virq core's line is high */
/* released since the last drain: a hardware-linked copy listed before
 * may still be delivered once if the line comes back to the same vINTID
 * (ptdev.c's drained: "an old copy there only ends that VM's own
 * interrupt early") */
static bool relisted[NVM][1024];
static bool fuzzy[NVM];            /* wrote anything anywhere since its reset */
static struct guest {
    u32 act[16], nact;             /* acknowledged, not yet EOI'd (nested) */
    u8  aprio[16];
    u32 dir[16], ndir;             /* EOI'd in EOImode 1, not yet deactivated */
} g[NVM][NVC];
static u64 n_ack, n_lost_chk, n_maint, n_kick;

static bool defer[NVM][NVC][1024];   /* a clear waiting for its kick */

static void send(u32 m, u32 id)
{
    for (u32 c = 0; c < NVC; c++) {
        if (defer[m][c][id] && !level[m][id] && cred[m][id] > 1U)
            cred[m][id] = 1U;        /* the clear came first: the copy it missed, at most */
        defer[m][c][id] = false;     /* sent after the clear: it stands */
    }
    if (cred[m][id] < 255U)
        cred[m][id]++;
    due[m][id] = true;
}

static void sendl(u32 m, u32 c, u32 id)
{
    if (defer[m][c][id] && credl[m][c][id] > 1U)
        credl[m][c][id] = 1U;        /* as send() */
    defer[m][c][id] = false;
    if (credl[m][c][id] < 255U)
        credl[m][c][id]++;
    duel[m][c][id] = true;
}

/* the dropped SGIs/PPIs of a vCPU going off or loaded afresh */
static void drop_local(u32 m, u32 c)
{
    memset(credl[m][c], 0, sizeof(credl[m][c]));
    memset(duel[m][c], 0, sizeof(duel[m][c]));
    g[m][c] = (struct guest){ 0 };
}

/* vcpu_arch_virq_raise */
static void raise_line(struct vm *m, u32 id, bool resample)
{
    struct vcpu *v = &m->vcpu[vgicd_spi_target(m, id)];

    if (resample)
        __atomic_fetch_or(&m->arch.vgicd.resample[id / 64U], 1ULL << (id % 64U),
                          __ATOMIC_RELAXED);
    if (fz_trace)
        printf("  raise vm%u id %u -> vcpu%u%s\n", m->id, id, v->vcpu_idx, resample ? " lvl" : "");
    send(m->id, id);
    vgic_inject_spi(v, id);
}

/* the virq core: a level line still high is raised again */
void virq_eoi(struct vm *m, u32 id)
{
    FZ(m == &vm[0] || m == &vm[1]);
    FZ(id >= 32U && id < 1020U);
    if (id < 1020U && level[m->id][id])
        raise_line(m, id, true);
}

/* ---- the guest's virtual CPU interface, on pCPU p -------------------- */
static bool running(u32 p)
{
    /* delivery held: the guest sits at its set/way instruction */
    return cur(p) != NULL && cur(p)->state == VCPU_RUNNING &&
           (pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_EN) != 0ULL;
}

/* the CPU interface's deactivation of `id` (EOImode 0 EOI) */
static void hw_deactivate(u32 p, u32 id)
{
    u64 *lr = live(p);
    struct vcpu *v = cur(p);

    for (u32 j = 0; j < 4U; j++) {
        if (LR_ID(lr[j]) != id || (lr[j] & ICH_LR_STATE_ACTIVE) == 0ULL)
            continue;
        lr[j] &= ~ICH_LR_STATE_ACTIVE;
        if ((lr[j] & ICH_LR_HW) != 0ULL) {
            u32 pi = LR_P(lr[j]);

            if (pi < 32U) {
                pc[p].ppi_act[pi] = false;
            } else if (pi < 1020U) {
                /* inactive, or this VM's own: never another VM's line */
                FZ(!spi[pi].act || own[pi] == 0U || own[pi] == v->owner->id + 1U);
                spi[pi].act = false;
            }
        }
        return;
    }
}

/* the group priority, and its bit in ICH_AP1R<n>_EL2 */
static u32 gprio(u32 prio) { return prio >> (8U - prebits); }

static void ap_set(u32 p, u32 prio, bool set)
{
    u64 *r = &pc[p].sr[FZ_SR_ICH_AP1R0_EL2 + gprio(prio) / 32U];

    *r = set ? *r | (1ULL << (gprio(prio) % 32U)) : *r & ~(1ULL << (gprio(prio) % 32U));
}

static bool lr_clr_asked(const struct vcpu *v, u32 id)
{
    return id < 1024U &&
           (__atomic_load_n(&v->arch.lr_clr[0][id / 32U], __ATOMIC_RELAXED) &
            (1U << (id % 32U))) != 0U;
}

static bool guest_ack(u32 p)
{
    struct vcpu *v = cur(p);
    u64 *lr = live(p);
    int best = -1;

    if (!running(p) || (pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_EN) == 0ULL ||
        (pc[p].sr[FZ_SR_ICH_VMCR_EL2] & VMCR_VENG1) == 0ULL)
        return false;
    for (u32 j = 0; j < 4U; j++)
        if (LR_ST(lr[j]) == 1U && (lr[j] & ICH_LR_GROUP1) != 0ULL &&
            (best < 0 || LR_PRIO(lr[j]) < LR_PRIO(lr[best])))
            best = (int)j;
    if (best < 0)
        return false;

    u32 m = v->owner->id, c = v->vcpu_idx;
    struct guest *gs = &g[m][c];
    u32 prio = LR_PRIO(lr[best]), id = LR_ID(lr[best]);

    if (gs->nact >= 16U || prio >= (pc[p].sr[FZ_SR_ICH_VMCR_EL2] >> 24) ||
        (gs->nact != 0U && gprio(prio) >= gprio(gs->aprio[gs->nact - 1U])))
        return false;          /* masked by priority */
    lr[best] = (lr[best] & ~(3ULL << 62)) | ICH_LR_STATE_ACTIVE;
    ap_set(p, prio, true);
    gs->act[gs->nact] = id;
    gs->aprio[gs->nact++] = (u8)prio;
    n_ack++;
    /* never delivered more often than sent */
    bool hw_stale = (lr[best] & ICH_LR_HW) != 0ULL &&
                    (id < 32U || id >= 1020U || relisted[m][id] ||
                     vgicd_spi_phys(v->owner, id) != LR_P(lr[best]));
    /* the passed-through PMU's PPI: its pending is not discarded by
     * ICPENDR0 (vgic.c, vgic_pmu_pend's ponytail) */
    if (id == BOARD_VTIMER_IRQ || fuzzy[m] || (id == BOARD_PMU_IRQ && vm_arch_pmu(v->owner))) {
        if (id < 32U)
            duel[m][c][id] = false;    /* delivered: owed no more */
        return true;
    }
    if (id < 32U) {
        FZ(credl[m][c][id] != 0U || lr_clr_asked(v, id));
        if (credl[m][c][id] != 0U)
            credl[m][c][id]--;
        duel[m][c][id] = false;
    } else if (id < 1020U) {
        if (level[m][id] && (draining || fz(2) != 0U))
            level[m][id] = false;      /* its handler quiets the device */
        FZ(cred[m][id] != 0U || lr_clr_asked(v, id) || hw_stale);
        if (cred[m][id] != 0U)
            cred[m][id]--;
        due[m][id] = false;
    } else {
        FZ(0);             /* no LPIs here */
    }
    return true;
}

static void guest_dir(u32 p, u32 k)
{
    struct guest *gs = &g[cur(p)->owner->id][cur(p)->vcpu_idx];
    u32 id = gs->dir[k];

    gs->dir[k] = gs->dir[--gs->ndir];
    on(p);
    vgic_deactivate(id);       /* the trapped ICC_DIR_EL1 */
}

static bool guest_eoi(u32 p)
{
    if (!running(p))
        return false;

    struct guest *gs = &g[cur(p)->owner->id][cur(p)->vcpu_idx];

    if (gs->nact == 0U)
        return false;
    gs->nact--;
    ap_set(p, gs->aprio[gs->nact], false);
    if ((pc[p].sr[FZ_SR_ICH_VMCR_EL2] & ICH_VMCR_VEOIM) == 0ULL)
        hw_deactivate(p, gs->act[gs->nact]);
    else if (gs->ndir < 16U)
        gs->dir[gs->ndir++] = gs->act[gs->nact];
    return true;
}

/* the maintenance interrupt's condition: an EOI-marked software slot gone
 * Invalid, or underflow requested with at most one valid slot */
static bool maint_cond(u32 p)
{
    u64 *lr = live(p);
    u32 valid = 0;
    bool eoi = false;

    if ((pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_EN) == 0ULL)
        return false;
    for (u32 j = 0; j < 4U; j++) {
        valid += LR_ST(lr[j]) != 0U;
        eoi = eoi || (LR_ST(lr[j]) == 0U && (lr[j] & ICH_LR_HW) == 0ULL &&
                      (lr[j] & ICH_LR_EOI) != 0ULL);
    }
    return eoi || ((pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_UIE) != 0ULL && valid <= 1U);
}

/* irq_handler.c's maintenance branch: one refill must end it */
static void maint(u32 p)
{
    /* a pCPU whose vCPU is off waits with IRQs masked; its load starts
     * the list afresh */
    if (cur(p) == NULL || cur(p)->state == VCPU_OFF || cur(p)->state == VCPU_ON_PENDING ||
        !maint_cond(p))
        return;
    n_maint++;
    on(p);
    vgic_flush(cur(p));
    FZ(!maint_cond(p));       /* else it storms */
}

static void switch_in(u32 p, struct vcpu *n);

/* irq_handler.c's kick branch */
/* the clears other vCPUs asked of v, applied by its kick: what it took
 * before is the guest's (an ack before the clear) */
static void apply_defer(const struct vcpu *v)
{
    u32 m = v->owner->id, c = v->vcpu_idx;

    for (u32 id = 0; id < 1020U; id++) {
        if (!defer[m][c][id])
            continue;
        defer[m][c][id] = false;
        if (id < 32U)
            credl[m][c][id] = 0U;
        else if (!level[m][id])
            cred[m][id] = 0U;
    }
}

static void kick_take(u32 p)
{
    struct vcpu *cv = cur(p);

    if ((kick & (1U << p)) == 0U)
        return;
    kick &= ~(1U << p);
    n_kick++;
    if (cv == NULL || cv->state == VCPU_OFF)
        return;
    /* ON_PENDING: the idle window's kick (irq_handler.c returns early for
     * OFF only), on the list it left live; the run loop loads it after */
    on(p);
    vgic_lr_clear_asked(cv);
    vgic_flush(cv);
    if (cv->state == VCPU_ON_PENDING)
        switch_in(p, cv);
    apply_defer(cv);
}

/* the physical SPIs the distributor would signal now, each on its route */
static bool phys_take(void)
{
    bool any = false;

    for (u32 i = PHYS0; i < PHYS0 + NPHYS; i++) {
        if (!spi[i].pend || !spi[i].en || spi[i].act)
            continue;
        any = true;
        spi[i].pend = false;
        spi[i].act = true;
        on(spi[i].route);
        if (own[i] != 0U)              /* ptdev_irq: a pulse on its line */
            raise_line(&vm[own[i] - 1U], virt[i], false);
        else                           /* not ours: drop and deactivate */
            spi[i].act = false;
    }
    return any;
}

/* irq_handler.c's PMU branch, PPI 23 firing on pCPU p: an overflow, or
 * the pending a flush handed to the physical PPI while its HW copy was
 * Active (vgic_flush), once the guest deactivated that copy. */
static bool pmu_fire(u32 p, bool overflow)
{
    struct vcpu *cv = cur(p);

    if (cv == NULL || cv->state == VCPU_OFF || cv->state == VCPU_ON_PENDING ||
        !pc[p].ppi_en[BOARD_PMU_IRQ] || pc[p].ppi_act[BOARD_PMU_IRQ] ||
        !(overflow || pc[p].ppi_pend[BOARD_PMU_IRQ]))
        return false;
    on(p);
    pc[p].ppi_pend[BOARD_PMU_IRQ] = false;
    pc[p].ppi_act[BOARD_PMU_IRQ] = true;
    if (vm_arch_pmu(cv->owner)) {
        if (overflow)       /* a hand pend was counted at its ISPENDR0 */
            sendl(cv->owner->id, cv->vcpu_idx, BOARD_PMU_IRQ);
        vgic_ppi_pend(cv, BOARD_PMU_IRQ);
    } else {
        gic_ppi_set_enable(p, BOARD_PMU_IRQ, false);
        gic_deactivate(BOARD_PMU_IRQ);
    }
    return true;
}

/* irq_handler.c's vtimer branch, PPI 27 firing on pCPU p */
static void vtimer_fire(u32 p)
{
    struct vcpu *v = cur(p);

    if (v == NULL || (v->state != VCPU_RUNNING && v->state != VCPU_BLOCKED) ||
        !pc[p].ppi_en[27] || pc[p].ppi_act[27])
        return;
    on(p);
    pc[p].ppi_pend[27] = false;
    pc[p].ppi_act[27] = true;
    v->arch.timer_ppi_pend = false;
    if (v->arch.timer_ppi_masked) {
        gic_deactivate(27);
        vgic_vtimer_apply(v, true);
    } else {
        vgic_inject_hw(v, 27, 27, vgic_prio(v, 27));
        sched_wake(v);
    }
}

/* ---- the run loop ----------------------------------------------------- */
static void boot_regs(u32 m);

/* vcpu_arch_put / block / load / resume around a switch to n on pCPU p */
static void switch_in(u32 p, struct vcpu *n)
{
    struct vcpu *o = cur(p);

    on(p);
    if (o != n && o->state == VCPU_RUNNING) {
        vgic_save(o);
        o->state = VCPU_RUNNABLE;
    } else if (o != n && o->state == VCPU_BLOCKED) {
        o->state = VCPU_RUNNABLE;     /* saved at its block */
    }
    __atomic_store_n(&percpu[p].cur_vcpu, n, __ATOMIC_SEQ_CST);
    if (n->state == VCPU_ON_PENDING) {
        vgic_init(n);
        drop_local(n->owner->id, n->vcpu_idx);
        if (vm_arch_pmu(n->owner))
            vgic_pmu_reset(n);
        vgic_restore(n);
        apply_defer(n);               /* the load blanked list and record */
        pc[p].sr[FZ_SR_ICH_VMCR_EL2] = VMCR_BOOT | (fz(2) ? ICH_VMCR_VEOIM : 0ULL);
    } else if (n->state == VCPU_RUNNABLE && n != o) {
        vgic_restore(n);              /* a woken blocker re-picked: none */
        apply_defer(n);               /* the restore applied its clears */
    }
    if (n->state != VCPU_OFF)
        n->state = VCPU_RUNNING;
}

/* the vCPU of VM m's sibling sharing pCPU p */
static struct vcpu *on_pcpu(u32 m, u32 p)
{
    for (u32 i = 0; i < NVC; i++)
        if (cfg[m].vcpu_pcpu[i] == p)
            return &vm[m].vcpu[i];
    return NULL;
}

static void cpu_on(struct vcpu *v)
{
    if (v->state != VCPU_OFF)
        return;
    v->state = VCPU_ON_PENDING;
    kick |= 1U << cfg[v->owner->id].vcpu_pcpu[v->vcpu_idx];
}

/* ---- passthrough (ptdev.c's side) ------------------------------------- */
static bool drained(u32 to, u32 phys)
{
    if (drain_vm[phys] == 0U || drain_vm[phys] == to + 1U)
        return true;

    struct vm *old = &vm[drain_vm[phys] - 1U];

    for (u32 i = 0; i < NVC; i++) {
        struct vcpu *v = &old->vcpu[i];

        if (v->state == VCPU_OFF || v->state == VCPU_ON_PENDING ||
            percpu[cfg[old->id].vcpu_pcpu[i]].cur_vcpu != v ||
            (s32)(v->pt_seen - drain_gen[phys]) >= 0)
            continue;
        return false;
    }
    return true;
}

static void pt_assign(void)
{
    u32 p = PHYS0 + (u32)fz(NPHYS), m = (u32)fz(NVM), v = PTV0 + (u32)fz(4);

    if (own[p] != 0U || vgicd_spi_phys(&vm[m], v) != 0U || !drained(m, p))
        return;
    on((u32)fz(NP));
    drv = true;
    vgicd_spi_bind(&vm[m], v, p, false);
    drv = false;
    own[p] = m + 1U;
    virt[p] = v;
    if (fz_trace)
        printf("  bind p%u vm%u v%u\n", p, m, v);
    drain_vm[p] = 0U;
}

/* ptdev.c's drop; `gone`: its VM is being torn down */
static void pt_release(u32 p, bool gone)
{
    struct vm *m = &vm[own[p] - 1U];
    u32 v = virt[p];

    drv = true;
    vgicd_spi_unbind(m, v, p);
    gic_spi_clear_active(p);
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        (void)vgic_spi_clear(&m->vcpu[i], v);
    drv = false;
    if (fz_trace)
        printf("  release p%u vm%u v%u%s\n", p, m->id, v, gone ? " gone" : "");
    own[p] = 0U;
    relisted[m->id][v] = true;
    due[m->id][v] = false;      /* a copy already listed may still come */
    if (!gone) {
        drain_vm[p] = m->id + 1U;
        drain_gen[p] = ++m->pt_gen;
        vgic_pt_settle(m, drain_gen[p]);    /* ptdev_settle */
    }
}

/* ---- guest accesses --------------------------------------------------- */
static u32 rnd_bits(void)
{
    switch (fz(4)) {
    case 0: return ~0U;
    case 1: return (u32)fz(0);
    default: return 1U << fz(32);
    }
}

/* one of the INTIDs a vCPU of m has listed (live or saved), or 0 */
static u32 listed_id(struct vm *m, u32 c)
{
    const struct vcpu *v = &m->vcpu[c];
    u32 p = cfg[m->id].vcpu_pcpu[c];
    const u64 *lr = cur(p) == v ? live(p) : v->arch.ich_lr;
    u64 e = lr[fz(4)];

    return LR_ST(e) != 0U ? LR_ID(e) : 0U;
}

/* a clear aimed at a listed SPI, if there is one */
static void aim(struct vm *m, u32 base, struct mmio_access *a)
{
    u32 id = listed_id(m, (u32)fz(NVC));

    if (id >= 32U && id < 1020U) {
        a->offset = base + 4U * (id / 32U);
        a->data = 1U << (id % 32U);
    }
}

static void aim_local(struct vm *m, u32 c, struct mmio_access *a)
{
    u32 id = c < NVC ? listed_id(m, c) : 0U;

    if (id != 0U && id < 32U)
        a->data = 1U << id;
}

static void access(u32 p, bool dist, u32 c, struct mmio_access a, bool odd);

static void mmio(u32 p, bool dist)
{
    struct vcpu *v = cur(p);
    u32 m = v->owner->id, c = 0;
    struct mmio_access a = { .size = 4, .is_write = fz(3) != 0U };
    bool odd = m == 1U && fz(4) == 0U;    /* VM1: anything, anywhere */

    if (dist) {
        u32 w = (u32)fz(4);

        switch (fz(16)) {
        case 0: a.offset = VGICD_CTLR; a.data = fz(6) != 0U ? 2U + fz(2) : fz(0x100); break;
        case 1: a.offset = VGICD_IGROUPR_BASE + 4U * w; a.data = fz(3) != 0U ? ~0U : rnd_bits(); break;
        case 2: case 3: a.offset = VGICD_ISENABLER_BASE + 4U * w; a.data = rnd_bits(); break;
        case 4: a.offset = VGICD_ICENABLER_BASE + 4U * w; a.data = 1U << fz(32); break;
        case 5: case 6: a.offset = VGICD_ISPENDR_BASE + 4U * w; a.data = rnd_bits(); break;
        case 7: a.offset = VGICD_ICPENDR_BASE + 4U * w; a.data = 1U << fz(32);
                aim(&vm[m], VGICD_ICPENDR_BASE, &a); break;
        case 8: a.offset = VGICD_ISACTIVER_BASE + 4U * w; a.data = 1U << fz(32);
                a.is_write = a.is_write && fz(4) == 0U; break;
        case 9: a.offset = VGICD_ICACTIVER_BASE + 4U * w; a.data = 1U << fz(32);
                aim(&vm[m], VGICD_ICACTIVER_BASE, &a); break;
        case 10: case 11:
            a.offset = VGICD_IPRIORITYR_BASE + fz(128);
            if (fz(2) != 0U)
                a.size = 1;
            else
                a.offset &= ~3ULL;
            a.data = fz(0);
            break;
        case 12: a.offset = VGICD_ICFGR_BASE + 4U * (u32)fz(8); a.data = fz(0); break;
        case 13: case 14:
            a.offset = VGICD_IROUTER_BASE + 8U * fz(96);
            a.data = fz(8) == 0U ? fz(0) : fz(8) == 0U ? (1ULL << 31) : fz(2);
            if (fz(2) != 0U) {
                a.size = 8;
            } else if (fz(2) != 0U) {
                a.offset += 4U;
                a.data >>= 32;
            } else {
                a.data &= 0xFFFFFFFFULL;
            }
            break;
        default: a.offset = 4U * fz(0x4000); a.is_write = false; break;
        }
    } else {
        c = (u32)fz(NVC + 1U);               /* the last: no such frame */
        u64 base = (u64)c * VGICR_STRIDE + VGICR_SGI_OFFSET;

        switch (fz(14)) {
        case 0: a.offset = (u64)c * VGICR_STRIDE + (fz(2) ? VGICR_CTLR : VGICR_WAKER);
                a.data = fz(4); break;
        case 1: a.offset = (u64)c * VGICR_STRIDE + VGICR_TYPER; a.size = 8; a.is_write = false; break;
        case 2: a.offset = base + VGICR_IGROUPR0; a.data = fz(3) != 0U ? ~0U : rnd_bits(); break;
        case 3: case 4: a.offset = base + VGICR_ISENABLER0; a.data = rnd_bits(); break;
        case 5: a.offset = base + VGICR_ICENABLER0; a.data = 1U << fz(32); break;
        case 6: case 7: a.offset = base + VGICR_ISPENDR0; a.data = rnd_bits(); break;
        case 8: a.offset = base + VGICR_ICPENDR0; a.data = 1U << fz(32);
                aim_local(&vm[m], c, &a); break;
        case 9: a.offset = base + VGICR_ISACTIVER0; a.data = 1U << fz(32);
                a.is_write = a.is_write && fz(4) == 0U; break;
        case 10: a.offset = base + VGICR_ICACTIVER0; a.data = 1U << fz(32);
                aim_local(&vm[m], c, &a); break;
        case 11: case 12:
            a.offset = base + VGICR_IPRIORITYR_BASE + fz(32);
            if (fz(2) != 0U)
                a.size = 1;
            else
                a.offset &= ~3ULL;
            a.data = fz(0);
            break;
        default: a.offset = base + VGICR_ICFGR1; a.data = fz(0); break;
        }
    }
    if (odd) {
        static const u8 sz[] = { 1, 2, 4, 8 };

        a.offset = fz(8) == 0U ? fz(0) : dist ? fz(VGICD_SIZE) : fz(VGICR_SIZE);
        a.size = sz[fz(4)];
        a.data = fz(0);
        fuzzy[m] = fuzzy[m] || a.is_write;
    }
    if (!a.is_write)
        a.data = 0;
    access(p, dist, c, a, odd);
}

/* one guest access on pCPU p, its effects on the model first: as a level
 * line a write discards may be raised again inside */
static void access(u32 p, bool dist, u32 c, struct mmio_access a, bool odd)
{
    struct vcpu *v = cur(p);
    u32 m = v->owner->id;

    /* the other vCPU, current on its pCPU or switched out: a clear of its
     * list waits for its kick or its restore (lr_clr), the guest there may
     * take the line until then */
    u32 o1 = 1U - v->vcpu_idx;
    u64 off = a.offset, d = a.data;
    bool wr = a.is_write;

    on(p);
    if (fz_trace)
        printf("  %s %s off %llx size %u data %llx%s\n", dist ? "gicd" : "gicr", wr ? "wr" : "rd",
               (unsigned long long)off, a.size, (unsigned long long)d, odd ? " odd" : "");
    if (wr && !odd) {
        if (dist) {
            u32 idx = (u32)((off & 0x7FU) / 4U);

            for (u32 b = 0; idx != 0U && b < 32U; b++) {
                u32 id = idx * 32U + b;

                if ((d & (1ULL << b)) == 0U || id >= 1020U)
                    continue;
                if (off >= VGICD_ISPENDR_BASE && off <= VGICD_ISPENDR_END) {
                    send(m, id);
                } else if (off >= VGICD_ICPENDR_BASE && off <= VGICD_ICPENDR_END &&
                           !level[m][id]) {   /* a level line still high stays pending */
                    defer[m][o1][id] = true;
                    due[m][id] = false;
                } else if (off >= VGICD_ISACTIVER_BASE && off <= VGICD_ISACTIVER_END) {
                    excl[m][id] = true;
                }
            }
        } else if (c < NVC) {
            u64 o = off - (u64)c * VGICR_STRIDE - VGICR_SGI_OFFSET;

            for (u32 b = 0; b < 32U; b++) {
                if ((d & (1ULL << b)) == 0U || b == BOARD_VTIMER_IRQ)
                    continue;
                if (o == VGICR_ISPENDR0) {
                    sendl(m, c, b);
                } else if (o == VGICR_ICPENDR0) {
                    if (c == o1)
                        defer[m][c][b] = true;
                    else
                        credl[m][c][b] = 0U;
                    duel[m][c][b] = false;
                } else if (o == VGICR_ISACTIVER0) {
                    excll[m][c][b] = true;
                }
            }
        }
    }
    (void)(dist ? gicd : gicr)(&a, NULL);
}

/* the guest's ICC_SGI1R_EL1 / ICC_SGI0R_EL1, trapped */
static void sgi(u32 p)
{
    struct vcpu *v = cur(p);
    u32 m = v->owner->id, id = (u32)fz(16);
    u64 r = ((u64)id << 24) | fz(8);
    bool g1 = fz(6) != 0U;
    u32 t = (u32)(r & 3U);

    if (fz(8) == 0U)
        r |= 1ULL << 40;          /* IRM */
    if (fz(16) == 0U)
        r |= 1ULL << (16U + fz(8));   /* Aff1: names nobody */
    if ((r & (1ULL << 40)) != 0ULL)
        t = 3U & ~(1U << v->vcpu_idx);
    else if ((r & (0xFFULL << 16)) != 0ULL)
        t = 0U;
    on(p);
    if (fz_trace)
        printf("  sgi %llx g1 %d\n", (unsigned long long)r, g1);
    for (u32 i = 0; i < NVC; i++)
        if ((t & (1U << i)) != 0U &&
            (g1 || (vm[m].arch.vgicr[i].igroupr0 & (1U << id)) == 0U))
            sendl(m, i, id);
    vgic_sgi_trap(r, g1);
}

/* ---- invariants ------------------------------------------------------- */
static bool listed(const struct vcpu *v, u32 *p)
{
    *p = cfg[v->owner->id].vcpu_pcpu[v->vcpu_idx];
    return cur(*p) == v;
}

static void check_lists(void)
{
    for (u32 m = 0; m < NVM; m++)
        for (u32 c = 0; c < NVC; c++) {
            struct vcpu *v = &vm[m].vcpu[c];
            u32 p;
            bool here = listed(v, &p);
            const u64 *lr = here ? live(p) : v->arch.ich_lr;

            if (v->state == VCPU_OFF || v->state == VCPU_ON_PENDING)
                continue;
            for (u32 j = 0; j < 4U; j++) {
                u32 id = LR_ID(lr[j]);

                if (LR_ST(lr[j]) == 0U)
                    continue;
                FZ(id < 1020U);
                FZ((lr[j] & ICH_LR_HW) == 0ULL || LR_ST(lr[j]) != 3U);
                for (u32 k = j + 1U; k < 4U; k++)
                    FZ(LR_ST(lr[k]) == 0U || LR_ID(lr[k]) != id);
                if ((lr[j] & ICH_LR_HW) != 0ULL && LR_P(lr[j]) >= 32U &&
                    LR_P(lr[j]) < 1020U && here && v->state == VCPU_RUNNING)
                    FZ(own[LR_P(lr[j])] == 0U || own[LR_P(lr[j])] == m + 1U);
                if ((LR_ST(lr[j]) & 1U) == 0U || fuzzy[m] || id == BOARD_VTIMER_IRQ ||
                    (id == BOARD_PMU_IRQ && m == 1U) ||
                    (lr[j] & ICH_LR_HW) != 0ULL || lr_clr_asked(v, id) || id >= 1020U)
                    continue;
                FZ(id < 32U ? credl[m][c][id] != 0U : cred[m][id] != 0U);
                if (fz_trace && !(id < 32U ? credl[m][c][id] != 0U : cred[m][id] != 0U))
                    printf("  lr%u vm%u.%u id %u %llx\n", j, m, c, id, (unsigned long long)lr[j]);
            }
            /* blocked with a pending vIRQ listed: a wake was lost */
            if (here && v->state == VCPU_BLOCKED)
                for (u32 j = 0; j < 4U; j++)
                    FZ((LR_ST(lr[j]) & 1U) == 0U);
            for (u32 id = 32; !fuzzy[m] && id < 1024U; id++)
                if ((v->arch.spi_pend[id / 64U] >> (id % 64U)) & 1ULL)
                {
                    FZ(id < 1020U && cred[m][id] != 0U);
                    if (fz_trace && !(id < 1020U && cred[m][id] != 0U))
                        printf("  set bit vm%u.%u id %u\n", m, c, id);
                }
        }
}

/* ICC_RPR: the running guest's own active priorities */
static void check_rpr(u32 p)
{
    struct vcpu *v = cur(p);

    if (!running(p))
        return;

    struct guest *gs = &g[v->owner->id][v->vcpu_idx];
    u32 want = 0xFFU;

    for (u32 i = 0; i < gs->nact; i++)
        want = gs->aprio[i] < want ? gprio(gs->aprio[i]) << (8U - prebits) : want;
    on(p);
    FZ(vgic_running_prio() == want);
}

/* the other VM's whole virtual GIC */
struct snap {
    struct vgicv3_dist d;
    struct vgicv3_redist r[VCPUS_PER_VM];
    u64 lr[NVC][4], pend[NVC][VGIC_SPI_WORDS], hcr[NVC];
    u32 sgi[NVC], clr[NVC][2][32];
    bool tp[NVC], tm[NVC], ta[NVC];
};

static void snap(u32 m, struct snap *s)
{
    memset(s, 0, sizeof(*s));
    s->d = vm[m].arch.vgicd;
    memcpy(s->r, vm[m].arch.vgicr, sizeof(s->r));
    for (u32 c = 0; c < NVC; c++) {
        struct vcpu_arch *a = &vm[m].vcpu[c].arch;

        memcpy(s->lr[c], a->ich_lr, sizeof(s->lr[c]));
        memcpy(s->pend[c], a->spi_pend, sizeof(s->pend[c]));
        memcpy(s->clr[c], a->lr_clr, sizeof(s->clr[c]));
        s->hcr[c] = a->ich_hcr_el2;
        s->sgi[c] = a->sgi_pending;
        s->tp[c] = a->timer_ppi_pend;
        s->tm[c] = a->timer_ppi_masked;
        s->ta[c] = a->timer_ppi_active;
    }
}

static bool full[NVM][NVC];

static void dump(u32 m, u32 id)
{
    printf("  vm%u id %u cred %u credl %u %u target %u prio %02x\n", m, id, cred[m][id],
           id < 32U ? credl[m][0][id] : 0U, id < 32U ? credl[m][1][id] : 0U,
           id < 32U ? 0U : vgicd_spi_target(&vm[m], id), vgic_prio(&vm[m].vcpu[0], id));
    for (u32 c = 0; c < NVC; c++) {
        struct vcpu *v = &vm[m].vcpu[c];
        u32 p;
        bool here = listed(v, &p);
        const u64 *lr = here ? live(p) : v->arch.ich_lr;

        printf("  vcpu%u st %d here %d pend %d sgi %x lr %llx %llx %llx %llx hcr %llx act %u\n", c,
               (int)v->state, here, (int)((v->arch.spi_pend[id / 64U] >> (id % 64U)) & 1U),
               v->arch.sgi_pending,
               (unsigned long long)lr[0], (unsigned long long)lr[1],
               (unsigned long long)lr[2], (unsigned long long)lr[3],
               (unsigned long long)(here ? pc[p].sr[FZ_SR_ICH_HCR_EL2] : v->arch.ich_hcr_el2),
               g[m][c].nact);
    }
}

/* after a drain: nothing sent and enabled is owed, nothing stuck Active */
static void check_drained(void)
{
    for (u32 m = 0; m < NVM; m++) {
        if (fuzzy[m])
            continue;
        for (u32 c = 0; c < NVC; c++) {
            struct vcpu *v = &vm[m].vcpu[c];
            u32 p;
            const u64 *lr = listed(v, &p) ? live(p) : v->arch.ich_lr;
            bool active[1024] = { false };
            u32 nact = 0U;

            for (u32 j = 0; j < 4U; j++)
                if ((LR_ST(lr[j]) & 2U) != 0U && LR_ID(lr[j]) < 1024U) {
                    u32 id = LR_ID(lr[j]);

                    active[id] = true;
                    nact += j != 0U ? 1U : 0U;
                    FZ(id == BOARD_VTIMER_IRQ || (id < 32U ? excll[m][c][id] : excl[m][id]));
                    if (fz_trace && !(id == BOARD_VTIMER_IRQ || (id < 32U ? excll[m][c][id] : excl[m][id])))
                        dump(m, id);
                }
            full[m][c] = nact == 3U;    /* lines activated by hand fill the list */
            for (u32 id = 0; id < 32U; id++) {
                if (!duel[m][c][id] || id == BOARD_VTIMER_IRQ || excll[m][c][id] || active[id] ||
                    full[m][c])
                    continue;
                n_lost_chk++;
                FZ(!vgicv3_irq_enabled(m, c, id));
                if (fz_trace && vgicv3_irq_enabled(m, c, id))
                    dump(m, id);
            }
        }
        /* a passed-through line the guest enables, left physically Active,
         * fires never again (unless lines activated by hand fill its list) */
        for (u32 i = PHYS0; i < PHYS0 + NPHYS; i++)
            if (own[i] == m + 1U && !excl[m][virt[i]] &&
                !full[m][vgicd_spi_target(&vm[m], virt[i])] &&
                vgicv3_irq_enabled(m, vgicd_spi_target(&vm[m], virt[i]), virt[i])) {
                FZ(!spi[i].act);
                if (fz_trace && spi[i].act) {
                    printf("  phys %u act, pend %d en %d, vm%u v%u\n", i, spi[i].pend, spi[i].en, m, virt[i]);
                    dump(m, virt[i]);
                }
            }
        for (u32 id = 32; id < 1020U; id++) {
            u32 t = vgicd_spi_target(&vm[m], id);

            if ((!due[m][id] && !level[m][id]) || excl[m][id] || full[m][t])
                continue;   /* a line still high is owed too */
            n_lost_chk++;
            FZ(!vgicv3_irq_enabled(m, t, id));
            if (fz_trace && vgicv3_irq_enabled(m, t, id))
                dump(m, id);
        }
    }
}

/* ---- drain and reset -------------------------------------------------- */
static void settle(u32 p)
{
    for (u32 k = 0; k < 64U; k++) {
        if (fz_trace && k > 60U)
            printf(" busy p%u k%u kick %x st %d lr %llx %llx %llx %llx nact %u\n", p, k, kick,
                   (int)cur(p)->state, (unsigned long long)live(p)[0],
                   (unsigned long long)live(p)[1], (unsigned long long)live(p)[2],
                   (unsigned long long)live(p)[3], g[cur(p)->owner->id][cur(p)->vcpu_idx].nact);
        bool any = phys_take();

        for (u32 q = 0; q < NP; q++) {
            any = any || (kick & (1U << q)) != 0U;
            kick_take(q);
            maint(q);
            any = pmu_fire(q, false) || any;
        }
        if (guest_ack(p))
            any = true;
        while (guest_eoi(p))
            any = true;
        while (running(p) && g[cur(p)->owner->id][cur(p)->vcpu_idx].ndir != 0U) {
            guest_dir(p, 0);
            any = true;
        }
        check_lists();
        if (!any) {
            if (fz_trace)
                printf(" settle p%u vm%u.%u st %d lr %llx %llx %llx %llx vmcr %llx hcr %llx\n", p,
                       cur(p)->owner->id, cur(p)->vcpu_idx, (int)cur(p)->state,
                       (unsigned long long)live(p)[0], (unsigned long long)live(p)[1],
                       (unsigned long long)live(p)[2], (unsigned long long)live(p)[3],
                       (unsigned long long)pc[p].sr[FZ_SR_ICH_VMCR_EL2],
                       (unsigned long long)pc[p].sr[FZ_SR_ICH_HCR_EL2]);
            return;
        }
    }
}

static void drain(void)
{
    draining = true;
    for (u32 m = 0; m < NVM; m++)
        for (u32 c = 0; c < NVC; c++)
            cpu_on(&vm[m].vcpu[c]);
    for (u32 r = 0; r < 4U; r++)
        for (u32 p = 0; p < NP; p++)
            for (u32 m = 0; m < NVM; m++) {
                switch_in(p, on_pcpu(m, p));
                on(p);
                vgic_deliver(cur(p), true);    /* handle_irq_exit */
                settle(p);
            }
    check_drained();
    memset(relisted, 0, sizeof(relisted));
    draining = false;
}

/* the guest's distributor and redistributor set-up, as Linux's */
static void boot_regs(u32 m)
{
    struct vcpu *v = &vm[m].vcpu[0];
    u32 p = cfg[m].vcpu_pcpu[0];
    struct vcpu *was = cur(p);
    struct mmio_access a = { .size = 4, .is_write = true };

    percpu[p].cur_vcpu = v;      /* its accesses, while it boots */
    on(p);
    a.offset = VGICD_CTLR; a.data = 2; gicd(&a, NULL);
    for (u32 w = 1; w < 4U; w++) {
        a.offset = VGICD_IGROUPR_BASE + 4U * w; a.data = ~0U; gicd(&a, NULL);
        a.offset = VGICD_ISENABLER_BASE + 4U * w; a.data = ~0U; gicd(&a, NULL);
    }
    for (u32 c = 0; c < NVC; c++) {
        a.offset = (u64)c * VGICR_STRIDE + VGICR_SGI_OFFSET + VGICR_IGROUPR0;
        a.data = ~0U; gicr(&a, NULL);
        a.offset += VGICR_ISENABLER0 - VGICR_IGROUPR0;
        a.data = ~0U; gicr(&a, NULL);
    }
    percpu[p].cur_vcpu = was;
}

static void fz_vm_reset(u32 m)
{
    struct vm *vmm = &vm[m];

    for (u32 c = 0; c < NVC; c++)
        vmm->vcpu[c].state = VCPU_OFF;           /* SYSTEM_OFF */
    for (u32 i = PHYS0; i < PHYS0 + NPHYS; i++)
        if (own[i] == m + 1U)
            pt_release(i, true);                 /* ptdev_release_vm */
    for (u32 c = 0; c < NVC; c++) {              /* vcpu_arch_destroy */
        struct vcpu *v = &vmm->vcpu[c];

        memset(v->arch.spi_pend, 0, sizeof(v->arch.spi_pend));
        memset(v->arch.ich_lr, 0, sizeof(v->arch.ich_lr));
    }
    vgic_vm_reset(vmm);
    /* no residue: as fresh, but for the hypervisor's own bindings and
     * resample bits */
    static struct vm fresh;
    fresh.config = vmm->config;
    vgic_vm_init(&fresh);
    memcpy(fresh.arch.vgicd.pt_phys, vmm->arch.vgicd.pt_phys, sizeof(fresh.arch.vgicd.pt_phys));
    memcpy(fresh.arch.vgicd.resample, vmm->arch.vgicd.resample,
           sizeof(fresh.arch.vgicd.resample));
    FZ(memcmp(&fresh.arch.vgicd, &vmm->arch.vgicd, sizeof(fresh.arch.vgicd)) == 0);
    FZ(memcmp(fresh.arch.vgicr, vmm->arch.vgicr, sizeof(fresh.arch.vgicr)) == 0);
    memset(cred[m], 0, sizeof(cred[m]));
    memset(due[m], 0, sizeof(due[m]));
    memset(excl[m], 0, sizeof(excl[m]));
    memset(defer[m], 0, sizeof(defer[m]));
    memset(excll[m], 0, sizeof(excll[m]));
    memset(level[m], 0, sizeof(level[m]));
    for (u32 c = 0; c < NVC; c++)
        drop_local(m, c);
    fuzzy[m] = false;
    boot_regs(m);
    for (u32 c = 0; c < NVC; c++)
        cpu_on(&vmm->vcpu[c]);
}

/* ---- the run ---------------------------------------------------------- */
static void setup(void)
{
    memset(vm, 0, sizeof(vm));
    memset(percpu, 0, sizeof(percpu));
    /* the physical PPI enables stay: vgic.c's vtimer_masked[] keeps the
     * last write of each from run to run */
    for (u32 p = 0; p < NR_CPUS; p++) {
        memset(pc[p].sr, 0, sizeof(pc[p].sr));
        memset(pc[p].ppi_pend, 0, sizeof(pc[p].ppi_pend));
        memset(pc[p].ppi_act, 0, sizeof(pc[p].ppi_act));
    }
    memset(relisted, 0, sizeof(relisted));
    memset(spi, 0, sizeof(spi));
    memset(own, 0, sizeof(own));
    memset(drain_vm, 0, sizeof(drain_vm));
    kick = 0;
    for (u32 p = 0; p < NP; p++)
        percpu[p].cpu_id = p;
    for (u32 m = 0; m < NVM; m++) {
        vm[m].id = m;
        vm[m].config = &cfg[m];
        for (u32 c = 0; c < (u32)VCPUS_PER_VM; c++) {
            vm[m].vcpu[c].owner = &vm[m];
            vm[m].vcpu[c].vcpu_idx = c;
        }
        vgic_vm_init(&vm[m]);
    }
    vgicv3_mmio_init();
    on(0);
    vgic_probe();
    for (u32 p = 0; p < NP; p++)
        percpu[p].cur_vcpu = on_pcpu(0, p);
    for (u32 m = 0; m < NVM; m++) {
        memset(cred[m], 0, sizeof(cred[m]));
        memset(due[m], 0, sizeof(due[m]));
        memset(excl[m], 0, sizeof(excl[m]));
        memset(defer[m], 0, sizeof(defer[m]));
        memset(excll[m], 0, sizeof(excll[m]));
        memset(level[m], 0, sizeof(level[m]));
        for (u32 c = 0; c < NVC; c++) {
            drop_local(m, c);
            vm[m].vcpu[c].state = VCPU_ON_PENDING;
        }
        fuzzy[m] = false;
        boot_regs(m);
    }
    for (u32 p = 0; p < NP; p++)
        switch_in(p, on_pcpu(0, p));
}

static void one_step(void)
{
    u32 p = (u32)fz(NP), r = (u32)fz(102);
    struct vcpu *v = cur(p);
    u32 m = v->owner->id;

    if (fz_trace)
        printf("%u: p%u r%u vm%u.%u st %d lr %llx %llx %llx %llx\n", fz_step, p, r, m,
               v->vcpu_idx, (int)v->state, (unsigned long long)live(p)[0],
               (unsigned long long)live(p)[1], (unsigned long long)live(p)[2],
               (unsigned long long)live(p)[3]);

    if (r < 22U) {                           /* the guest touches its GIC */
        if (!running(p))
            return;

        static struct snap a, b;

        snap(1U - m, &a);
        if (r < 20U)
            mmio(p, r < 12U);
        else
            sgi(p);
        snap(1U - m, &b);
        FZ(memcmp(&a, &b, sizeof(a)) == 0);
    } else if (r < 34U) {
        (void)guest_ack(p);
    } else if (r < 42U) {
        (void)guest_eoi(p);
    } else if (r < 46U) {
        if (running(p)) {
            struct guest *gs = &g[m][v->vcpu_idx];

            if (gs->ndir != 0U)
                guest_dir(p, (u32)fz(gs->ndir));
            else if (m == 1U && fz(4) == 0U)
                (on(p), vgic_deactivate((u32)fz(2048)));   /* a stray DIR */
        }
    } else if (r < 54U) {                    /* an edge SPI from a device model */
        struct vm *t = &vm[fz(NVM)];

        on(p);
        raise_line(t, 32U + (u32)fz(LVL0 - 32U), false);
    } else if (r < 58U) {                    /* a level line moves */
        u32 t = (u32)fz(NVM), id = LVL0 + (u32)fz(8);
        bool hi = fz(2) != 0U;

        on(p);
        if (hi && !level[t][id]) {
            level[t][id] = true;
            raise_line(&vm[t], id, true);
        } else if (!hi) {
            level[t][id] = false;
            due[t][id] = false;           /* a level line's pending goes with it */
        }
    } else if (r < 62U) {                    /* a passed-through device's edge */
        spi[PHYS0 + fz(NPHYS)].pend = true;
    } else if (r < 66U) {
        (void)phys_take();
    } else if (r < 70U) {
        vtimer_fire(p);
    } else if (r < 76U) {
        kick_take(p);
    } else if (r < 82U) {                    /* the scheduler */
        struct vcpu *n = on_pcpu(fz(NVM), p);

        if (n->state == VCPU_OFF)
            return;
        if (fz(3) == 0U && running(p)) {
            on(p);                           /* the guest's WFI (vmexit.c) */
            if (vgic_has_pending(v))
                return;
            v->state = VCPU_BLOCKED;
            vgic_block(v);                   /* vcpu_arch_block */
            if (vgic_spi_any(v) || v->arch.sgi_pending != 0U)
                v->state = VCPU_RUNNABLE;    /* the wake that raced the block */
            if (fz(2) != 0U)
                return;
        }
        switch_in(p, n);
    } else if (r < 84U) {
        if (running(p) && fz(2) == 0U) {     /* PSCI CPU_OFF */
            on(p);
            vgic_cpu_off();
            v->state = VCPU_OFF;
            drop_local(m, v->vcpu_idx);
            apply_defer(v);          /* its list is gone: the clears asked of it landed */
        } else {
            cpu_on(&vm[fz(NVM)].vcpu[fz(NVC)]);
        }
    } else if (r < 87U) {
        u32 i = PHYS0 + (u32)fz(NPHYS);

        if (own[i] != 0U) {
            on(p);
            pt_release(i, false);
        } else {
            pt_assign();
        }
    } else if (r < 89U) {
        /* the guest's ICC_CTLR_EL1.EOImode, between handlers */
        if (running(p) && g[m][v->vcpu_idx].nact == 0U && g[m][v->vcpu_idx].ndir == 0U)
            pc[p].sr[FZ_SR_ICH_VMCR_EL2] ^= ICH_VMCR_VEOIM;
    } else if (r < 90U) {
        if (fz(16) == 0U)
            fz_vm_reset((u32)fz(NVM));
    } else if (r < 92U) {             /* a set/way clean holds delivery (vmexit.c) */
        if (v->state == VCPU_RUNNING) {
            on(p);
            vgic_deliver(v, fz(2) != 0U);
        }
    } else if (r >= 100U) {   /* a PMU overflow (irq_handler.c) */
        (void)pmu_fire(p, true);
    } else {
        maint(p);
        check_rpr(p);
    }
}

static void run(u64 seed, u32 steps)
{
    fz_seed = seed;
    shown = 0U;
    fz_rng = seed * 0x9E3779B97F4A7C15ULL + 1U;
    prebits = (seed & 1U) != 0U ? 7U : 5U;
    setup();
    for (fz_step = 0; fz_step < steps; fz_step++) {
        one_step();
        for (u32 p = 0; p < NP; p++)
            maint(p);
        check_lists();
        if (fz_step % 1000U == 999U)
            drain();
    }
    drain();
}

/* ---- directed cases: each a sequence the random mix found ------------ */
static void begin(const char *name)
{
    fz_case = name;
    shown = 0U;
    fz_rng = 0x2545F4914F6CDD1DULL;
    prebits = 5U;
    setup();
    for (u32 p = 0; p < NP; p++)
        pc[p].sr[FZ_SR_ICH_VMCR_EL2] &= ~ICH_VMCR_VEOIM;   /* EOImode 0 */
}

static void wr(u32 p, bool dist, u64 off, u32 size, u64 data)
{
    struct mmio_access a = { .offset = off, .size = size, .is_write = true, .data = data };

    access(p, dist, dist ? 0U : (u32)(off / VGICR_STRIDE), a, false);
}

/* CPU_OFF while a level line routed to the vCPU going off is still high.
 * Active there, it is completed and raised again while that vCPU still
 * runs, so it and the edge SPI parked in its pending set go to list
 * registers the CPU_ON blanks. EOIed there with the maintenance interrupt
 * not taken yet, its completion is dropped and it is never raised again. */
static void case_cpu_off_level(bool eoi)
{
    struct vcpu *v = &vm[0].vcpu[0];

    begin(eoi ? "cpu_off_level_eoied" : "cpu_off_level_active");
    on(0);
    level[0][96] = true;
    raise_line(&vm[0], 96, true);
    FZ(guest_ack(0));
    level[0][96] = true;               /* the device not serviced yet */
    raise_line(&vm[0], 40, false);     /* masked by 96's priority */
    if (eoi)
        FZ(guest_eoi(0));              /* 96 Invalid with its EOI bit */
    on(0);
    vgic_cpu_off();
    v->state = VCPU_OFF;
    drop_local(0, 0);
    cpu_on(v);
    kick_take(0);
    drain();
    FZ(cred[0][96] == 0U && cred[0][40] == 0U && !level[0][96]);   /* delivered */
}

/* SYSTEM_OFF leaves a vCPU's live list registers (no vgic_cpu_off). A
 * clear another vCPU asks after its CPU_ON, before its load, reaches the
 * idle window's kick: that dead list is not written (the load blanks it). */
static void case_asked_dead_list(void)
{
    struct vcpu *v = &vm[0].vcpu[0];
    u64 saved[4];

    begin("asked_dead_list");
    on(0);
    raise_line(&vm[0], 40, false);                       /* listed on vCPU0 */
    v->state = VCPU_OFF;                                 /* SYSTEM_OFF's sweep */
    cpu_on(v);
    wr(1, true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 8);    /* asked of its list */
    memcpy(saved, live(0), sizeof(saved));
    on(0);
    vgic_lr_clear_asked(v);
    FZ(memcmp(saved, live(0), sizeof(saved)) == 0);
    kick_take(0);
    drain();
}

/* A clear another vCPU asks of a listed SPI waits for the kick; a flush
 * on the target's own pCPU first moves the copy to its pending set, where
 * the clear no longer finds it: the cleared SPI is delivered. */
static void case_clear_retracted(void)
{
    begin("clear_retracted");
    on(0);
    for (u32 id = 40; id < 44U; id++)
        raise_line(&vm[0], id, false);    /* 40-42 listed, 43 waits */
    wr(1, true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 8);    /* vCPU1: clear 40 */
    wr(0, true, VGICD_IPRIORITYR_BASE + 40U, 1, 0xC0);  /* 43 evicts 40 */
    kick_take(0);
    drain();
    FZ(cred[0][41] == 0U && cred[0][42] == 0U && cred[0][43] == 0U);
}

/* Clear, then set pending again, from another vCPU while the SPI is
 * listed: the target's flush merges the new pend into the listed copy,
 * then the kick applies the old clear to it, and the pend is lost. */
static void case_clear_then_set(void)
{
    begin("clear_then_set");
    on(0);
    raise_line(&vm[0], 40, false);
    wr(1, true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 8);
    wr(1, true, VGICD_ISPENDR_BASE + 4U, 4, 1U << 8);
    on(0);
    vgic_flush(&vm[0].vcpu[0]);           /* any exit on pCPU0 before the kick */
    kick_take(0);
    drain();
    FZ(!due[0][40]);                      /* delivered */
}

#define SGI_REG(c, r) ((u64)(c) * VGICR_STRIDE + VGICR_SGI_OFFSET + (r))

/* A remote clear waiting for its kick while the copy leaves the list:
 * disabled by its own vCPU (retracted), an SGI, a level line still high
 * or a passthrough SPI evicted by a priority its own vCPU lowered, or
 * handed on by its CPU_OFF. The kick then finds nothing, so the copy must
 * be cleared on its way, the level line, resampled, raised again and the
 * physical SPI deactivated. */
static void case_clear_moved(int how)
{
    static const char *const name[] = { "clear_disabled", "clear_sgi_evicted",
                                        "clear_cpu_off", "clear_level_evicted",
                                        "clear_pt_evicted" };
    bool sgi = how == 1;
    u32 id = sgi ? 1U : how == 3 ? LVL0 : how == 4 ? PTV0 : 40U;

    begin(name[how]);
    on(0);
    if (how == 1 || how >= 3) {
        if (sgi) {
            wr(0, false, SGI_REG(0, VGICR_ISPENDR0), 4, 1U << id);
        } else if (how == 3) {
            level[0][id] = true;
            raise_line(&vm[0], id, true);
        } else {
            drv = true;
            vgicd_spi_bind(&vm[0], id, PHYS0, false);
            drv = false;
            own[PHYS0] = 1U;
            virt[PHYS0] = id;
            spi[PHYS0].pend = true;
            FZ(phys_take());                                 /* its HW copy */
        }
        for (u32 i = 40; i < 43U; i++)
            raise_line(&vm[0], i, false);                    /* it, 40, 41 listed */
    } else {
        raise_line(&vm[0], id, false);                       /* listed on vCPU0 */
    }
    if (how == 2)
        wr(0, true, VGICD_IROUTER_BASE + 8U * id, 8, 1);    /* now to vCPU1 */
    if (sgi)
        wr(1, false, SGI_REG(0, VGICR_ICPENDR0), 4, 1U << id);
    else
        wr(1, true, VGICD_ICPENDR_BASE + 4U * (id / 32U), 4, 1U << (id % 32U));
    if (how == 0) {
        wr(0, true, VGICD_ICENABLER_BASE + 4U, 4, 1U << (id % 32U));
        kick_take(0);                                        /* finds it unlisted */
        wr(0, true, VGICD_ISENABLER_BASE + 4U, 4, 1U << (id % 32U));
    } else if (how == 1) {
        wr(0, false, SGI_REG(0, VGICR_IPRIORITYR_BASE + id), 1, 0xC0);   /* 42 evicts it */
        kick_take(0);
    } else if (how >= 3) {
        wr(0, true, VGICD_IPRIORITYR_BASE + id, 1, 0xC0);
        kick_take(0);
    } else {
        on(0);
        vgic_cpu_off();
        vm[0].vcpu[0].state = VCPU_OFF;
        drop_local(0, 0);
        apply_defer(&vm[0].vcpu[0]);
    }
    drain();               /* never delivered; the level line, again */
    FZ(!spi[PHYS0].act);
}

/* A clear, then a pend from another vCPU of a listed SGI: sent, or by
 * GICR_ISPENDR0. The pend withdraws the clear, as for an SPI. */
static void case_sgi_clear_then_set(bool ispendr)
{
    begin(ispendr ? "sgi_clear_then_ispendr" : "sgi_clear_then_send");
    on(0);
    wr(0, false, SGI_REG(0, VGICR_ISPENDR0), 4, 1U << 1);    /* SGI 1 listed on vCPU0 */
    wr(1, false, SGI_REG(0, VGICR_ICPENDR0), 4, 1U << 1);
    if (ispendr) {
        wr(1, false, SGI_REG(0, VGICR_ISPENDR0), 4, 1U << 1);
    } else {
        on(1);
        sendl(0, 0, 1);
        vgic_sgi_trap((1ULL << 24) | 1U, true);              /* SGI 1 to vCPU0 */
    }
    on(0);
    vgic_flush(&vm[0].vcpu[0]);
    kick_take(0);
    drain();
    FZ(!duel[0][0][1]);                                      /* delivered */
}

/* The PMU's hardware-linked PPI pushed out of the eight interrupts a flush
 * keeps: take() shifts by its whole want word (vINTID and pINTID) and puts
 * it in the SGI queue, dropping its link. */
static void case_pmu_displaced(void)
{
    struct vcpu *v = &vm[1].vcpu[0];

    begin("pmu_displaced");
    switch_in(1, v);
    wr(1, false, VGICR_SGI_OFFSET + VGICR_IPRIORITYR_BASE + BOARD_PMU_IRQ, 1, 0xC0);
    for (u32 id = 32; id < 43U; id++)
        raise_line(&vm[1], id, false);    /* 3 listed, 8 wait */
    on(1);
    vgic_ppi_pend(v, BOARD_PMU_IRQ);
    FZ((v->arch.sgi_pending & (1U << BOARD_PMU_IRQ)) == 0U);
}

/* A PMU overflow in the idle window of its sleeping vCPU, every list
 * register Active: the flush places nothing, so it does not wake. */
static void case_pmu_wakes(void)
{
    struct vcpu *v = &vm[1].vcpu[0];

    begin("pmu_wakes");
    switch_in(1, v);
    on(1);
    for (u32 j = 1; j < 4U; j++)
        live(1)[j] = ICH_LR_STATE_ACTIVE | ICH_LR_GROUP1 | (3U + j);
    v->state = VCPU_BLOCKED;
    vgic_block(v);
    FZ(v->state == VCPU_BLOCKED);
    vgic_ppi_pend(v, BOARD_PMU_IRQ);
    FZ((v->arch.spi_pend[0] & (1ULL << BOARD_PMU_IRQ)) != 0ULL);
    FZ(v->state == VCPU_RUNNABLE && "a PMU overflow that found no slot woke its vCPU");
}

/* Every flush: the SGIs and PPIs it takes are those the rule names, asked
 * one by one, as it was before the flush took all 32 at once. */
static bool old_enabled(const struct vm *m, u32 vcpu, u32 intid)
{
    const struct vgicv3_redist *r = &m->arch.vgicr[vcpu];
    u32 bit = 1U << (intid % 32U);

    if ((m->arch.vgicd.ctlr & 0x3U) == 0U)
        return false;
    return (r->isenabler0 & bit) != 0U && (r->igroupr0 & bit) != 0U;
}

static u64 n_mask, n_off;
u32 __real_vgic_sgi_take(struct vcpu *v, u32 enabled);
u32 __wrap_vgic_sgi_take(struct vcpu *v, u32 enabled)
{
    u32 old = 0;

    for (u32 i = 0; i < 32U; i++)
        old |= (u32)old_enabled(v->owner, v->vcpu_idx, i) << i;
    FZ(enabled == old);
    n_mask += old != 0U ? 1U : 0U;
    n_off += (v->owner->arch.vgicd.ctlr & 0x3U) == 0U ? 1U : 0U;
    return __real_vgic_sgi_take(v, enabled);
}

int main(void)
{
    const char *s = getenv("VGICFUZZ_SEED"), *n = getenv("VGICFUZZ_STEPS"),
               *k = getenv("VGICFUZZ_SEEDS");
    u64 seed = s != NULL ? strtoull(s, NULL, 0) : 1U;
    u32 steps = n != NULL ? (u32)strtoul(n, NULL, 0) : 20000U;
    u32 seeds = k != NULL ? (u32)strtoul(k, NULL, 0) : 4U;

    setvbuf(stdout, NULL, _IOLBF, 0);   /* lines before a sanitizer abort */
    for (u32 p = 0; p < NR_CPUS; p++)
        pc[p].ppi_en[BOARD_VTIMER_IRQ] = true;   /* gic_init's */
    fz_trace = getenv("VGICFUZZ_TRACE") != NULL;

    if (s == NULL) {
        case_cpu_off_level(false);
        case_cpu_off_level(true);
        case_asked_dead_list();
        case_clear_retracted();
        case_clear_then_set();
        for (int how = 0; how < 5; how++)
            case_clear_moved(how);
        case_sgi_clear_then_set(false);
        case_sgi_clear_then_set(true);
        case_pmu_displaced();
        case_pmu_wakes();
        fz_case = NULL;
    }
    for (u32 i = 0; i < seeds; i++)
        run(seed + i, steps);
    printf("vgic fuzz: %u seeds from %llu x %u steps: %llu acks, %llu owed checked, "
           "%llu maintenance, %llu kicks\n", seeds, (unsigned long long)seed, steps,
           (unsigned long long)n_ack, (unsigned long long)n_lost_chk,
           (unsigned long long)n_maint, (unsigned long long)n_kick);
    TEST_ASSERT(bad == 0U);
    TEST_ASSERT(n_ack > 0U && n_lost_chk > 0U && n_mask > 0U && n_off > 0U);
    printf("vgic_fuzz_test: %d run, %d failed\n", tests_run, tests_failed);
    return tests_failed != 0;
}
