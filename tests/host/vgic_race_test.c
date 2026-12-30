/* SPDX-License-Identifier: BSD-3-Clause */
/* The whole virtual GIC (vgic.c, vgic_v3_mmio.c, vgic_sgi.c,
 * vgic_lr_place.c, vgic_its.c) with the virq core and ptdev.c driven from
 * real threads, one per pCPU, under ThreadSanitizer: two VMs of two vCPUs
 * on two pCPUs, as vgic_fuzz_test lays them out, with its lowest layer --
 * each pCPU's ICH_* registers and the guest's virtual CPU interface on
 * them -- kept per thread. Each thread is its pCPU: its guest acknowledges,
 * completes and writes its GIC (enables, pends, clears, priorities, routes,
 * both redistributor frames, SGIs, and from vCPU 0 its vITS: MAPTI, MOVI,
 * DISCARD, CLEAR, INT, INV and INVALL over a rewritten configuration
 * table, SYNC, MOVALL, garbled tables), device models raise SPIs, a level
 * line and MSIs of either VM, EL2 takes the two passed-through lines (one
 * edge, one level: HW=1 list registers) routed to it, its vCPUs switch,
 * block, go off and are turned on, and the kicks other pCPUs send it are
 * taken as they come. A third thread, the Service VM, gives the two lines
 * to either VM and takes them back.
 *
 * Checked, per VM and INTID (per vCPU for SGIs), on a clock every event
 * ticks (relaxed: it orders nothing the code under test relies on):
 *   - TSan: no data race in the code under test;
 *   - an interrupt reaches only its own VM (VM m sends only its own
 *     INTIDs), never more often than it was sent;
 *   - one sent only before a clear (ICPENDR, ICPENDR0, the vCPU's CPU_OFF
 *     to its next load) is not delivered after that clear returned and
 *     the vCPU then took a kick or a restore;
 *   - after the threads stop and every vCPU is turned on, enabled and run
 *     dry: one sent after the last clear returned was delivered after it
 *     was sent (one pending bit may merge many sends into one delivery);
 *   - a vINTID sits in at most one valid list register of its pCPU;
 *   - a HW=1 list register links only its SPI's line, and its guest's EOI
 *     never deactivates a line another VM holds now;
 *   - no passed-through line sticks: none left active, a bound level line
 *     serviced, a free one disabled;
 *   - nothing routed (an SPI) or mapped (an LPI) to a running vCPU waits
 *     in the pending set of one gone off;
 *   - an LPI sent after its last DISCARD or CLEAR, and translated, is
 *     delivered; EL2 maps nothing outside the guests' RAM.
 * VGICRACE_OPS: steps per thread; VGICRACE_SEED; VGICRACE_ROUNDS: runs;
 * VGICRACE_DELAY=n: the threads sleep before one lock in n (100; 0: never);
 * VGICRACE_TRACE: the events from before the clear a stale delivery broke
 * (TSAN_OPTIONS=report_bugs=0 with it: its ring is unsynchronised);
 * VGICRACE_DIRECTED=0: the random rounds alone. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <mmio.h>
#include <board.h>
#include <virq.h>
#include <ptdev.h>
#include "vgic.h"
#include "vgic_sgi.h"
#include "vgic_its.h"
#include "vgic_v3_mmio.h"
#include "gic_v3.h"
#include "vpsci.h"
#include <arch/barrier.h>
#include <arch/psci.h>
#include "host_test.h"
#include <arch/sysreg.h>   /* last: the shim's register file */

int tests_run, tests_failed;

#define NVM   2U
#define NVC   2U
#define NP    2U
#define NVX   3U     /* rows per vCPU: setup3 gives VM 0 a third one */
#define SPI0  32U    /* VM m's edge SPIs: SPI0 + 16m .. + 15 */
#define NSPI  32U
#define VTR   ((4ULL << 29) | (4ULL << 26) | 3ULL)   /* 5 priority bits, 4 LRs */
#define VMCR_VENG1 (1ULL << 1)
#define VMCR_BOOT  ((0xFFULL << 24) | VMCR_VENG1)
#define LR_ST(lr)  ((u32)((lr) >> 62))
#define LR_ID(lr)  ((u32)((lr) & ICH_LR_VINTID_MASK))
#define LR_PRIO(lr) ((u32)(((lr) >> ICH_LR_PRIO_SHIFT) & 0xFFULL))
#define RLX __ATOMIC_RELAXED

struct vm vm[NR_VMS];
/* the guests' RAM, each its own slice of the Service VM's pages, holds
 * its vITS tables */
#define RAM    0x40000000ULL
#define RAM_SZ 0x20000ULL
#define PA     0x880000000ULL
static const struct vm_config cfg[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2, .load_order = VM_LOAD_POST_LAUNCHED,
            .mem_base = RAM, .mem_size = RAM_SZ },
    [1] = { .vcpu_pcpu = { 1, 0 }, .nr_vcpus = 2, .load_order = VM_LOAD_POST_LAUNCHED,
            .mem_base = RAM, .mem_size = RAM_SZ },
};
const struct vm_config vm_configs[NR_VMS] = { [0] = { .ram_pa = PA, .mem_size = NVM * RAM_SZ } };
struct percpu percpu[NR_CPUS];
_Thread_local struct percpu *host_this_percpu;   /* each thread its pCPU */

/* ---- the hardware: each pCPU's registers, touched by its thread only -- */
static struct { u64 sr[FZ_SR_NR]; u8 ppi_en[32], ppi_act[32], ppi_pend[32]; } pc[NR_CPUS];
static u32 kick;                   /* pCPUs a kick is pending on */
static _Thread_local u32 me;
static _Thread_local u64 rng;

static u64 bad;
static void fail(const char *what, int line)
{
    if (__atomic_fetch_add(&bad, 1, RLX) < 16U)
        printf("FAIL line %d: %s\n", line, what);
    (void)fflush(stdout);                   /* also when TSan or the alarm ends it */
}
#define FZ(c) do { if (!(c)) fail(#c, __LINE__); } while (0)

static u32 rnd(u32 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (u32)(rng % n);
}

static void on(u32 p)
{
    me = p;
    host_this_percpu = &percpu[p];
}

static u64 *live(u32 p) { return &pc[p].sr[FZ_SR_ICH_LR0_EL2]; }
static struct vcpu *cur(u32 p) { return __atomic_load_n(&percpu[p].cur_vcpu, __ATOMIC_ACQUIRE); }
static enum vcpu_state st(struct vcpu *v) { return __atomic_load_n(&v->state, __ATOMIC_ACQUIRE); }
static void set_st(struct vcpu *v, enum vcpu_state s) { __atomic_store_n(&v->state, s, __ATOMIC_RELEASE); }
static bool cas_st(struct vcpu *v, enum vcpu_state from, enum vcpu_state to)
{
    return __atomic_compare_exchange_n(&v->state, &from, to, false, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE);
}

u64 fz_sysreg_read(enum fz_sysreg r) { return r == FZ_SR_ICH_VTR_EL2 ? VTR : pc[me].sr[r]; }
static bool tracing;
static void ev(u32 code, u32 a, u32 b);
static void (*on_lr_write)(void);   /* once, at the next LR write */
static void hook_run(void (*f)(void));
void fz_sysreg_write(enum fz_sysreg r, u64 v)
{
    void (*hook)(void) = on_lr_write;

    /* a list register write: its slot, state bits, VM and vCPU; new and old vINTID */
    if (tracing && r >= FZ_SR_ICH_LR0_EL2 && r <= FZ_SR_ICH_LR0_EL2 + 3 && pc[me].sr[r] != v)
        ev(15, (u32)(r - FZ_SR_ICH_LR0_EL2) << 28 | (u32)(v >> 60) << 24 |
               (u32)percpu[me].cur_vcpu->owner->id << 8 | percpu[me].cur_vcpu->vcpu_idx,
           LR_ID(v) | (pc[me].sr[r] != 0U ? LR_ID(pc[me].sr[r]) : 0xFFFFU) << 16);
    if (r != FZ_SR_ICH_VTR_EL2)
        pc[me].sr[r] = v;
    if (hook != NULL && r >= FZ_SR_ICH_LR0_EL2 && r <= FZ_SR_ICH_LR0_EL2 + 3) {
        on_lr_write = NULL;
        hook_run(hook);
    }
}

/* What a directed case lands inside another pCPU's locked section runs on a
 * thread of its own, as that pCPU's would: the one it stopped goes on once
 * the hook is done, or waits for the vgic_lock that one holds. One not
 * done then is left to landed(). */
static struct hook { void (*f)(void); u32 p, used, done; pthread_t t; } hooks[4];
static void *hook_main(void *arg)
{
    struct hook *h = arg;

    on(h->p);
    h->f();
    __atomic_store_n(&h->done, 1U, __ATOMIC_RELEASE);
    return NULL;
}
static u32 vgic_lock_q(void)                /* VM 0's holder and waiters */
{
    const struct spinlock *l = &vm[0].arch.vgic_lock;

    return __atomic_load_n(&l->next, RLX) - __atomic_load_n(&l->owner, RLX);
}
static void hook_run(void (*f)(void))
{
    const struct timespec t = { 0, 20000 };
    u32 q = vgic_lock_q();
    struct hook *h = &hooks[0];

    while (__atomic_exchange_n(&h->used, 1U, __ATOMIC_ACQUIRE) != 0U)
        h = h == &hooks[3] ? &hooks[0] : h + 1;
    h->f = f;
    h->p = me;
    __atomic_store_n(&h->done, 0U, RLX);
    FZ(pthread_create(&h->t, NULL, hook_main, h) == 0);
    while (!__atomic_load_n(&h->done, __ATOMIC_ACQUIRE) && (q == 0U || vgic_lock_q() <= q))
        (void)nanosleep(&t, NULL);
    if (__atomic_load_n(&h->done, __ATOMIC_ACQUIRE)) {
        FZ(pthread_join(h->t, NULL) == 0);
        __atomic_store_n(&h->used, 0U, __ATOMIC_RELEASE);
    }
}

void gic_priority_drop(u32 i) { (void)i; }
/* a redistributor's PPI registers: any pCPU may write them */
static void (*on_dir)(u32 i);      /* a directed case's: after each DIR of an SPI */
void gic_deactivate(u32 i)
{
    if (i < 32U)
        __atomic_store_n(&pc[me].ppi_act[i], 0, RLX);
    else if (on_dir != NULL)
        on_dir(i);
}
static void (*on_vt_off)(void);    /* once, before a disable of PPI 27 lands */
void gic_ppi_set_enable(u32 cpu, u32 i, bool en)
{
    void (*hook)(void) = on_vt_off;

    FZ(cpu < NR_CPUS && i < 32U);      /* a third pCPU in one directed case */
    if (hook != NULL && i == BOARD_VTIMER_IRQ && !en) {
        on_vt_off = NULL;
        hook();
    }
    if (cpu < NR_CPUS && i < 32U)
        __atomic_store_n(&pc[cpu].ppi_en[i], en, RLX);
}
bool gic_ppi_get_active(u32 cpu, u32 i)
{
    FZ(cpu == me && i < 32U);
    return __atomic_load_n(&pc[me].ppi_act[i % 32U], RLX) != 0U;
}
void gic_ppi_set_pending(u32 cpu, u32 i, bool p)
{
    FZ(cpu == me && i < 32U);
    __atomic_store_n(&pc[me].ppi_pend[i % 32U], p, RLX);
}
void gic_ppi_set_active(u32 cpu, u32 i, bool a)
{
    FZ(cpu < NR_CPUS && i < 32U);
    if (cpu < NR_CPUS)
        __atomic_store_n(&pc[cpu].ppi_act[i % 32U], a, RLX);
}
/* an SGI after the sender's dsb: what it wrote before is seen by the
 * handler there */
void gic_kick_pcpu(u32 cpu)
{
    FZ(cpu < NR_CPUS);
    __atomic_fetch_or(&kick, 1U << (cpu % NR_CPUS), __ATOMIC_RELEASE);
}

int printk(const char *fmt, ...) { (void)fmt; return 0; }
void cpu_arch_halt(void) { printf("FAIL: cpu_arch_halt\n"); exit(1); }
void sched_wake(struct vcpu *v)
{
    FZ(v != NULL && v->owner != NULL);
    (void)cas_st(v, VCPU_BLOCKED, VCPU_RUNNABLE);
}
bool vm_arch_pmu(const struct vm *m) { (void)m; return false; }
static mmio_handler_t gicd, gicr, gits;
static void *its_ctx[NVM];
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)len;
    if (base == BOARD_GIC_DIST_BASE)
        gicd = h;
    else if (base == BOARD_GIC_RDIST_BASE)
        gicr = h;
    else if (base == BOARD_GIC_ITS_BASE && m->id < NVM) {
        gits = h;
        its_ctx[m->id] = ctx;
    }
    return 0;
}

/* Stage-2: each VM's RAM window to its slice. EL2 maps nothing outside. */
static u64 ram[NVM][RAM_SZ / 8U];
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    if (m->id >= NVM || gpa < RAM || gpa >= RAM + RAM_SZ)
        return -1;
    *pa = PA + m->id * RAM_SZ + (gpa - RAM);
    return 0;
}
void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    if (pa < PA || pa + len > PA + NVM * RAM_SZ) {
        FZ(!"EL2 maps outside the guests' RAM");
        return NULL;
    }
    return (u8 *)ram + (pa - PA);
}
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }

/* ---- the accounting ---------------------------------------------------- */
/* clr: the clear that returned last, its end tick << 32 | its start tick */
/* rel: the last release of a passed-through line from the VM, or an edge
 * accounted to it only after that (pw_set); lvl: a level
 * line, sent and taken as its device says (no count or clear rule); lpi:
 * an LPI, whose CLEAR and DISCARD leave a listed copy (no clear rule), ok
 * the start of its last send the vITS translated. All of it relaxed: a
 * stronger order would hide races from TSan. */
struct acct {
    u64 sends, done, last_send, last_send_end, acks, last_ack, clr, rel, ok;
    bool lvl, lpi;
};
/* the LPIs of devices 0 and 1 (four events each), translated by the vITS */
#define NDEV  3U                 /* device 2: tables its guest garbles */
#define NEV   4U
#define NLPI  (2U * NEV)
#define LPI(d, e) (VGIC_LPI_BASE + NEV * (d) + (e))
static struct acct spa[NVM][NSPI], sga[NVM][NVX][16], lpa[NVM][NLPI];
static u64 clk;
static u64 tick(void) { return __atomic_add_fetch(&clk, 1, RLX); }
static void amax(u64 *p, u64 v)
{
    u64 o = __atomic_load_n(p, RLX);

    while (o < v && !__atomic_compare_exchange_n(p, &o, v, true, RLX, RLX))
        ;
}
static struct acct *spi_acct(u32 m, u32 id) { return &spa[m][id - SPI0]; }
static bool own_spi(u32 m, u32 id) { return id >= SPI0 + 16U * m && id < SPI0 + 16U * m + 16U; }
static bool own_sgi(u32 m, u32 id) { return id >= 8U * m && id < 8U * m + 8U; }

static void send_begin(struct acct *a)
{
    __atomic_fetch_add(&a->sends, 1, RLX);
    amax(&a->last_send, tick());
}
static void send_end(struct acct *a)
{
    amax(&a->last_send_end, tick());
    __atomic_fetch_add(&a->done, 1, RLX);
}
static void clr_mark(struct acct *a, u64 start) { amax(&a->clr, tick() << 32 | start); }

/* ---- the distributor's passed-through lines, any pCPU's to write ------- */
/* line l (PHYS0 + l: 0 edge, 1 level) is bound by turns to either VM, at
 * its SPI pt_virt(m, l); VM m's software level line (the device model's,
 * resampled at EOI) is SPI0 + 16m + 13. A pending edge is the account
 * of its send (pw): taken or cleared, that send ends. */
#define PHYS0  90U
#define NPT    2U
#define VDML   13U
static u32 pt_virt(u32 m, u32 l) { return SPI0 + 16U * m + 14U + l; }
static struct acct nobody;                  /* an edge latched for no VM */
static struct pg { struct acct *pw; u8 en, act, lvl, level; u32 route; } pg[NPT];
static u8 dm_hi[NVM];                       /* the device model's level lines */
static u64 n_pt, n_pt_ack, n_pt_lvl, n_dm_lvl, n_bind, n_busy;

static struct pg *line(u32 i)
{
    FZ(i >= PHYS0 && i < PHYS0 + NPT);
    return &pg[(i - PHYS0) % NPT];
}
/* the VM line l is bound to now, NVM if none */
static u32 pt_owner(u32 l)
{
    for (u32 m = 0; m < NVM; m++)
        if (vgicd_spi_phys(&vm[m], pt_virt(m, l)) == PHYS0 + l)
            return m;
    return NVM;
}
static struct acct *pt_acct(u32 l)
{
    u32 m = pt_owner(l);

    return m < NVM ? spi_acct(m, pt_virt(m, l)) : &nobody;
}
static void pw_end(struct pg *g)
{
    struct acct *a = __atomic_exchange_n(&g->pw, NULL, RLX);

    ev(19, (u32)(g - pg), a != NULL);
    if (a != NULL)
        send_end(a);
}
/* an edge, or an ISPENDR: the newer send stands for both */
static void pw_set(u32 l)
{
    struct acct *a = pt_acct(l), *o;

    send_begin(a);
    if (pt_acct(l) != a)                    /* released since: not a's to get */
        amax(&a->rel, tick());
    ev(18, l, a == &nobody ? 0xFFU : pt_owner(l));
    o = __atomic_exchange_n(&pg[l].pw, a, RLX);
    if (o != NULL)
        send_end(o);
}
void gic_spi_config(u32 i, bool level, u32 pcpu)
{
    struct pg *g = line(i);

    __atomic_store_n(&g->en, 0, RLX);
    __atomic_store_n(&g->level, level, RLX);
    __atomic_store_n(&g->route, pcpu, RLX);
    pw_end(g);                              /* the last owner's latch */
    __atomic_store_n(&g->en, 1, RLX);
}
static void (*at_route)(void);              /* once, after a route write */
static bool stolen;                         /* a line enabled at pCPU1, VM1 current there */
void gic_spi_route(u32 i, u32 pcpu)
{
    void (*f)(void) = at_route;

    __atomic_store_n(&line(i)->route, pcpu, RLX);
    if (f != NULL) {
        at_route = NULL;
        f();
    }
}
void gic_spi_enable(u32 i)
{
    struct vcpu *c = cur(1);

    if (__atomic_load_n(&line(i)->route, RLX) == 1U && c != NULL && c->owner == &vm[1])
        __atomic_store_n(&stolen, true, RLX);
    __atomic_store_n(&line(i)->en, 1, RLX);
}
void gic_spi_disable(u32 i) { __atomic_store_n(&line(i)->en, 0, RLX); }
void gic_spi_clear_active(u32 i) { ev(22, i, 0); __atomic_store_n(&line(i)->act, 0, RLX); }
void gic_spi_set_pending(u32 i) { (void)line(i); pw_set((i - PHYS0) % NPT); }
void gic_spi_clear_pending(u32 i) { pw_end(line(i)); }
bool gic_spi_pending(u32 i)
{
    struct pg *g = line(i);

    return __atomic_load_n(&g->pw, RLX) != NULL ||
           (__atomic_load_n(&g->level, RLX) && __atomic_load_n(&g->lvl, RLX));
}

/* In phys_take's ptdev_irq, until its raise: that is accounted as a send, to
 * the VM it raises. An owner read before or after may be another one. */
static _Thread_local bool taking;

/* EL2 on pCPU p takes the lines routed there: Active, its pending (the
 * latch; a level line stays high) taken, ptdev_irq; one not bound is
 * deactivated, a bound one left for the guest's HW=1 EOI. */
static bool phys_take(u32 p)
{
    bool any = false;

    for (u32 l = 0; l < NPT; l++) {
        struct pg *g = &pg[l];
        u8 idle = 0;

        if (__atomic_load_n(&g->route, RLX) != p || !__atomic_load_n(&g->en, RLX) ||
            (__atomic_load_n(&g->pw, RLX) == NULL &&
             !(__atomic_load_n(&g->level, RLX) && __atomic_load_n(&g->lvl, RLX))) ||
            !__atomic_compare_exchange_n(&g->act, &idle, 1, false, RLX, RLX))
            continue;
        struct acct *a = __atomic_exchange_n(&g->pw, NULL, RLX);

        /* cleared meanwhile: the acknowledge reads it gone (1023) */
        if (a == NULL && !(__atomic_load_n(&g->level, RLX) && __atomic_load_n(&g->lvl, RLX))) {
            __atomic_store_n(&g->act, 0, RLX);
            continue;
        }
        __atomic_fetch_add(&n_pt, 1, RLX);
        ev(17, l, pt_owner(l));
        taking = true;                          /* the raise accounts it */
        if (!ptdev_irq(PHYS0 + l))
            __atomic_store_n(&g->act, 0, RLX);
        taking = false;
        if (a != NULL)
            send_end(a);
        any = true;
    }
    return any;
}

/* the device behind line l, or VM m's device model, raises it */
static void dev_raise(u32 l, u32 m)
{
    if (l == 0U) {
        pw_set(0);
    } else if (l == 1U) {
        __atomic_store_n(&pg[1].lvl, 1, RLX);
    } else {
        spin_lock(&vm[m].irq_lock);
        if (!__atomic_exchange_n(&dm_hi[m], 1, RLX)) {
            send_begin(spi_acct(m, SPI0 + 16U * m + VDML));
            (void)virq_set_level(&vm[m], SPI0 + 16U * m + VDML, VIRQ_SRC_DM, true);
            send_end(spi_acct(m, SPI0 + 16U * m + VDML));
        }
        spin_unlock(&vm[m].irq_lock);
    }
}

/* the arch hooks the virq core and ptdev call: guest/vm.c's */
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    return m == NULL || virq < 32U || virq > 1019U ? NULL : &m->vcpu[vgicd_spi_target(m, virq)];
}
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    if ((flags & VIRQ_RAISE_RESAMPLE) != 0U && virq < VGIC_SPI_WORDS * 64U)
        __atomic_fetch_or(&v->owner->arch.vgicd.resample[virq / 64U], 1ULL << (virq % 64U), RLX);
    if (!taking) {
        vgic_inject_spi(v, virq);
        return;
    }
    taking = false;
    send_begin(spi_acct(v->owner->id, virq));
    vgic_inject_spi(v, virq);
    send_end(spi_acct(v->owner->id, virq));
}
int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    if (phys < 32U || phys > 1019U)
        return -1;
    vgicd_spi_bind(m, virt, phys, level);
    return 0;
}
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    vgicd_spi_unbind(m, virt, phys);
    gic_spi_clear_active(phys);
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        (void)vgic_spi_clear(&m->vcpu[i], virt);
    return true;
}
void vm_arch_ptdev_settle(struct vm *m, u32 gen) { vgic_pt_settle(m, gen); }
void vm_arch_ptdev_eoi(struct vm *m, u32 phys) { (void)m; (void)phys; }
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data, u64 *pa, u32 *pd)
{
    (void)m; (void)bdf; (void)idx; (void)k; (void)addr; (void)data; (void)pa; (void)pd;
    return -1;
}
void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k) { (void)bdf; (void)idx; (void)k; }
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }
int vm_arch_inject_msi(struct vm *m, u64 a, u64 d, u64 id) { (void)m; (void)a; (void)d; (void)id; return -1; }
bool vm_is_service(const struct vm *v) { (void)v; return false; }
u64 cpu_arch_now(void) { return 0; }
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline) { (void)t; (void)pcpu; (void)deadline; }
void hv_timer_del(struct hv_timer *t) { (void)t; }

/* per vCPU, its pCPU's thread only: the last kick or restore taken (every
 * clear asked of its list before then is applied), when it went off */
static u64 seen[NVM][NVX], off_at[NVM][NVX];

/* VGICRACE_TRACE: every event in a ring, the ones from just before the
 * clear a stale delivery broke printed with it (a: VM << 8 | vCPU or
 * frame, b: INTID). Debug only: the ring itself is unsynchronised. */
static struct ev { u64 t; u32 p, code, a, b; } ring[1U << 16];
static u64 ring_n;
static void ev(u32 code, u32 a, u32 b)
{
    if (!tracing)
        return;
    u64 i = __atomic_fetch_add(&ring_n, 1, RLX) % (1U << 16);
    ring[i] = (struct ev){ tick(), me, code, a, b };
}
static void dump(u64 from)
{
    static const char *const nm[] = { "spi-clr", "spi-clr-end", "sgi-clr", "sgi-clr-end", "send",
        "send-end", "ack", "kick", "switch", "off", "on", "load", "block", "restore", "inject",
        "lr-write", "gic-op", "pt-take", "pt-pend", "pt-unpend", "pt-bind", "pt-release",
        "pt-deact" };
    u64 n = __atomic_load_n(&ring_n, RLX);

    for (u64 i = n > (1U << 16) ? n - (1U << 16) : 0U; tracing && i < n; i++) {
        struct ev *e = &ring[i % (1U << 16)];

        if (e->t + 150U >= from)
            printf("  %6llu p%u %-11s %x %x\n", (unsigned long long)e->t, e->p, nm[e->code], e->a, e->b);
    }
}
static u64 n_ack, n_kick, n_stale_tol, n_lpi, n_garb, n_its, n_msi, n_drop;

/* a delivery of `a` to vCPU (m, c) */
static void delivered(struct acct *a, u32 m, u32 c, u32 id)
{
    u64 t = tick();
    u64 n = __atomic_add_fetch(&a->acks, 1, RLX);
    u64 clr = __atomic_load_n(&a->clr, RLX);
    u64 ce = clr >> 32, cs = clr & 0xFFFFFFFFULL;

    FZ(a->lvl || n <= __atomic_load_n(&a->sends, RLX));   /* never more often than sent */
    if (!a->lvl && !a->lpi && clr != 0U && ce < seen[m][c]) {
        u64 sends = __atomic_load_n(&a->sends, RLX);
        /* every send finished before the clear began: it took them all,
         * also one a reroute was moving meanwhile. */
        if (__atomic_load_n(&a->done, RLX) == sends &&
            __atomic_load_n(&a->last_send_end, RLX) < cs)
        {
            FZ(!"delivered after its clear");   /* a stale copy */
            printf("  vm%u vcpu%u id %u: clr %llu..%llu seen %llu sends %llu/%llu last %llu..%llu at %llu\n",
                   m, c, id, (unsigned long long)cs, (unsigned long long)ce,
                   (unsigned long long)seen[m][c], (unsigned long long)sends,
                   (unsigned long long)__atomic_load_n(&a->done, RLX),
                   (unsigned long long)__atomic_load_n(&a->last_send, RLX),
                   (unsigned long long)__atomic_load_n(&a->last_send_end, RLX), (unsigned long long)t);
            dump(cs);
        }
        else
            __atomic_fetch_add(&n_stale_tol, 1, RLX);
    }
    amax(&a->last_ack, t);
    __atomic_fetch_add(&n_ack, 1, RLX);
}

/* ---- the guest's virtual CPU interface, on pCPU p (EOImode 0) --------- */
static struct guest { u32 act[16], nact; u8 aprio[16]; } g[NVM][NVX];

static bool running(u32 p)
{
    struct vcpu *v = cur(p);

    return v != NULL && st(v) == VCPU_RUNNING &&
           (pc[p].sr[FZ_SR_ICH_HCR_EL2] & ICH_HCR_EL2_EN) != 0ULL;
}

static u32 gprio(u32 prio) { return prio >> 3; }

static void ap_set(u32 p, u32 prio, bool set)
{
    u64 *r = &pc[p].sr[FZ_SR_ICH_AP1R0_EL2];

    *r = set ? *r | (1ULL << gprio(prio)) : *r & ~(1ULL << gprio(prio));
}

static bool guest_ack(u32 p)
{
    u64 *lr = live(p);
    int best = -1;

    if (!running(p) || (pc[p].sr[FZ_SR_ICH_VMCR_EL2] & VMCR_VENG1) == 0ULL)
        return false;
    for (u32 j = 0; j < 4U; j++)
        if (LR_ST(lr[j]) == 1U && (lr[j] & ICH_LR_GROUP1) != 0ULL &&
            (best < 0 || LR_PRIO(lr[j]) < LR_PRIO(lr[best])))
            best = (int)j;
    if (best < 0)
        return false;

    struct vcpu *v = cur(p);
    u32 m = v->owner->id, c = v->vcpu_idx;
    struct guest *gs = &g[m][c];
    u32 prio = LR_PRIO(lr[best]), id = LR_ID(lr[best]);

    if (gs->nact >= 16U || prio >= (pc[p].sr[FZ_SR_ICH_VMCR_EL2] >> 24) ||
        (gs->nact != 0U && gprio(prio) >= gprio(gs->aprio[gs->nact - 1U])))
        return false;
    if ((lr[best] & ICH_LR_HW) != 0ULL) {
        u32 ph = (u32)((lr[best] >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL), l = ph - PHYS0;

        /* linked only to the line of that SPI, never one bound elsewhere */
        FZ(l < NPT && id == pt_virt(m, l));
        FZ(l >= NPT || pt_owner(l) == m || pt_owner(l) == NVM);
        __atomic_fetch_add(&n_pt_ack, 1, RLX);
        if (l == 1U && pt_owner(1) == m) {      /* its driver quiets the device */
            __atomic_store_n(&pg[1].lvl, 0, RLX);
            __atomic_fetch_add(&n_pt_lvl, 1, RLX);
        }
    }
    if (id == SPI0 + 16U * m + VDML) {
        spin_lock(&vm[m].irq_lock);
        if (__atomic_exchange_n(&dm_hi[m], 0, RLX)) {
            (void)virq_set_level(&vm[m], id, VIRQ_SRC_DM, false);
            __atomic_fetch_add(&n_dm_lvl, 1, RLX);
        }
        spin_unlock(&vm[m].irq_lock);
    }
    lr[best] = (lr[best] & ~(3ULL << 62)) | ICH_LR_STATE_ACTIVE;
    ap_set(p, prio, true);
    gs->act[gs->nact] = id;
    gs->aprio[gs->nact++] = (u8)prio;
    ev(6, m << 8 | c, id);
    if (id < 16U && own_sgi(m, id))
        delivered(&sga[m][c][id], m, c, id);
    else if (id < 1020U && own_spi(m, id))
        delivered(spi_acct(m, id), m, c, id);
    else if (id >= LPI(0, 0) && id < LPI(0, 0) + NLPI)
        delivered(&lpa[m][id - LPI(0, 0)], m, c, id), __atomic_fetch_add(&n_lpi, 1, RLX);
    else if (id >= VGIC_LPI_BASE && id < VGIC_LPI_BASE + VGIC_LPI_NR)
        __atomic_fetch_add(&n_garb, 1, RLX);    /* device 2's garbled tables */
    else
        FZ(!"an INTID this VM never sent");
    return true;
}

static bool guest_eoi(u32 p)
{
    if (!running(p))
        return false;

    struct vcpu *v = cur(p);
    struct guest *gs = &g[v->owner->id][v->vcpu_idx];
    u64 *lr = live(p);

    if (gs->nact == 0U)
        return false;
    gs->nact--;
    ap_set(p, gs->aprio[gs->nact], false);
    for (u32 j = 0; j < 4U; j++)
        if (LR_ID(lr[j]) == gs->act[gs->nact] && (lr[j] & ICH_LR_STATE_ACTIVE) != 0ULL) {
            if ((lr[j] & ICH_LR_HW) != 0ULL) {  /* deactivates the physical one */
                u32 ph = (u32)((lr[j] >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL);

                /* never a line another VM holds now */
                FZ(ph < PHYS0 || ph >= PHYS0 + NPT || pt_owner(ph - PHYS0) == v->owner->id ||
                   pt_owner(ph - PHYS0) == NVM);
                if (ph >= PHYS0 && ph < PHYS0 + NPT)
                    gic_spi_clear_active(ph);
            }
            lr[j] &= ~ICH_LR_STATE_ACTIVE;
            break;
        }
    return true;
}

/* the maintenance interrupt's condition */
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

static void maint(u32 p)
{
    struct vcpu *v = cur(p);

    if (v == NULL || st(v) == VCPU_OFF || st(v) == VCPU_ON_PENDING || !maint_cond(p))
        return;
    vgic_flush(v);
    FZ(!maint_cond(p));       /* else it storms */
}

static void check_lists(u32 p)
{
    const u64 *lr = live(p);
    struct vcpu *v = cur(p);

    if (v == NULL || st(v) == VCPU_OFF || st(v) == VCPU_ON_PENDING)
        return;
    for (u32 j = 0; j < 4U; j++)
        for (u32 k = j + 1U; LR_ST(lr[j]) != 0U && k < 4U; k++)
            FZ(LR_ST(lr[k]) == 0U || LR_ID(lr[k]) != LR_ID(lr[j]));
}

/* ---- the run loop ------------------------------------------------------ */
static struct vcpu *on_pcpu(u32 m, u32 p)
{
    for (u32 i = 0; i < NVC; i++)
        if (cfg[m].vcpu_pcpu[i] == p)
            return &vm[m].vcpu[i];
    return NULL;
}

/* vcpu_arch_put / load / resume around a switch to n on pCPU p */
static void switch_in(u32 p, struct vcpu *n)
{
    struct vcpu *o = cur(p);
    u32 m = n->owner->id, c = n->vcpu_idx;

    if (o != n && st(o) == VCPU_RUNNING) {
        vgic_save(o);
        set_st(o, VCPU_RUNNABLE);
    } else if (o != n) {
        (void)cas_st(o, VCPU_BLOCKED, VCPU_RUNNABLE);   /* saved at its block */
    }
    __atomic_store_n(&percpu[p].cur_vcpu, n, __ATOMIC_SEQ_CST);
    if (st(n) == VCPU_ON_PENDING) {
        vgic_init(n);
        vgic_restore(n);
        pc[p].sr[FZ_SR_ICH_VMCR_EL2] = VMCR_BOOT;
        g[m][c] = (struct guest){ 0 };
        /* the SGIs pending on it since it went off are gone */
        for (u32 id = 8U * m; id < 8U * m + 8U; id++)
            clr_mark(&sga[m][c][id], off_at[m][c]);
        seen[m][c] = tick();
        ev(11, m << 8 | c, 0);
    } else if (o != n || st(n) == VCPU_RUNNABLE) {
        seen[m][c] = tick();
        ev(13, m << 8 | c, o != n);
        if (o != n)
            vgic_restore(n);
    }
    if (st(n) != VCPU_OFF)
        set_st(n, VCPU_RUNNING);
}

static void cpu_on(struct vcpu *v)
{
    if (cas_st(v, VCPU_OFF, VCPU_ON_PENDING))
        gic_kick_pcpu(cfg[v->owner->id].vcpu_pcpu[v->vcpu_idx]);
}

/* irq_handler.c's kick branch */
static void kick_take(u32 p)
{
    struct vcpu *v = cur(p);

    if ((__atomic_fetch_and(&kick, ~(1U << p), __ATOMIC_ACQUIRE) & (1U << p)) == 0U)
        return;
    __atomic_fetch_add(&n_kick, 1, RLX);
    if (v == NULL || st(v) == VCPU_OFF)
        return;
    seen[v->owner->id][v->vcpu_idx] = tick();
    ev(7, v->owner->id << 8 | v->vcpu_idx, 0);
    vgic_lr_clear_asked(v);
    vgic_flush(v);
    if (st(v) == VCPU_ON_PENDING)
        switch_in(p, v);
}

static void wr(bool dist, u64 off, u32 size, u64 data)
{
    struct mmio_access a = { .offset = off, .size = (u8)size, .is_write = true, .data = data };

    (void)(dist ? gicd : gicr)(&a, NULL);
}

static u32 rd(bool dist, u64 off)
{
    struct mmio_access a = { .offset = off, .size = 4, .is_write = false };

    (void)(dist ? gicd : gicr)(&a, NULL);
    return (u32)a.data;
}

static u64 sgi_frame(u32 c, u64 reg) { return (u64)c * VGICR_STRIDE + VGICR_SGI_OFFSET + reg; }

/* ---- the guests' vITS: VM m's commands come from its vCPU 0 ---------- */
#define DEVT   (RAM + 0x1000)
#define COLT   (RAM + 0x2000)
#define CMDQ   (RAM + 0x3000)
#define ITT(d) (RAM + 0x4000 + 0x100U * (d))
#define PROP   (RAM + 0x10000)      /* 8 KiB: LPIs 8192..16383 */
#define GITS_CTLR    0x0000U
#define GITS_CBASER  0x0080U
#define GITS_CWRITER 0x0088U
#define GITS_BASER0  0x0100U
#define VALID (1ULL << 63)
/* vCPU 0's thread only (boot and drain before and after the threads) */
static struct gits { u32 cw; bool mapped[2][NEV]; u8 icid[2][NEV]; } gi[NVM];

static void gw(u32 m, u64 gpa, u64 v) { __atomic_store_n(&ram[m][(gpa - RAM) / 8U], v, RLX); }
static void gw8(u32 m, u64 gpa, u8 v) { __atomic_store_n((u8 *)ram[m] + (gpa - RAM), v, RLX); }
static void its_wr(u32 m, u64 off, u64 v)
{
    struct mmio_access a = { .offset = off, .size = 8, .is_write = true, .data = v };

    (void)gits(&a, its_ctx[m]);
}
static void its_cmd(u32 m, u64 c0, u64 c1, u64 c2)
{
    u64 q = CMDQ + gi[m].cw;

    gw(m, q, c0);
    gw(m, q + 8U, c1);
    gw(m, q + 16U, c2);
    gw(m, q + 24U, 0);
    gi[m].cw = (gi[m].cw + 32U) % 0x1000U;
    its_wr(m, GITS_CWRITER, gi[m].cw);
}
#define C_MOVI(d, e, ic)   its_cmd(m, 0x01U | (u64)(d) << 32, e, ic)
#define C_INT(d, e)        its_cmd(m, 0x03U | (u64)(d) << 32, e, 0)
#define C_CLEAR(d, e)      its_cmd(m, 0x04U | (u64)(d) << 32, e, 0)
#define C_MAPTI(d, e, ic)  its_cmd(m, 0x0AU | (u64)(d) << 32, (u64)LPI(d, e) << 32 | (e), ic)
#define C_INV(d, e)        its_cmd(m, 0x0CU | (u64)(d) << 32, e, 0)
#define C_DISCARD(d, e)    its_cmd(m, 0x0FU | (u64)(d) << 32, e, 0)

/* the guest's LPI boot: configuration table, EnableLPIs on both
 * redistributors, the vITS tables and queue, devices 0-2 and both
 * collections mapped, every event of 0 and 1 to collection e % 2 */
static void its_boot(u32 m)
{
    for (u32 i = 0; i < NLPI + 64U; i++)
        gw8(m, PROP + i, 0xA1);
    for (u32 c = 0; c < NVC; c++)
        wr(false, (u64)c * VGICR_STRIDE + VGICR_PROPBASER, 8, PROP | 13U);
    for (u32 c = 0; c < NVC; c++)
        wr(false, (u64)c * VGICR_STRIDE + VGICR_CTLR, 4, 1);
    its_wr(m, GITS_BASER0, VALID | DEVT);
    its_wr(m, GITS_BASER0 + 8U, VALID | COLT);
    its_wr(m, GITS_CBASER, VALID | CMDQ);
    its_wr(m, GITS_CTLR, 1);
    for (u32 d = 0; d < NDEV; d++)
        its_cmd(m, 0x08U | (u64)d << 32, 1, VALID | ITT(d));          /* MAPD, 4 events */
    for (u32 c = 0; c < NVC; c++)
        its_cmd(m, 0x09U, 0, VALID | (u64)c << 16 | c);               /* MAPC */
    for (u32 d = 0; d < 2U; d++)
        for (u32 e = 0; e < NEV; e++) {
            C_MAPTI(d, e, e % 2U);
            gi[m].mapped[d][e] = true;
            gi[m].icid[d][e] = (u8)(e % 2U);
        }
}

/* VM m's vCPU 0 runs one vITS command, or rewrites its tables */
static void its_op(u32 m)
{
    static const u8 prios[] = { 0x00, 0x40, 0x80, 0xA0 };
    u32 d = rnd(2), e = rnd(NEV);
    struct acct *a = &lpa[m][NEV * d + e];
    bool mp = gi[m].mapped[d][e];
    u64 t;

    __atomic_fetch_add(&n_its, 1, RLX);
    switch (rnd(11)) {
    case 0:
        if (mp) {
            t = tick();
            send_begin(a);
            C_INT(d, e);
            send_end(a);
            amax(&a->ok, t);
        }
        break;
    case 1:
        if (mp) {
            gi[m].icid[d][e] = (u8)rnd(NVC);
            C_MOVI(d, e, gi[m].icid[d][e]);
        }
        break;
    case 2:
        if (mp) {
            t = tick();
            C_DISCARD(d, e);
            clr_mark(a, t);
            gi[m].mapped[d][e] = false;
        }
        break;
    case 3:
        if (!mp) {
            gi[m].icid[d][e] = (u8)rnd(NVC);
            C_MAPTI(d, e, gi[m].icid[d][e]);
            gi[m].mapped[d][e] = true;
        }
        break;
    case 4:
        t = tick();
        C_CLEAR(d, e);
        clr_mark(a, t);
        break;
    case 5:                     /* a new priority or enable, then INV */
        gw8(m, PROP + NEV * d + e, (u8)(prios[rnd(4)] | (rnd(6) != 0U)));
        C_INV(d, e);
        break;
    case 6:
        gw8(m, PROP + NEV * d + e, (u8)(prios[rnd(4)] | (rnd(6) != 0U)));
        its_cmd(m, 0x0DU, 0, rnd(NVC));                              /* INVALL */
        break;
    case 7:                     /* only rewritten: the cached one stays */
        gw8(m, PROP + NEV * d + e, (u8)(prios[rnd(4)] | 1U));
        break;
    case 8:
        its_cmd(m, 0x05U, 0, (u64)rnd(NVC) << 16);                   /* SYNC */
        its_cmd(m, 0x0EU, 0, (u64)rnd(NVC) << 16 | rnd(NVC) << 16);  /* MOVALL: not done */
        break;
    case 9: {                   /* device 2's entries: anything */
        u64 g = (u64)rnd(0x7FFFFFFF) << 33 ^ (u64)rnd(0x7FFFFFFF) << 2 ^ rnd(4);

        if (rnd(2) != 0U)
            gw(m, DEVT + 16U, rnd(2) != 0U ? g : VALID | (RAM + 0x100U * (0x50U + rnd(0x1A0))) | rnd(32));
        else
            gw(m, ITT(2) + 8U * rnd(NEV), rnd(2) != 0U ? g : VALID | (u64)rnd(4) << 32 |
               (LPI(0, 0) + NLPI + rnd(64)));
        break;
    }
    default:                    /* a table address while enabled: ignored */
        its_wr(m, GITS_BASER0 + 8U * rnd(2), VALID | (RAM + RAM_SZ + 0x1000U * rnd(16)));
        break;
    }
}

/* a device's MSI to VM t, as HC_VM_INJECT_MSI or a passed-through
 * function's LPI: under its irq_lock */
static void msi_send(u32 t)
{
    u32 d = rnd(NDEV), e = rnd(NEV);
    struct acct *a = d < 2U ? &lpa[t][NEV * d + e] : &nobody;
    u64 s0 = tick();
    int rc;

    spin_lock(&vm[t].irq_lock);
    send_begin(a);
    rc = vits_inject_msi(&vm[t], BOARD_GIC_ITS_BASE + GITS_TRANSLATER, e, d);
    send_end(a);
    spin_unlock(&vm[t].irq_lock);
    FZ(rc == 0 || rc == VITS_ENODEV);
    if (rc == 0)
        amax(&a->ok, s0);
    __atomic_fetch_add(rc == 0 ? &n_msi : &n_drop, 1, RLX);
}

/* the guest clears its SPI `id`, or routes it to its vCPU c */
static void clear_spi(u32 m, u32 id)
{
    struct acct *a = spi_acct(m, id);
    u64 t = tick();

    wr(true, VGICD_ICPENDR_BASE + 4U * (id / 32U), 4, 1ULL << (id % 32U));
    clr_mark(a, t);
}
static void reroute(u32 m, u32 id, u32 c)
{
    FZ(own_spi(m, id));
    wr(true, VGICD_IROUTER_BASE + 8U * (id - 32U), 8, c);
}

/* the guest on pCPU p writes its GIC */
static void guest_gic(u32 p)
{
    struct vcpu *v = cur(p);
    u32 m = v->owner->id, f = rnd(NVC), c0 = v->vcpu_idx;
    u32 id = SPI0 + 16U * m + rnd(16), s = 8U * m + rnd(8);
    u64 w = 4U * (id / 32U), t;
    static const u8 prios[] = { 0x00, 0x40, 0x80, 0xA0 };

    u32 op = rnd(22);

    if (op >= 18U && c0 == 0U) {
        its_op(m);
        return;
    }

    ev(16, m << 8 | op, op >= 8U && op <= 11U ? s | f << 8 : id);
    switch (op) {
    case 0: case 1:
        send_begin(spi_acct(m, id));
        ev(4, m << 8 | 9, id);
        wr(true, VGICD_ISPENDR_BASE + w, 4, 1ULL << (id % 32U));
        send_end(spi_acct(m, id));
        break;
    case 2: case 3:
        ev(0, m << 8 | c0, id);
        clear_spi(m, id);
        ev(1, m << 8 | c0, id);
        break;
    case 4: wr(true, VGICD_ISENABLER_BASE + w, 4, 1ULL << (id % 32U)); break;
    case 5: if (rnd(4) == 0U) wr(true, VGICD_ICENABLER_BASE + w, 4, 1ULL << (id % 32U)); break;
    case 6: wr(true, VGICD_IPRIORITYR_BASE + id, 1, prios[rnd(4)]); break;
    case 7: reroute(m, id, rnd(NVC)); break;
    case 8:
        send_begin(&sga[m][f][s]);
        ev(4, m << 8 | f, s);
        wr(false, sgi_frame(f, VGICR_ISPENDR0), 4, 1ULL << s);
        send_end(&sga[m][f][s]);
        break;
    case 9:
        t = tick();
        ev(2, m << 8 | f, s);
        wr(false, sgi_frame(f, VGICR_ICPENDR0), 4, 1ULL << s);
        clr_mark(&sga[m][f][s], t);
        ev(3, m << 8 | f, s);
        break;
    case 10: wr(false, sgi_frame(f, VGICR_IPRIORITYR_BASE) + s, 1, prios[rnd(4)]); break;
    case 11:
        if (rnd(4) == 0U)
            wr(false, sgi_frame(f, VGICR_ICENABLER0), 4, 1ULL << s);
        else
            wr(false, sgi_frame(f, VGICR_ISENABLER0), 4, 1ULL << s);
        break;
    /* state reads (each vCPU's list, live or saved) and ICACTIVER */
    case 12: (void)rd(true, VGICD_ISPENDR_BASE + w); break;
    case 13: (void)rd(true, VGICD_ISACTIVER_BASE + w); break;
    case 14: (void)rd(false, sgi_frame(f, rnd(2) != 0U ? VGICR_ISPENDR0 : VGICR_ISACTIVER0)); break;
    case 15:
        if (rnd(4) != 0U)
            break;
        if (rnd(2) != 0U)
            wr(true, VGICD_ICACTIVER_BASE + w, 4, 1ULL << (id % 32U));
        else
            wr(false, sgi_frame(f, VGICR_ICACTIVER0), 4, 1ULL << s);
        break;
    default: {                      /* ICC_SGI1R_EL1: a target list */
        u32 tl = 1U + rnd(3);

        for (u32 i = 0; i < NVC; i++)
            if ((tl & (1U << i)) != 0U)
                send_begin(&sga[m][i][s]);
        ev(4, m << 8 | tl << 4 | 8, s);
        vgic_sgi_trap(((u64)s << 24) | tl, true);
        for (u32 i = 0; i < NVC; i++)
            if ((tl & (1U << i)) != 0U)
                send_end(&sga[m][i][s]);
        break;
    }
    }
}

static void step(u32 p)
{
    struct vcpu *v = cur(p);
    u32 r = rnd(100), m = v->owner->id;

    kick_take(p);
    (void)phys_take(p);
    maint(p);
    if (r < 30U) {
        if (running(p))
            guest_gic(p);
    } else if (r < 45U) {
        (void)guest_ack(p);
    } else if (r < 58U) {
        (void)guest_eoi(p);
    } else if (r < 66U) {                    /* a device model's edge SPI */
        u32 t = rnd(NVM), id = SPI0 + 16U * t + rnd(VDML);
        struct acct *a = spi_acct(t, id);

        send_begin(a);
        ev(14, t << 8 | vgicd_spi_target(&vm[t], id), id);
        vgic_inject_spi(&vm[t].vcpu[vgicd_spi_target(&vm[t], id)], id);
        send_end(a);
    } else if (r < 72U) {                    /* a device's line or MSI */
        if (rnd(2) != 0U)
            dev_raise(rnd(3), rnd(NVM));
        else
            msi_send(rnd(NVM));
    } else if (r < 82U) {                    /* the scheduler */
        struct vcpu *n = on_pcpu(rnd(NVM), p);

        if (st(n) == VCPU_OFF)
            return;
        if (rnd(3) == 0U && running(p)) {    /* the guest's WFI */
            if (vgic_has_pending(v))
                return;
            set_st(v, VCPU_BLOCKED);
            ev(12, m << 8 | v->vcpu_idx, 0);
            vgic_block(v);
            if (vgic_spi_any(v))
                (void)cas_st(v, VCPU_BLOCKED, VCPU_RUNNABLE);   /* the wake that raced it */
            if (rnd(2) != 0U)
                return;
        }
        switch_in(p, n);
    } else if (r < 85U) {
        if (running(p) && rnd(2) == 0U) {    /* PSCI CPU_OFF */
            off_at[m][v->vcpu_idx] = tick();
            ev(9, m << 8 | v->vcpu_idx, 0);
            vgic_cpu_off();
            set_st(v, VCPU_OFF);
            g[m][v->vcpu_idx] = (struct guest){ 0 };
        } else {
            cpu_on(&vm[rnd(NVM)].vcpu[rnd(NVC)]);
        }
    }
    check_lists(p);
}

static u32 ops, stop, delay;
static u64 seed, steps;

/* Every spin_lock, before it: the lock's address, for one the test cannot
 * name, and in the random rounds' threads now and then a sleep of 20 us (70
 * with the timer slack), so that the others run whole operations in the gap
 * between two locked sections. jrng 0: a thread that never sleeps. */
static _Thread_local u32 *lock_last, *spi_held;
static _Thread_local u32 *lock_set[64], lock_sets;     /* the first ones since lock_sets = 0 */
static _Thread_local u64 jrng;
static void (*on_any_lock)(void);         /* once, at the any_left'th lock from now */
static u32 any_left;
static bool is_spi_lock(const u32 *p)
{
    for (u32 i = 0; i < NVM * (u32)VCPUS_PER_VM; i++)
        if (p == &vm[i / (u32)VCPUS_PER_VM].vcpu[i % (u32)VCPUS_PER_VM].arch.spi_lock.next)
            return true;
    return false;
}
void race_lock_seen(u32 *p)
{
    const struct timespec t = { 0, 20000 };
    void (*f)(void) = __atomic_load_n(&on_any_lock, RLX);

    if (f != NULL && any_left-- == 0U) {
        __atomic_store_n(&on_any_lock, NULL, RLX);
        f();
    }
    lock_last = p;
    if (lock_sets < 64U)
        lock_set[lock_sets++] = p;
    if (spi_held != NULL)                   /* the innermost lock: no order to keep, no self-deadlock */
        fail("a lock taken under a vCPU's spi_lock", __LINE__);
    if (is_spi_lock(p))
        spi_held = p;
    if (jrng == 0ULL || delay == 0U)
        return;
    jrng ^= jrng << 13;
    jrng ^= jrng >> 7;
    jrng ^= jrng << 17;
    if (jrng % delay == 0ULL)
        (void)nanosleep(&t, NULL);
}

/* pCPU 2, the Service VM: gives each passed-through line to either VM and
 * takes it back (HC_PTDEV_ASSIGN / RELEASE on running guests); refused
 * while the last owner's vCPUs have not checked, it settles them. */
static void *service_main(void *arg)
{
    (void)arg;
    on(2);
    rng = seed * 0x9E3779B97F4A7C15ULL + 7U;
    jrng = ~rng;
    while (!__atomic_load_n(&stop, RLX)) {
        u32 l = rnd(NPT), m = pt_owner(l), t = rnd(NVM);
        bool give = m == NVM;

        if (m < NVM) {
            ev(21, l, m);
            FZ(ptdev_release(&vm[m], PHYS0 + l) == 0);
            amax(&spi_acct(m, pt_virt(m, l))->rel, tick());
            give = rnd(2) != 0U;                /* or at once to the other VM */
            t = m ^ 1U;
        }
        if (give) {
            int rc = ptdev_assign(&vm[t], PHYS0 + l, pt_virt(t, l), l == 1U);

            ev(20, l, (u32)rc << 8 | t);
            FZ(rc == 0 || rc == PTDEV_EBUSY);
            __atomic_fetch_add(rc == 0 ? &n_bind : &n_busy, 1, RLX);
            if (rc != 0)
                ptdev_settle(PHYS0 + l);
        }
        /* the guests run a while: pCPU 0 some steps */
        u64 until = __atomic_load_n(&steps, RLX) + 20U + rnd(400);

        while (__atomic_load_n(&steps, RLX) < until && !__atomic_load_n(&stop, RLX))
            ;
    }
    return NULL;
}

static void *pcpu_main(void *arg)
{
    u32 p = (u32)(uintptr_t)arg;

    on(p);
    rng = seed * 0x9E3779B97F4A7C15ULL + p + 1U;
    jrng = ~rng;
    for (u32 i = 0; i < ops; i++) {
        step(p);
        if (p == 0U)
            __atomic_fetch_add(&steps, 1, RLX);
    }
    return NULL;
}

/* VM m's guest boot: groups and enables, as vgic_fuzz_test's boot_regs */
static void boot_regs(u32 m)
{
    struct vcpu *was = percpu[0].cur_vcpu;

    percpu[0].cur_vcpu = on_pcpu(m, 0);
    on(0);
    wr(true, VGICD_CTLR, 4, 2);
    for (u32 w = 1; w < 4U; w++) {
        wr(true, VGICD_IGROUPR_BASE + 4U * w, 4, ~0U);
        wr(true, VGICD_ISENABLER_BASE + 4U * w, 4, ~0U);
    }
    for (u32 c = 0; c < NVC; c++) {
        wr(false, sgi_frame(c, VGICR_IGROUPR0), 4, ~0U);
        wr(false, sgi_frame(c, VGICR_ISENABLER0), 4, ~0U);
    }
    if (vits_present(&vm[m]))
        its_boot(m);
    percpu[0].cur_vcpu = was;
}

static void setup(void)
{
    memset(vm, 0, sizeof(vm));
    memset(percpu, 0, sizeof(percpu));
    memset(pc, 0, sizeof(pc));
    memset(spa, 0, sizeof(spa));
    memset(sga, 0, sizeof(sga));
    memset(seen, 0, sizeof(seen));
    memset(off_at, 0, sizeof(off_at));
    memset(g, 0, sizeof(g));
    memset(pg, 0, sizeof(pg));
    memset(ram, 0, sizeof(ram));
    memset(gi, 0, sizeof(gi));
    memset(lpa, 0, sizeof(lpa));
    memset(dm_hi, 0, sizeof(dm_hi));
    kick = 0;
    for (u32 p = 0; p < NP + 1U; p++)
        percpu[p].cpu_id = p;
    for (u32 m = 0; m < NVM; m++) {
        vm[m].id = m;
        vm[m].config = &cfg[m];
        for (u32 c = 0; c < (u32)VCPUS_PER_VM; c++) {
            vm[m].vcpu[c].owner = &vm[m];
            vm[m].vcpu[c].vcpu_idx = c;
        }
        vgic_vm_init(&vm[m]);
        virq_init(&vm[m]);
        spi_acct(m, SPI0 + 16U * m + VDML)->lvl = true;
        spi_acct(m, pt_virt(m, 1))->lvl = true;
        for (u32 i = 0; i < NLPI; i++)
            lpa[m][i].lpi = true;
    }
    vgicv3_mmio_init();
    on(0);
    vgic_probe();
    for (u32 p = 0; p < NP; p++)
        percpu[p].cur_vcpu = on_pcpu(0, p);
    for (u32 m = 0; m < NVM; m++) {
        for (u32 c = 0; c < NVC; c++)
            vm[m].vcpu[c].state = VCPU_ON_PENDING;
        boot_regs(m);
    }
    for (u32 p = 0; p < NP; p++) {
        on(p);
        switch_in(p, on_pcpu(0, p));
    }
}

/* every vCPU on, every line enabled, every vCPU run until nothing is left */
static void drain(void)
{
    for (u32 m = 0; m < NVM; m++)
        for (u32 c = 0; c < NVC; c++)
            cpu_on(&vm[m].vcpu[c]);
    for (u32 round = 0; round < 64U; round++) {
        bool any = false;

        for (u32 p = 0; p < NP; p++) {
            on(p);
            for (u32 m = 0; m < NVM; m++) {
                struct vcpu *n = on_pcpu(m, p);

                switch_in(p, n);
                kick_take(p);
                if (round == 0U) {
                    wr(true, VGICD_ISENABLER_BASE + 4U, 4, ~0U);
                    wr(false, sgi_frame(n->vcpu_idx, VGICR_ISENABLER0), 4, ~0U);
                }
                if (round == 0U && n->vcpu_idx == 0U) {     /* every LPI enabled */
                    for (u32 i = 0; i < NLPI; i++)
                        gw8(m, PROP + i, 0xA1);
                    its_cmd(m, 0x0DU, 0, 0);
                }
                while (guest_eoi(p))
                    any = true;
                any = phys_take(p) || any;
                maint(p);
                while (guest_ack(p)) {
                    any = true;
                    (void)guest_eoi(p);
                    maint(p);
                }
            }
        }
        if (!any && __atomic_load_n(&kick, RLX) == 0U && round > 2U)
            break;
    }
}

static void lost_check(struct acct *a, const char *what, u32 m, u32 c, u32 id)
{
    u64 ce = a->clr >> 32 > a->rel ? a->clr >> 32 : a->rel;
    u64 last = a->lpi ? a->ok : a->last_send;

    if (!a->lvl && a->sends != 0U && last > ce && a->last_ack < last) {
        fail("sent after its last clear, never delivered", __LINE__);
        printf("  %s vm%u vcpu%u id %u: sends %llu acks %llu\n", what, m, c, id,
               (unsigned long long)a->sends, (unsigned long long)a->acks);
        if (getenv("VGICRACE_DBG") != NULL && id >= VGIC_LPI_BASE) {
            u32 n = id - VGIC_LPI_BASE, i = id - LPI(0, 0);

            printf("  cfg %x mapped %u icid %u\n", vm[m].arch.its.lpi_cfg[n],
                   gi[m].mapped[i / NEV][i % NEV], gi[m].icid[i / NEV][i % NEV]);
            for (u32 k = 0; k < NVC; k++)
                printf("  vcpu%u st %d pend %u to %u lr %llx %llx %llx\n", k, (int)vm[m].vcpu[k].state,
                       (u32)(vm[m].arch.its.lpi_pend[k][n / 64U] >> (n % 64U)) & 1U,
                       (u32)(vm[m].arch.its.lpi_to[k][n / 64U] >> (n % 64U)) & 1U,
                       (unsigned long long)vm[m].vcpu[k].arch.ich_lr[1],
                       (unsigned long long)vm[m].vcpu[k].arch.ich_lr[2],
                       (unsigned long long)vm[m].vcpu[k].arch.ich_lr[3]);
        }
        if (getenv("VGICRACE_DBG") != NULL && id < 16U) {
            struct vcpu *v = &vm[m].vcpu[c];
            u32 p = cfg[m].vcpu_pcpu[c];
            printf("  st %d cur %d sgip %x en %x prio %x lr %llx %llx %llx %llx sv %llx %llx %llx %llx hcr %llx vmcr %llx ap %llx nact %u clr %llx last %llx\n",
                   (int)v->state, percpu[p].cur_vcpu == v, v->arch.sgi_pending,
                   vm[m].arch.vgicr[c].isenabler0, vm[m].arch.vgicr[c].ipriorityr[id / 4U],
                   (unsigned long long)live(p)[0], (unsigned long long)live(p)[1],
                   (unsigned long long)live(p)[2], (unsigned long long)live(p)[3],
                   (unsigned long long)v->arch.ich_lr[0], (unsigned long long)v->arch.ich_lr[1],
                   (unsigned long long)v->arch.ich_lr[2], (unsigned long long)v->arch.ich_lr[3],
                   (unsigned long long)pc[p].sr[FZ_SR_ICH_HCR_EL2], (unsigned long long)pc[p].sr[FZ_SR_ICH_VMCR_EL2],
                   (unsigned long long)pc[p].sr[FZ_SR_ICH_AP1R0_EL2], g[m][c].nact,
                   (unsigned long long)a->clr, (unsigned long long)a->last_send);
        }
    }
}

static void run(void)
{
    pthread_t t[NP + 1U];

    setup();
    on(2);
    for (u32 l = 0; l < NPT; l++)
        FZ(ptdev_assign(&vm[l], PHYS0 + l, pt_virt(l, l), l == 1U) == 0);
    __atomic_store_n(&stop, 0U, RLX);
    for (u32 p = 0; p < NP + 1U; p++)
        FZ(pthread_create(&t[p], NULL, p < NP ? pcpu_main : service_main, (void *)(uintptr_t)p) == 0);
    for (u32 p = 0; p < NP; p++)
        FZ(pthread_join(t[p], NULL) == 0);
    __atomic_store_n(&stop, 1U, RLX);
    FZ(pthread_join(t[NP], NULL) == 0);
    /* nothing routed to a running vCPU waits on one gone off */
    for (u32 m = 0; m < NVM; m++)
        for (u32 c = 0; c < NVC; c++) {
            struct vcpu *v = &vm[m].vcpu[c];

            for (u32 id = SPI0 + 16U * m; st(v) == VCPU_OFF && id < SPI0 + 16U * m + 16U; id++)
                if ((v->arch.spi_pend[id / 64U] & (1ULL << (id % 64U))) != 0ULL &&
                    vgicd_spi_target(&vm[m], id) != c &&
                    st(&vm[m].vcpu[vgicd_spi_target(&vm[m], id)]) != VCPU_OFF) {
                    fail("an SPI routed away stranded on a vCPU gone off", __LINE__);
                    printf("  vm%u vcpu%u id %u\n", m, c, id);
                }
            for (u32 i = 0; st(v) == VCPU_OFF && i < NLPI; i++) {
                u32 n = LPI(0, 0) + i - VGIC_LPI_BASE, to = gi[m].icid[i / NEV][i % NEV];

                if ((vm[m].arch.its.lpi_pend[c][n / 64U] & (1ULL << (n % 64U))) != 0ULL &&
                    gi[m].mapped[i / NEV][i % NEV] && to != c && st(&vm[m].vcpu[to]) != VCPU_OFF) {
                    fail("an LPI mapped away stranded on a vCPU gone off", __LINE__);
                    printf("  vm%u vcpu%u lpi %u\n", m, c, LPI(0, 0) + i);
                }
            }
        }
    drain();
    /* no passed-through line sticks: none left active, a bound level line
     * quiet (its guest serviced it), a free one disabled; no device model
     * level line left high */
    for (u32 l = 0; l < NPT; l++) {
        u32 m = pt_owner(l);

        if (pg[l].act != 0U || (m < NVM && l == 1U && pg[l].lvl != 0U) || (m == NVM && pg[l].en != 0U)) {
            fail("a passed-through line stuck", __LINE__);
            printf("  line %u owner %u act %u lvl %u en %u\n", l, m, pg[l].act, pg[l].lvl, pg[l].en);
        }
    }
    for (u32 m = 0; m < NVM; m++)
        FZ(dm_hi[m] == 0U);
    for (u32 m = 0; m < NVM; m++) {
        for (u32 id = SPI0 + 16U * m; id < SPI0 + 16U * m + 16U; id++)
            lost_check(spi_acct(m, id), "spi", m, 0, id);
        for (u32 c = 0; c < NVC; c++)
            for (u32 id = 8U * m; id < 8U * m + 8U; id++)
                lost_check(&sga[m][c][id], "sgi", m, c, id);
        for (u32 i = 0; i < NLPI; i++)
            lost_check(&lpa[m][i], "lpi", m, 0, LPI(0, 0) + i);
    }
    on(2);
    for (u32 m = 0; m < NVM; m++)
        ptdev_release_vm(&vm[m]);
}

/* pCPU1's guest (VM0's vCPU1) clears SPI 33 of the distributor */
static void remote_icpendr33(void)
{
    u32 was = me;

    on(1);
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 1);
    on(was);
}

static struct spinlock *unlock_at;         /* once, after its next unlock */
static void (*on_unlock)(void);
void race_unlock_seen(struct spinlock *l)
{
    if (&l->next == spi_held)
        spi_held = NULL;
    if (l != __atomic_load_n(&unlock_at, RLX))
        return;
    __atomic_store_n(&unlock_at, NULL, RLX);
    on_unlock();
}

u32 *race_lock_at;
static void (*on_lock)(void);
void race_lock_hook(void)
{
    __atomic_store_n(&race_lock_at, NULL, RLX);
    hook_run(on_lock);
}
/* a case's hooks all ran, and are done */
static bool landed(void)
{
    for (u32 i = 0; i < 4U; i++)
        if (__atomic_load_n(&hooks[i].used, __ATOMIC_ACQUIRE) != 0U) {
            FZ(pthread_join(hooks[i].t, NULL) == 0);
            __atomic_store_n(&hooks[i].used, 0U, __ATOMIC_RELEASE);
        }
    bool ran = __atomic_load_n(&race_lock_at, RLX) == NULL && on_lr_write == NULL;

    __atomic_store_n(&race_lock_at, NULL, RLX);     /* not in the next case */
    on_lr_write = NULL;
    return ran;
}

/* A three-vCPU VM: a CPU_OFF of vCPU 2 lands inside vCPU 1's ICPENDR,
 * after its clear was recorded on vCPU 0 and before vCPU 2's. The copy
 * vCPU 2 hands to vCPU 0 (routed there) is no new send: vCPU 0's record
 * must stay and clear the older copy listed there. */
static const struct vm_config cfg3 = { .vcpu_pcpu = { 0, 1, 2 }, .nr_vcpus = 3,
                                       .load_order = VM_LOAD_POST_LAUNCHED,
                                       .mem_base = RAM, .mem_size = RAM_SZ };

/* setup, VM 0 with a third vCPU, running on pCPU 2 */
static void setup3(void)
{
    struct vcpu *u = &vm[0].vcpu[2];

    setup();
    vm[0].config = &cfg3;
    percpu[2].cpu_id = 2;
    percpu[2].cur_vcpu = u;
    set_st(u, VCPU_ON_PENDING);
    on(2);
    switch_in(2, u);
}

static void cpu_off_vcpu2(void)
{
    u32 was = me;

    on(2);
    vgic_cpu_off();
    set_st(&vm[0].vcpu[2], VCPU_OFF);
    on(was);
}

static void case_clear_keeps_target_record(void)
{
    struct vcpu *t = &vm[0].vcpu[0], *v = &vm[0].vcpu[2];
    bool listed = false;

    setup3();
    for (u32 c = 0; c < 3U; c++) {
        on(c);
        vgic_inject_spi(&vm[0].vcpu[c], 33);   /* listed on each */
    }
    wr(true, VGICD_IROUTER_BASE + 8U, 8, 0);   /* 33 to vCPU 0 */
    on_lr_write = cpu_off_vcpu2;                /* at vCPU 1's own clear */
    on(1);
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 1);
    FZ(landed() && st(v) == VCPU_OFF);   /* it landed */
    on(0);
    kick_take(0);
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) != 0U);
    FZ(!listed);
    FZ(!vgic_spi_clear(t, 33));
    vm[0].config = &cfg[0];
    percpu[2] = (struct percpu){ 0 };
    __atomic_store_n(&kick, 0U, RLX);
}

/* A clear of an SPI listed on a switched-out vCPU is recorded for its
 * restore; a read right after already shows it gone. */
static void case_clear_saved_read(void)
{
    struct vcpu *v = &vm[0].vcpu[0];
    bool listed = false;

    setup();
    on(0);
    vgic_inject_spi(v, 33);
    switch_in(0, on_pcpu(1, 0));           /* vCPU 0 switched out, 33 saved */
    on(1);
    FZ((rd(true, VGICD_ISPENDR_BASE + 4U) & 2U) != 0U);
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 1);
    FZ((rd(true, VGICD_ISPENDR_BASE + 4U) & 2U) == 0U);
    on(0);
    switch_in(0, v);
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) != 0U);
    FZ(!listed);                           /* the restore applied it */
}

/* A CPU_OFF hands a listed SPI to the vCPU it is routed to now; an ICPENDR
 * from that vCPU lands between the take of the clears asked of the one
 * going off and the pend, as that vCPU's spi_lock is next taken. The
 * clear must cover the handed copy; a send after it still stands. */
static void case_clear_cpu_off(void)
{
    struct vcpu *v = &vm[0].vcpu[0], *t = &vm[0].vcpu[1];
    bool listed = false;

    setup();                               /* no clear: handed on, its pCPU kicked */
    on(0);
    vgic_inject_spi(v, 33);
    wr(true, VGICD_IROUTER_BASE + 8U, 8, 1);
    __atomic_store_n(&kick, 0U, RLX);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    FZ((__atomic_load_n(&kick, RLX) & 2U) != 0U);
    on(1);
    FZ(vgic_spi_clear(t, 33));

    setup();
    on(0);
    vgic_inject_spi(v, 33);
    wr(true, VGICD_IROUTER_BASE + 8U, 8, 1);   /* 33 to vCPU 1 */
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) == 1U);
    FZ(listed);                            /* still with vCPU 0 */
    on_lock = remote_icpendr33;
    __atomic_store_n(&race_lock_at, &t->arch.spi_lock.next, RLX);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    FZ(landed());
    on(1);
    FZ(!vgic_spi_clear(t, 33));            /* cleared, not handed on */
    vgic_inject_spi(t, 33);                /* a device, after the clear */
    listed = false;
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(1)[j]) == 33U && LR_ST(live(1)[j]) == 1U);
    FZ(listed);
}

/* An ICPENDR landing in a flush that has both copies of one vINTID in
 * hand: the one listed, evicted by a higher priority, and a second one
 * pended meanwhile, taken from the pending set and left unplaced. The
 * remote clear is recorded once; both copies must go. */
static void case_clear_two_copies(void)
{
    struct vcpu *v = &vm[0].vcpu[0];

    setup();
    on(0);
    wr(true, VGICD_IPRIORITYR_BASE + 33U, 1, 0xC0);
    wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0x00);
    for (u32 id = 33; id <= 35; id++)
        vgic_inject_spi(v, id);          /* listed: 33, 34, 35 */
    on(1);
    vgic_inject_spi(v, 33);              /* a device, again: 33 in the set too */
    vgic_inject_spi(v, 36);              /* evicts 33 */
    on(0);
    on_lr_write = remote_icpendr33;
    vgic_flush(v);                       /* the kick's */
    kick_take(0);                        /* the clear's own */
    bool listed = false;
    for (u32 j = 0; j < 4U; j++)
        listed = listed || (LR_ID(live(0)[j]) == 33U && LR_ST(live(0)[j]) != 0U);
    FZ(!listed);
    FZ(!vgic_spi_clear(v, 33));          /* cleared, not pending again */
    FZ(landed());
}

static bool listed_on(u32 p, u32 id)
{
    for (u32 j = 1; j < 4U; j++)
        if (LR_ID(live(p)[j]) == id && LR_ST(live(p)[j]) != 0U)
            return true;
    return false;
}

/* A copy listed on vCPU 0 when its SPI is rerouted to vCPU 1 stays there
 * (the reroute moves only the pending sets); three better ones then evict
 * it back into vCPU 0's own set. vCPU 0's CPU_OFF hands on what its list
 * holds, not that set: the SPI, routed to a running vCPU, must reach it
 * and not wait for vCPU 0 to come back. */
static void case_off_strands_evicted(void)
{
    struct vcpu *v = &vm[0].vcpu[0], *t = &vm[0].vcpu[1];

    setup();
    on(0);
    wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0xC0);
    vgic_inject_spi(v, 36);
    FZ(listed_on(0, 36));
    wr(true, VGICD_IROUTER_BASE + 8U * (36U - 32U), 8, 1);   /* 36 to vCPU 1 */
    for (u32 id = 33; id <= 35; id++)
        vgic_inject_spi(v, id);
    FZ(!listed_on(0, 36) && (v->arch.spi_pend[0] & (1ULL << 36)) != 0ULL);   /* evicted */
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    on(1);
    kick_take(1);
    if (!listed_on(1, 36) && !vgic_spi_clear(t, 36)) {
        fail("an SPI routed away stranded on a vCPU gone off", __LINE__);
        printf("  vcpu0 set %llx, vcpu1 set %llx\n", (unsigned long long)v->arch.spi_pend[0],
               (unsigned long long)t->arch.spi_pend[0]);
    }
    __atomic_store_n(&kick, 0U, RLX);
}

/* A device's raise reads SPI 36's route (vCPU 0) before the guest moves
 * it to vCPU 1, and pends after vCPU 0's CPU_OFF scanned its set: the
 * reroute found nothing to move, the scan nothing to hand on. The SPI,
 * routed to a running vCPU, must reach it. */
static void case_off_late_raise(void)
{
    struct vcpu *v = &vm[0].vcpu[0], *t = &vm[0].vcpu[1];

    setup();
    on(0);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    on(1);
    wr(true, VGICD_IROUTER_BASE + 8U * (36U - 32U), 8, 1);   /* 36 to vCPU 1 */
    vgic_inject_spi(v, 36);                                    /* the route it read */
    kick_take(1);
    if (!listed_on(1, 36) && !vgic_spi_clear(t, 36))
        fail("an SPI raised on a vCPU gone off after its reroute stranded there", __LINE__);
    __atomic_store_n(&kick, 0U, RLX);
}

/* As case_off_strands_evicted for an LPI: listed on vCPU 0 when a MOVI
 * sends its event to vCPU 1 (the MOVI moves only the pending sets), then
 * evicted back into vCPU 0's set. vCPU 0's CPU_OFF must hand it on, and
 * pend it on vCPU 1 under the vITS lock, as an MSI: no DISCARD, CLEAR or
 * MOVI can come between the event's lookup and the pend. */
static bool its_held;
static void its_lock_seen(void)
{
    const struct spinlock *l = &vm[0].arch.its.lock;

    its_held = __atomic_load_n(&l->owner, RLX) != __atomic_load_n(&l->next, RLX);
    if (!its_held)                          /* an SPI's: the next one */
        __atomic_store_n(&race_lock_at, &vm[0].vcpu[1].arch.spi_lock.next, RLX);
}

static void case_off_strands_lpi(void)
{
    struct vcpu *v = &vm[0].vcpu[0];
    u32 id = LPI(0, 0), n = id - VGIC_LPI_BASE, m = 0;

    setup();
    on(0);
    spin_lock(&vm[0].irq_lock);
    FZ(vits_inject_msi(&vm[0], BOARD_GIC_ITS_BASE + GITS_TRANSLATER, 0, 0) == 0);
    spin_unlock(&vm[0].irq_lock);
    FZ(listed_on(0, id));
    C_MOVI(0, 0, 1);                       /* to vCPU 1 */
    for (u32 i = 33; i <= 35; i++) {
        wr(true, VGICD_IPRIORITYR_BASE + i, 1, 0x80);
        vgic_inject_spi(v, i);
    }
    FZ(!listed_on(0, id) && (vm[0].arch.its.lpi_pend[0][n / 64U] & (1ULL << (n % 64U))) != 0ULL);
    its_held = false;
    on_lock = its_lock_seen;                /* vCPU 1's spi_lock: the pend there */
    __atomic_store_n(&race_lock_at, &vm[0].vcpu[1].arch.spi_lock.next, RLX);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    (void)landed();
    if (!its_held)
        fail("an LPI handed on at CPU_OFF with the vITS lock free", __LINE__);
    on(1);
    kick_take(1);
    if (!listed_on(1, id) && (vm[0].arch.its.lpi_pend[1][n / 64U] & (1ULL << (n % 64U))) == 0ULL)
        fail("an LPI moved away stranded on a vCPU gone off", __LINE__);
    __atomic_store_n(&kick, 0U, RLX);
}

/* vCPU 0's CPU_OFF has found SPI 36 (routed to vCPU 1) in its set; before
 * it takes it, a raise that read the old route pends it there again and,
 * vCPU 0 going off, hands it on itself; vCPU 1 lists it. The CPU_OFF must
 * then find it gone, and not hand vCPU 1 a second copy. */
static u32 lock_n;
static void raise36_late(void)
{
    u32 was = me;

    if (--lock_n != 0U) {                  /* vCPU 0's spi_lock: not yet */
        __atomic_store_n(&race_lock_at, &vm[0].vcpu[0].arch.spi_lock.next, RLX);
        return;
    }
    on(1);
    vgic_inject_spi(&vm[0].vcpu[0], 36);
    kick_take(1);
    on(was);
}

static void case_off_hands_once(void)
{
    struct vcpu *v = &vm[0].vcpu[0], *t = &vm[0].vcpu[1];

    setup();
    on(0);
    wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0xC0);
    vgic_inject_spi(v, 36);
    wr(true, VGICD_IROUTER_BASE + 8U * (36U - 32U), 8, 1);   /* 36 to vCPU 1 */
    for (u32 id = 33; id <= 35; id++)
        vgic_inject_spi(v, id);
    FZ(!listed_on(0, 36) && (v->arch.spi_pend[0] & (1ULL << 36)) != 0ULL);   /* evicted */
    /* vCPU 0's spi_lock in its CPU_OFF: 33-35 back to its set, its words
     * read, then the take of 36 */
    lock_n = 5U;
    on_lock = raise36_late;
    __atomic_store_n(&race_lock_at, &v->arch.spi_lock.next, RLX);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    FZ(landed() && lock_n == 0U);
    FZ(listed_on(1, 36));
    if ((t->arch.spi_pend[0] & (1ULL << 36)) != 0ULL)
        fail("an SPI handed on twice by a CPU_OFF and a late raise", __LINE__);
    __atomic_store_n(&kick, 0U, RLX);
}

/* A three-vCPU VM: vCPU 0's CPU_OFF has read SPI 36's route (vCPU 1)
 * and taken it from its set; before it pends it there, the guest on
 * vCPU 1 reroutes it to vCPU 2 and vCPU 1 goes off, its scan done. The
 * hand-off must follow the route on to vCPU 2, not leave it on vCPU 1.
 * The same for one still in vCPU 0's list when it goes off. */
static void reroute_then_off(void)
{
    u32 was = me;

    on(1);
    wr(true, VGICD_IROUTER_BASE + 8U * (36U - 32U), 8, 2);   /* 36 to vCPU 2 */
    vgic_cpu_off();
    set_st(&vm[0].vcpu[1], VCPU_OFF);
    on(was);
}

static void case_off_hands_past_off(bool still_listed)
{
    struct vcpu *v = &vm[0].vcpu[0], *t = &vm[0].vcpu[1], *u = &vm[0].vcpu[2];

    setup3();
    on(0);
    wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0xC0);
    vgic_inject_spi(v, 36);
    wr(true, VGICD_IROUTER_BASE + 8U * (36U - 32U), 8, 1);   /* 36 to vCPU 1 */
    for (u32 id = 33; !still_listed && id <= 35; id++)
        vgic_inject_spi(v, id);
    /* evicted, or as it was */
    FZ(listed_on(0, 36) == still_listed && ((v->arch.spi_pend[0] & (1ULL << 36)) != 0ULL) != still_listed);
    on_lock = reroute_then_off;             /* vCPU 1's spi_lock: the pend there */
    __atomic_store_n(&race_lock_at, &t->arch.spi_lock.next, RLX);
    vgic_cpu_off();
    set_st(v, VCPU_OFF);
    FZ(landed() && st(t) == VCPU_OFF);
    if ((t->arch.spi_pend[0] & (1ULL << 36)) != 0ULL)
        fail(still_listed ? "an SPI listed at a CPU_OFF, handed to a vCPU gone off after its reroute, stranded there"
                          : "an SPI handed to a vCPU gone off after its reroute stranded there", __LINE__);
    on(2);
    kick_take(2);
    FZ(listed_on(2, 36) || vgic_spi_clear(u, 36));
    vm[0].config = &cfg[0];
    percpu[2] = (struct percpu){ 0 };
    __atomic_store_n(&kick, 0U, RLX);
}

/* VM 0's vCPU 0 (pCPU 0) DISCARDs event 0 of device 0, or MOVIs it to
 * collection 1 */
static u32 hook_cmd;
static bool hook_late;
static void its_cmd_vcpu0(void)
{
    struct spinlock *l = &vm[0].arch.its.lock;
    u32 was = me, m = 0;

    /* pended under the vITS lock: no window, the command comes after */
    if (__atomic_load_n(&l->owner, RLX) != __atomic_load_n(&l->next, RLX)) {
        hook_late = true;
        return;
    }
    on(0);
    if (hook_cmd == 0U)
        C_DISCARD(0, 0);
    else
        C_MOVI(0, 0, 1);
    on(was);
}

/* A device's MSI, taken on pCPU 1, is translated to (device 0, event 0)'s
 * LPI on vCPU 0; a DISCARD, or a MOVI to vCPU 1, of that event lands
 * between the translation and the pend (vits_inject_msi drops the vITS
 * lock in between; the INT command pends under it). As on an ITS, that
 * MSI came before the command: the DISCARD drops it, the MOVI moves it.
 * After either has returned it must not be pending on vCPU 0. */
static void case_msi_across_its_cmd(void)
{
    static const char *const what[] = { "an LPI pending after its DISCARD returned",
                                        "an LPI pending on the vCPU its MOVI moved it from" };
    u32 n = LPI(0, 0) - VGIC_LPI_BASE;

    for (hook_cmd = 0; hook_cmd < 2U; hook_cmd++) {
        struct vcpu *v = &vm[0].vcpu[0];

        setup();
        on(1);
        hook_late = false;
        on_lock = its_cmd_vcpu0;
        __atomic_store_n(&race_lock_at, &v->arch.spi_lock.next, RLX);
        spin_lock(&vm[0].irq_lock);
        FZ(vits_inject_msi(&vm[0], BOARD_GIC_ITS_BASE + GITS_TRANSLATER, 0, 0) == 0);
        spin_unlock(&vm[0].irq_lock);
        FZ(landed());
        if (hook_late)
            its_cmd_vcpu0();
        if ((vm[0].arch.its.lpi_pend[0][n / 64U] & (1ULL << (n % 64U))) != 0ULL)
            fail(what[hook_cmd], __LINE__);
        __atomic_store_n(&kick, 0U, RLX);
    }
}

/* ---- a clear against copies on the move -------------------------------- *
 * An ICPENDR records the clear on every other vCPU (lr_clr), then wipes the
 * pending sets vCPU by vCPU. VM 0's vCPU c runs on pCPU c in all of these. */
static bool pend_on(const struct vcpu *v, u32 id)
{
    if (id < 32U)
        return (__atomic_load_n(&v->arch.sgi_pending, RLX) & (1U << id)) != 0U;
    if (id >= VGIC_LPI_BASE)
        return (__atomic_load_n(&v->owner->arch.its.lpi_pend[v->vcpu_idx][(id - VGIC_LPI_BASE) / 64U], RLX) &
                (1ULL << ((id - VGIC_LPI_BASE) % 64U))) != 0ULL;
    return (__atomic_load_n(&v->arch.spi_pend[id / 64U], RLX) & (1ULL << (id % 64U))) != 0ULL;
}
static bool clr_asked(const struct vcpu *v, u32 id)
{
    return (__atomic_load_n(&v->arch.lr_clr[0][id / 32U], RLX) & (1U << (id % 32U))) != 0U;
}
static void at_lock(u32 *l, void (*f)(void))
{
    on_lock = f;
    __atomic_store_n(&race_lock_at, l, RLX);
}

/* the clear returned, every kick it sent taken: `id` is on no vCPU. A new
 * one to vCPU c is then listed: it was not masked, nor left to a record. */
static void gone(u32 id, u32 c, const char *what)
{
    for (u32 i = 0; i < 3U; i++)
        if (pend_on(&vm[0].vcpu[i], id) || listed_on(i, id)) {
            fail(what, __LINE__);
            printf("  id %u on vcpu%u: pending %d, listed %d\n", id, i, pend_on(&vm[0].vcpu[i], id),
                   listed_on(i, id));
            return;
        }
    on(c);
    if (id < 32U) {
        wr(false, sgi_frame(c, VGICR_ISPENDR0), 4, 1U << id);
        vgic_flush(&vm[0].vcpu[c]);
    } else {
        vgic_inject_spi(&vm[0].vcpu[c], id);
    }
    FZ(listed_on(c, id));
}

static void off_vcpu(u32 c)                 /* on its own pCPU */
{
    u32 was = me;

    on(c);
    vgic_cpu_off();
    set_st(&vm[0].vcpu[c], VCPU_OFF);
    on(was);
}

/* Two threads, stepped by `phase`. The waits give up after some seconds, so
 * a fix that serialises the two fails here, not hangs. two_id: the INTID. */
static u32 phase, two_id;
static void ph_set(u32 n) { __atomic_store_n(&phase, n, __ATOMIC_RELEASE); }
static void ph_wait(u32 n)
{
    const struct timespec t = { 0, 50000 };

    for (u32 k = 0; k < 50000U && __atomic_load_n(&phase, __ATOMIC_ACQUIRE) < n; k++)
        (void)nanosleep(&t, NULL);
    FZ(__atomic_load_n(&phase, __ATOMIC_ACQUIRE) >= n);
}
/* the clear, about to wipe vCPU 1's set: recorded there, a copy still in it */
static void wipe_held(void)
{
    FZ(clr_asked(&vm[0].vcpu[1], two_id) && pend_on(&vm[0].vcpu[1], two_id));
    ph_set(2);
    ph_wait(3);
}

/* vCPU 1 goes off with SPI 36 twice, listed and in its set (a raise that
 * read the old route). It has read its list when vCPU 0's clear records on
 * it and wipes vCPU 0's set; it is off before the clear wipes its own. The
 * one record covers both: the second copy must not reach vCPU 0. */
static void off1_list_read(void)
{
    ph_set(1);
    ph_wait(2);
}
static void *off1_main(void *arg)
{
    (void)arg;
    on(1);
    on_lr_write = off1_list_read;           /* it blanks the list */
    off_vcpu(1);
    ph_set(3);
    return NULL;
}
static void case_clear_off_two_copies(void)
{
    struct vcpu *v = &vm[0].vcpu[1];
    pthread_t th;

    setup();
    two_id = 36;
    on(0);
    reroute(0, 36, 1);
    on(1);
    vgic_inject_spi(v, 36);
    on(0);
    reroute(0, 36, 0);
    vgic_inject_spi(v, 36);
    FZ(listed_on(1, 36) && pend_on(v, 36));
    ph_set(0);
    FZ(pthread_create(&th, NULL, off1_main, NULL) == 0);
    ph_wait(1);
    at_lock(&v->arch.spi_lock.next, wipe_held);
    clear_spi(0, 36);
    FZ(pthread_join(th, NULL) == 0);
    FZ(landed());
    FZ(st(v) == VCPU_OFF);
    kick_take(0);
    gone(36, 0, "a cleared SPI's second copy handed on by a CPU_OFF");
}

/* Two threads: vCPU 1's flush has `two_id`, evicted, in hand; a
 * second raise of it completes; vCPU 0's clear records; the flush puts its
 * copy back and drops it; vCPU 1's next flush (an exit's: no kick taken)
 * finds the second one in the set; then the clear wipes the set. The kick
 * must still clear the copy listed meanwhile. */
static void flush1_in_hand(void)
{
    struct vcpu *v = &vm[0].vcpu[1];

    for (u32 j = 1; j < 4U; j++)            /* the list it is writing */
        FZ(LR_ST(v->arch.ich_lr[j]) == 1U && LR_ID(v->arch.ich_lr[j]) != two_id);
    FZ(!pend_on(v, two_id));
    ph_set(1);
    ph_wait(2);
}
static void *two_flushes(void *arg)
{
    struct vcpu *v = &vm[0].vcpu[1];

    (void)arg;
    on(1);
    on_lr_write = flush1_in_hand;
    vgic_flush(v);
    vgic_flush(v);
    ph_set(3);
    return NULL;
}
/* a raise of two_id to vCPU 1, or its priority there */
static void two_raise(void)
{
    if (two_id < 32U)
        wr(false, sgi_frame(1, VGICR_ISPENDR0), 4, 1U << two_id);
    else
        vgic_inject_spi(&vm[0].vcpu[1], two_id);
}
static void two_prio(u8 prio)
{
    if (two_id < 32U)
        wr(false, sgi_frame(1, VGICR_IPRIORITYR_BASE) + two_id, 1, prio);
    else
        wr(true, VGICD_IPRIORITYR_BASE + two_id, 1, prio);
}
static void case_clear_between_flushes(u32 id)
{
    struct vcpu *v = &vm[0].vcpu[1];
    u32 *lock = &v->arch.spi_lock.next;
    pthread_t th;

    setup();
    two_id = id;
    on(0);
    if (id < 32U) {                         /* whichever guards sgi_pending */
        vgic_sgi_clear_pending(v, 0U);
        lock = lock_last;
    }
    for (u32 i = 33; i <= 36; i++)
        reroute(0, i, 1);
    two_prio(0xC0);
    on(1);
    two_raise();
    vgic_flush(v);
    vgic_inject_spi(v, 33);
    vgic_inject_spi(v, 34);
    FZ(listed_on(1, id));
    on(0);
    vgic_inject_spi(v, 35);                 /* evicts it at the next flush */
    ph_set(0);
    FZ(pthread_create(&th, NULL, two_flushes, NULL) == 0);
    ph_wait(1);
    two_raise();
    two_prio(0x00);                         /* the next flush lists it */
    at_lock(lock, wipe_held);
    if (id < 32U)
        wr(false, sgi_frame(1, VGICR_ICPENDR0), 4, 1U << id);
    else
        clear_spi(0, id);
    FZ(pthread_join(th, NULL) == 0);
    FZ(landed());
    on(1);
    kick_take(1);
    gone(id, 1, id < 32U ? "a cleared SGI's second copy listed between record and wipe"
                         : "a cleared SPI's second copy listed between record and wipe");
}

/* Three vCPUs, SPI 36 (routed to vCPU 0) listed on each. vCPU 1's clear has
 * recorded on vCPU 0, not yet on vCPU 2: vCPU 0's flush evicts its copy and
 * drops it; vCPU 2 goes off, no clear asked of it, and hands its copy to
 * vCPU 0 (or keeps it till that clear is done), whose next flush has a free
 * list register. The record vCPU 0 dropped the first by must still clear
 * this one. */
static void between_records(void)
{
    struct vcpu *t = &vm[0].vcpu[0];
    u32 was = me;

    FZ(clr_asked(t, 36) && !clr_asked(&vm[0].vcpu[2], 36) && listed_on(2, 36));
    on(0);
    vgic_flush(t);
    FZ(!listed_on(0, 36) && !pend_on(t, 36));   /* dropped */
    off_vcpu(2);
    FZ(guest_ack(0) && guest_eoi(0));
    vgic_flush(t);
    on(was);
}
static void case_clear_handed_before_record(void)
{
    struct vcpu *t = &vm[0].vcpu[0];

    setup3();
    on(0);
    wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0xC0);
    for (u32 c = 0; c < 3U; c++) {
        on(c);
        vgic_inject_spi(&vm[0].vcpu[c], 36);
    }
    for (u32 id = 33; id <= 35; id++) {     /* 35 is to evict 36 */
        on(id == 35U ? 1U : 0U);
        send_begin(spi_acct(0, id));
        vgic_inject_spi(t, id);
        send_end(spi_acct(0, id));
    }
    FZ(listed_on(0, 36));
    on_lr_write = between_records;          /* at vCPU 1's own clear */
    on(1);
    clear_spi(0, 36);
    FZ(landed() && st(&vm[0].vcpu[2]) == VCPU_OFF);
    on(0);
    kick_take(0);
    gone(36, 0, "a cleared SPI handed on after its target dropped one by the record");
}

/* A raise after vCPU 0's clear returned, handed by vCPU 0's CPU_OFF to
 * vCPU 1, which has not taken the clear's kick: a flush of its own comes
 * first (an exit's, the kick masked in EL2). The kick must not take the
 * new interrupt for an old copy. */
static void case_send_after_clear_handed(void)
{
    struct vcpu *v = &vm[0].vcpu[0], *t = &vm[0].vcpu[1];

    setup();
    on(0);
    clear_spi(0, 36);
    vgic_inject_spi(v, 36);
    reroute(0, 36, 1);
    FZ(listed_on(0, 36));
    off_vcpu(0);
    FZ(clr_asked(t, 36) && pend_on(t, 36));
    on(1);
    vgic_flush(t);
    kick_take(1);
    if (!listed_on(1, 36))
        fail("an SPI sent after a clear lost to its late kick", __LINE__);
}

/* The same new interrupt, vCPU 1 going off itself before the kick: vCPU 2
 * is routing 36 to itself and has not looked in vCPU 1's set yet. vCPU 1's
 * record is older than the copy it now hands on, also with the old copy the
 * record is for still in its list. */
static void off1(void) { off_vcpu(1); }
static void case_send_after_clear_then_off(bool old_listed)
{
    struct vcpu *t = &vm[0].vcpu[1];

    setup3();
    on(1);
    if (old_listed)
        vgic_inject_spi(t, 36);
    on(0);
    clear_spi(0, 36);
    vgic_inject_spi(&vm[0].vcpu[0], 36);
    reroute(0, 36, 1);
    off_vcpu(0);
    FZ(clr_asked(t, 36) && pend_on(t, 36) && listed_on(1, 36) == old_listed);
    on(2);
    at_lock(&t->arch.spi_lock.next, off1);
    reroute(0, 36, 2);
    FZ(landed() && st(t) == VCPU_OFF);
    kick_take(2);
    if (!listed_on(2, 36))
        fail(old_listed ? "an SPI sent after a clear lost to its record at a CPU_OFF, the old copy listed"
                        : "an SPI sent after a clear lost to its record at a CPU_OFF", __LINE__);
}

/* And vCPU 1 blocking instead (vgic_block, before the caller's own look at
 * its sets): its flush alone leaves the SPI for the kick, which finds another vCPU there.
 * The hand-off's own wake came while it still ran. The barrier between its
 * BLOCKED and its look at the clears and the sets comes before both. */
static bool barrier_first;
static void at_block_barrier(void)
{
    struct vcpu *t = &vm[0].vcpu[1];

    barrier_first = st(t) == VCPU_BLOCKED && clr_asked(t, 36) && pend_on(t, 36);
}
static void case_send_after_clear_blocks(void)
{
    struct vcpu *t = &vm[0].vcpu[1];

    setup();
    on(0);
    clear_spi(0, 36);
    vgic_inject_spi(&vm[0].vcpu[0], 36);
    reroute(0, 36, 1);
    off_vcpu(0);
    FZ(clr_asked(t, 36) && pend_on(t, 36));
    on(1);
    set_st(t, VCPU_BLOCKED);
    barrier_first = false;
    host_on_barrier = at_block_barrier;
    vgic_block(t);
    host_on_barrier = NULL;
    if (!barrier_first)
        fail("a vCPU blocks with no barrier before it looks at its clears and pending sets", __LINE__);
    if (st(t) != VCPU_RUNNABLE || !listed_on(1, 36))
        fail("a vCPU blocked on an SPI sent after a clear, never woken", __LINE__);
}

/* SPI 36 waits in vCPU 1's set, off. As its CPU_ON's vgic_init lets go of
 * vgic_lock, vCPU 0's clear takes it, records on vCPU 1 and stops before the
 * wipe of its set: a record blanked now would let the load's flush list 36.
 * The clear goes on once vCPU 1 has loaded, or when the load, finding the
 * record, waits for vgic_lock. */
static pthread_t clear_th;
static void wipe_till_loaded(void)
{
    const struct spinlock *l = &vm[0].arch.vgic_lock;
    const struct timespec t = { 0, 50000 };

    FZ(clr_asked(&vm[0].vcpu[1], 36) && pend_on(&vm[0].vcpu[1], 36));
    ph_set(1);
    for (u32 k = 0; k < 50000U && __atomic_load_n(&phase, __ATOMIC_ACQUIRE) < 2U &&
                    __atomic_load_n(&l->next, RLX) - __atomic_load_n(&l->owner, RLX) < 2U; k++)
        (void)nanosleep(&t, NULL);
}
static void *clear_main(void *arg)
{
    (void)arg;
    on(0);
    at_lock(&vm[0].vcpu[1].arch.spi_lock.next, wipe_till_loaded);
    clear_spi(0, 36);
    return NULL;
}
static void clear_in_init(void)
{
    FZ(pthread_create(&clear_th, NULL, clear_main, NULL) == 0);
    ph_wait(1);
}
static void case_clear_in_init(void)
{
    struct vcpu *t = &vm[0].vcpu[1];

    setup();
    on(0);
    reroute(0, 36, 1);
    off_vcpu(1);
    vgic_inject_spi(t, 36);
    FZ(pend_on(t, 36));
    ph_set(0);
    on(1);
    set_st(t, VCPU_RUNNABLE);               /* picked: vcpu_arch_load's part */
    on_unlock = clear_in_init;
    __atomic_store_n(&unlock_at, &vm[0].arch.vgic_lock, RLX);
    vgic_init(t);
    FZ(__atomic_load_n(&unlock_at, RLX) == NULL);
    vgic_restore(t);
    set_st(t, VCPU_RUNNING);
    ph_set(2);
    FZ(pthread_join(clear_th, NULL) == 0);
    FZ(landed());
    kick_take(1);
    gone(36, 1, "a cleared SPI listed by a CPU_ON's load");
}

/* Three vCPUs: an LPI listed on vCPU 0, MOVI'd to vCPU 1; vCPU 0 goes off
 * and as it pends the LPI on vCPU 1, that one goes off too, its scan done.
 * The LPI waits there, where its event is mapped, and vCPU 2's MOVI to
 * itself takes it along. */
static void case_off_lpi_past_off(void)
{
    u32 id = LPI(0, 0), m = 0;

    setup3();
    on(0);
    its_cmd(0, 0x09U, 0, VALID | 2ULL << 16 | 2U);      /* MAPC 2: vCPU 2 */
    spin_lock(&vm[0].irq_lock);
    FZ(vits_inject_msi(&vm[0], BOARD_GIC_ITS_BASE + GITS_TRANSLATER, 0, 0) == 0);
    spin_unlock(&vm[0].irq_lock);
    FZ(listed_on(0, id));
    C_MOVI(0, 0, 1);
    FZ(listed_on(0, id));
    at_lock(&vm[0].vcpu[1].arch.spi_lock.next, off1);
    off_vcpu(0);
    FZ(landed());
    if (!pend_on(&vm[0].vcpu[1], id))
        fail("an LPI listed at a CPU_OFF not left where it is mapped", __LINE__);
    __atomic_store_n(&race_lock_at, NULL, RLX);
    on(2);
    C_MOVI(0, 0, 2);
    kick_take(2);
    if (!listed_on(2, id) || pend_on(&vm[0].vcpu[1], id))
        fail("an LPI on a vCPU gone off not moved by its next MOVI", __LINE__);
}

/* the four writes that make an interrupt deliverable, and their undoing */
static const struct { const char *name; u32 id; u64 off_reg; u32 off; u64 on_reg; u32 on; } en_reg[] = {
    { "GICR_ISENABLER0", 3, VGICR_ICENABLER0, 1U << 3, VGICR_ISENABLER0, 1U << 3 },
    { "GICR_IGROUPR0", 3, VGICR_IGROUPR0, ~(1U << 3), VGICR_IGROUPR0, ~0U },
    { "GICD_ISENABLER", 36, VGICD_ICENABLER_BASE + 4U, 1U << 4, VGICD_ISENABLER_BASE + 4U, 1U << 4 },
    { "GICD_IGROUPR", 36, VGICD_IGROUPR_BASE + 4U, ~(1U << 4), VGICD_IGROUPR_BASE + 4U, ~0U },
};
#define NR_EN (sizeof(en_reg) / sizeof(en_reg[0]))
/* the current vCPU writes register i, for vCPU c's interrupt */
static void en_write(u32 i, u32 c, bool en)
{
    bool dist = en_reg[i].id >= 32U;
    u64 reg = en ? en_reg[i].on_reg : en_reg[i].off_reg;

    wr(dist, dist ? reg : sgi_frame(c, reg), 4, en ? en_reg[i].on : en_reg[i].off);
}

/* vCPU c runs. The other vCPU makes an interrupt of c's deliverable (enables
 * it, or moves it to Group 1), then looks whether it is pending. Right at the
 * barrier between the two a sender pends it, and c's flush for that sender's
 * kick has found it still undeliverable: only the writer can kick c now. */
static struct { struct vcpu *t; u32 id; bool stored; } es;
static void send_at_barrier(void)
{
    es.stored = vgicv3_irq_enabled(0, es.t->vcpu_idx, es.id);
    if (es.id < 32U) {
        vgic_sgi_putback(es.t, 1U << es.id);
    } else {
        spin_lock(&es.t->arch.spi_lock);
        es.t->arch.spi_pend[es.id / 64U] |= 1ULL << (es.id % 64U);
        spin_unlock(&es.t->arch.spi_lock);
    }
    FZ(__atomic_load_n(&kick, RLX) == 0U);      /* its kick is spent */
}
static void case_enable_racing_send(void)
{
    /* c = 0 too: a barrier inside the refill's walk comes too late for it */
    for (u32 i = 0; i < NR_EN; i++)
        for (u32 c = 0; c < NVC; c++) {
            bool ran;
            const char *what = NULL;

            setup();
            es.t = &vm[0].vcpu[c];
            es.id = en_reg[i].id;
            es.stored = false;
            on(1U - c);
            if (en_reg[i].id >= 32U)
                reroute(0, en_reg[i].id, c);
            en_write(i, c, false);
            FZ(!vgicv3_irq_enabled(0, c, en_reg[i].id));
            on(c);
            kick_take(c);
            on(1U - c);
            __atomic_store_n(&kick, 0U, RLX);

            host_on_barrier = send_at_barrier;
            en_write(i, c, true);
            ran = host_on_barrier == NULL;
            host_on_barrier = NULL;
            FZ(vgicv3_irq_enabled(0, c, en_reg[i].id));
            if (!ran)
                what = "no barrier between an enable's store and its look at what is pending";
            else if (!es.stored)
                what = "the barrier comes before the enable's store";
            else if ((__atomic_load_n(&kick, RLX) & (1U << c)) == 0U)
                what = "enabled and pending, never kicked: looked before the barrier";
            on(c);
            kick_take(c);
            if (what == NULL && !listed_on(c, en_reg[i].id))
                what = "enabled, pending and kicked, not listed";
            if (what != NULL) {
                fail(what, __LINE__);
                printf("  %s, INTID %u of vCPU %u\n", en_reg[i].name, en_reg[i].id, c);
                break;                          /* once a register */
            }
        }
}

/* A pending copy listed on vCPU 1 is disabled (or moved to Group 0); the
 * flush for that kick takes it back into the pending set. vCPU 0 makes it
 * deliverable again meanwhile: it sees the copy in the set and kicks, or the
 * flush sees the enable and lists it again. */
static u32 rt_reg;
static bool rt_back;                        /* the copy was in the set then */
static void retract_enable(void)
{
    const struct vcpu *t = &vm[0].vcpu[1];
    u32 was = me, id = en_reg[rt_reg].id;

    rt_back = id < 32U ? (__atomic_load_n(&t->arch.sgi_pending, RLX) & (1U << id)) != 0U : pend_on(t, id);
    on(0);
    en_write(rt_reg, 1, true);
    on(was);
}
static void retract_setup(u32 i)
{
    struct vcpu *t = &vm[0].vcpu[1];
    u32 id = en_reg[i].id;

    setup();
    rt_reg = i;
    on(0);
    if (id >= 32U)
        reroute(0, id, 1);
    on(1);
    if (id >= 32U)
        vgic_inject_spi(t, id);
    else
        vgic_sgi_putback(t, 1U << id);
    vgic_flush(t);
    FZ(listed_on(1, id));
    on(0);
    en_write(i, 1, false);
    on(1);
    FZ(listed_on(1, id) && (__atomic_load_n(&kick, RLX) & 2U) != 0U);
}
static void case_enable_racing_retract(void)
{
    for (u32 i = 0; i < NR_EN; i++) {
        u32 id = en_reg[i].id, n;
        const char *what = NULL;

        /* at every lock the flush takes, however many they are */
        for (n = 0; ; n++) {
            retract_setup(i);
            any_left = n;
            __atomic_store_n(&on_any_lock, retract_enable, RLX);
            kick_take(1);                   /* the disable's: what is owed now is the enable's */
            if (__atomic_load_n(&on_any_lock, RLX) != NULL)
                break;
            kick_take(1);
            if (!listed_on(1, id)) {
                fail("enabled again as a flush took its disabled copy back: pending, never kicked", __LINE__);
                printf("  %s, INTID %u, at lock %u of the flush\n", en_reg[i].name, id, n);
                break;
            }
        }
        __atomic_store_n(&on_any_lock, NULL, RLX);
        FZ(n != 0U);

        retract_setup(i);
        host_on_barrier = retract_enable;
        kick_take(1);
        if (host_on_barrier != NULL)
            what = "no barrier between a flush's putting a disabled copy back and its look at the enables";
        else if (!rt_back)
            what = "a flush's barrier comes before its disabled copy is back in the set";
        else if (!listed_on(1, id))
            what = "a flush looks at the enables before the barrier after its put-back";
        host_on_barrier = NULL;
        if (what != NULL) {
            fail(what, __LINE__);
            printf("  %s, INTID %u\n", en_reg[i].name, id);
        }
    }
}

/* The disabled copy was cleared too (the record not applied yet): the flush
 * drops it. SPI 36 is enabled and raised anew meanwhile, and finds no slot:
 * 37 takes the one freed, the others are Active. That raise is not the old
 * copy. */
static void raise_anew(void)
{
    u32 was = me;

    on(0);
    wr(true, VGICD_ISENABLER_BASE + 4U, 4, 1U << 4);
    vgic_inject_spi(&vm[0].vcpu[1], 36);
    on(was);
}
static void case_raise_after_dropped_copy(void)
{
    struct vcpu *t = &vm[0].vcpu[1];
    u32 n;

    for (n = 0; ; n++) {
        setup();
        on(0);
        reroute(0, 36, 1);
        reroute(0, 37, 1);
        wr(true, VGICD_IPRIORITYR_BASE + 37U, 1, 0x20);
        on(1);
        vgic_inject_spi(t, 36);
        for (u32 j = 1; j < 4U; j++)
            if (LR_ST(live(1)[j]) == 0U)
                live(1)[j] = ICH_LR_STATE_ACTIVE | ICH_LR_GROUP1 | (3U + j);
        on(0);
        wr(true, VGICD_ICENABLER_BASE + 4U, 4, 1U << 4);
        clear_spi(0, 36);
        vgic_inject_spi(t, 37);
        on(1);
        FZ(listed_on(1, 36) && clr_asked(t, 36) && !pend_on(t, 36) && pend_on(t, 37));
        any_left = n;
        __atomic_store_n(&on_any_lock, raise_anew, RLX);
        vgic_flush(t);
        if (__atomic_load_n(&on_any_lock, RLX) != NULL)
            break;
        FZ(listed_on(1, 37));
        kick_take(1);
        if (!listed_on(1, 36) && !pend_on(t, 36)) {
            fail("an SPI raised anew lost to a flush's drop of its cleared old copy", __LINE__);
            printf("  at lock %u of the flush\n", n);
            break;
        }
    }
    __atomic_store_n(&on_any_lock, NULL, RLX);
    FZ(n != 0U);
}

/* VM 0's level line, high, listed on vCPU 1 */
#define LVL_BIT (1U << ((SPI0 + VDML) % 32U))
static void level_listed(void)
{
    setup();
    on(0);
    reroute(0, SPI0 + VDML, 1);
    dev_raise(2, 0);
    on(1);
    kick_take(1);
    FZ(listed_on(1, SPI0 + VDML));
}
/* Disabled and cleared, its copy is dropped by a flush before the clear's
 * kick. Still high, it is pending again at once. */
static void case_level_after_dropped_copy(void)
{
    level_listed();
    on(0);
    wr(true, VGICD_ICENABLER_BASE + 4U, 4, LVL_BIT);
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, LVL_BIT);
    on(1);
    vgic_flush(&vm[0].vcpu[1]);
    kick_take(1);
    if (!pend_on(&vm[0].vcpu[1], SPI0 + VDML))
        fail("a level line still high lost with a flush's drop of its cleared copy", __LINE__);
}

/* vCPU 1 sleeps and another VM's vCPU has its pCPU: the kick finds that
 * one, so whoever gives vCPU 1 something to take must wake it too. */
static void block_away(void)
{
    struct vcpu *t = &vm[0].vcpu[1];

    on(1);
    set_st(t, VCPU_BLOCKED);
    vgic_block(t);
    FZ(st(t) == VCPU_BLOCKED);
    __atomic_store_n(&percpu[1].cur_vcpu, on_pcpu(1, 1), __ATOMIC_SEQ_CST);
    on(0);
}
static void case_wake_movi(void)
{
    struct vcpu *t = &vm[0].vcpu[1];
    u32 id = LPI(0, 0), m = 0;

    setup();
    block_away();
    on(2);                                  /* pends on vCPU 0, not flushed there */
    spin_lock(&vm[0].irq_lock);
    FZ(vits_inject_msi(&vm[0], BOARD_GIC_ITS_BASE + GITS_TRANSLATER, 0, 0) == 0);
    spin_unlock(&vm[0].irq_lock);
    FZ(pend_on(&vm[0].vcpu[0], id));
    on(0);
    C_MOVI(0, 0, 1);
    FZ(pend_on(t, id));
    on(1);
    kick_take(1);
    if (st(t) != VCPU_RUNNABLE) {
        fail("a MOVI gave a sleeping vCPU a pending LPI and did not wake it", __LINE__);
        return;
    }
    switch_in(1, t);
    FZ(listed_on(1, id));
}
/* vCPU 1 sleeps with VM 0's level line Active, still high. Its deactivation
 * applies, and the line pends again, only once vCPU 1 runs. A read of the
 * state, or a clear of the pending one, gives it nothing: no wake. */
static void case_wake_icactiver(void)
{
    struct vcpu *t = &vm[0].vcpu[1];
    u32 id = SPI0 + VDML, bit = LVL_BIT;

    level_listed();
    for (u32 j = 1; j < 4U; j++)
        if (LR_ID(live(1)[j]) == id)        /* acknowledged */
            live(1)[j] = (live(1)[j] & ~ICH_LR_STATE_PENDING) | ICH_LR_STATE_ACTIVE;
    block_away();
    FZ((rd(true, VGICD_ISACTIVER_BASE + 4U) & bit) != 0U);
    (void)rd(false, sgi_frame(1, VGICR_ISACTIVER0));
    wr(true, VGICD_ICPENDR_BASE + 4U, 4, bit);
    if (st(t) != VCPU_BLOCKED)
        fail("a read of the active state or an ICPENDR woke a sleeping vCPU", __LINE__);
    set_st(t, VCPU_BLOCKED);
    wr(true, VGICD_ICACTIVER_BASE + 4U, 4, bit);
    on(1);
    kick_take(1);
    if (st(t) != VCPU_RUNNABLE) {
        fail("an ICACTIVER of a sleeping vCPU's high level line did not wake it", __LINE__);
        return;
    }
    switch_in(1, t);
    if (!listed_on(1, id) && !pend_on(t, id))
        fail("a level line still high not pending again after its ICACTIVER", __LINE__);
}

/* vCPU 1's list register of `id` as its guest's acknowledge leaves it */
static void acked_on1(u32 id)
{
    u32 n = 0;

    for (u32 j = 1; j < 4U; j++)
        if (LR_ID(live(1)[j]) == id && LR_ST(live(1)[j]) != 0U) {
            live(1)[j] = (live(1)[j] & ~ICH_LR_STATE_PENDING) | ICH_LR_STATE_ACTIVE;
            n++;
        }
    FZ(n == 1U);
}
/* asleep, pCPU 1 another VM's */
static void asleep1(void)
{
    block_away();
    FZ(st(&vm[0].vcpu[1]) == VCPU_BLOCKED && cur(1) != &vm[0].vcpu[1]);
}
/* vCPU 1 sleeps with a passed-through level line Active in its list: an
 * ICACTIVER from vCPU 0 wakes it, and its switch-in deactivates the SPI. */
static void case_wake_icactiver_pt(void)
{
    struct vcpu *t = &vm[0].vcpu[1];
    u32 id = pt_virt(0, 1);

    setup();
    on(0);
    reroute(0, id, 1);
    FZ(ptdev_assign(&vm[0], PHYS0 + 1U, id, true) == 0);
    dev_raise(1, 0);
    on(1);
    FZ(phys_take(1));
    kick_take(1);
    acked_on1(id);
    asleep1();
    FZ(pg[1].act != 0U);
    wr(true, VGICD_ICACTIVER_BASE + 4U * (id / 32U), 4, 1U << (id % 32U));
    on(1);
    kick_take(1);
    if (st(t) != VCPU_RUNNABLE)
        fail("an ICACTIVER of a sleeping vCPU's passed-through level line did not wake it", __LINE__);
    switch_in(1, t);
    if (pg[1].act != 0U)
        fail("a passed-through level line still Active after its ICACTIVER and a switch-in", __LINE__);
    on(2);
    ptdev_release_vm(&vm[0]);
}
/* The same for an SGI and GICR_ICACTIVER0 on vCPU 1's frame. */
static void case_wake_icactiver0(void)
{
    struct vcpu *t = &vm[0].vcpu[1];

    setup();
    on(0);
    vgic_sgi_trap((3ULL << 24) | 2U, true);
    on(1);
    kick_take(1);
    acked_on1(3);
    asleep1();
    wr(false, sgi_frame(1, VGICR_ICACTIVER0), 4, 1U << 3);
    on(1);
    kick_take(1);
    if (st(t) != VCPU_RUNNABLE)
        fail("a GICR_ICACTIVER0 of a sleeping vCPU's SGI did not wake it", __LINE__);
    switch_in(1, t);
    if (listed_on(1, 3))
        fail("an SGI still listed after its GICR_ICACTIVER0 and a switch-in", __LINE__);
}

/* ---- the vtimer's PPI 27 ----------------------------------------------- *
 * masked for vCPU 1 in two places: its flag, and pCPU 1's redistributor. */
#define VT     BOARD_VTIMER_IRQ
#define VT_BIT (1U << BOARD_VTIMER_IRQ)
/* vCPU c writes bit 27 of `reg` in vCPU 1's frame */
static void vt_wr(u32 c, u64 reg)
{
    u32 was = me;

    on(c);
    wr(false, sgi_frame(1, reg), 4, VT_BIT);
    on(was);
}
static u32 vt_ran;
static void vt_enable0(void) { vt_ran++; vt_wr(0, VGICR_ISENABLER0); }
/* vCPU 0's enable lands in pCPU 1's next apply of the flag: right after it
 * read the flag (at_off false), or right before its disable */
static void vt_race(bool at_off)
{
    vt_ran = 0;
    if (at_off) {
        on_vt_off = vt_enable0;
    } else {
        host_on_bool = vt_enable0;
        host_bool_at = &vm[0].vcpu[1].arch.timer_ppi_masked;
    }
}
static void vt_enabled(bool at_off, const char *what)
{
    bool phys = pc[1].ppi_en[VT] != 0U, masked = vm[0].vcpu[1].arch.timer_ppi_masked;

    FZ(vt_ran == 1U);
    on_vt_off = NULL;
    host_bool_at = NULL;
    if (phys && !masked)
        return;
    fail(what, __LINE__);
    printf("  enabled %s: physical PPI 27 %s, the vCPU's flag %s\n",
           at_off ? "before the disable landed" : "after the flag was read", phys ? "on" : "off",
           masked ? "masked" : "enabled");
}
/* vCPU 1, PPI 27 masked, is switched in after another VM's vCPU while vCPU 0
 * enables PPI 27 in its frame: on at once, not at the next switch. */
static void case_vtimer_enable_in_switch(bool at_off)
{
    struct vcpu *b = on_pcpu(1, 1);

    setup();
    vt_wr(1, VGICR_ICENABLER0);
    on(1);
    FZ(pc[1].ppi_en[VT] == 0U);
    switch_in(1, b);
    FZ(pc[1].ppi_en[VT] != 0U);
    vt_race(at_off);
    switch_in(1, &vm[0].vcpu[1]);
    vt_enabled(at_off, "a GICR_ISENABLER0 of PPI 27 lost to its vCPU's switch-in");
}
/* PPI 27 fires on pCPU 1, disabled from vCPU 0 (only the flag, so far); as
 * the handler applies that, vCPU 0 enables it again. */
static void case_vtimer_enable_in_irq(bool at_off)
{
    setup();
    vt_wr(0, VGICR_ICENABLER0);
    FZ(vm[0].vcpu[1].arch.timer_ppi_masked && pc[1].ppi_en[VT] != 0U);
    on(1);
    vt_race(at_off);
    vgic_vtimer_apply(&vm[0].vcpu[1], true);
    vt_enabled(at_off, "a GICR_ISENABLER0 of PPI 27 lost to the handler masking it");
}
/* No enable meanwhile: it is masked, and stays so until one. pre: pCPU 1 had
 * masked it itself, and vCPU 0 enabled and disabled it since. */
static void case_vtimer_masked_irq(bool pre)
{
    struct vcpu *t = &vm[0].vcpu[1];

    setup();
    if (pre) {
        vt_wr(1, VGICR_ICENABLER0);
        vt_wr(0, VGICR_ISENABLER0);
    }
    vt_wr(0, VGICR_ICENABLER0);
    FZ(pc[1].ppi_en[VT] != 0U);
    on(1);
    vgic_vtimer_apply(t, true);
    if (pc[1].ppi_en[VT] != 0U || !t->arch.timer_ppi_masked)
        fail("a disabled PPI 27 left on by the handler", __LINE__);
    vt_wr(0, VGICR_ISENABLER0);
    if (pc[1].ppi_en[VT] == 0U || t->arch.timer_ppi_masked)
        fail("a GICR_ISENABLER0 of PPI 27 from another frame did nothing", __LINE__);
}
/* The enable from vCPU 0 needs a barrier between the flag and the physical
 * enable, or pCPU 1 takes the PPI and still reads the flag masked. */
static u32 vt_bars, vt_between;
static void vt_barrier(void)
{
    vt_bars++;
    if (!vm[0].vcpu[1].arch.timer_ppi_masked && pc[1].ppi_en[VT] == 0U)
        vt_between++;
    host_on_barrier = vt_barrier;
}
static void case_vtimer_enable_barrier(void)
{
    setup();
    vt_wr(1, VGICR_ICENABLER0);
    FZ(vm[0].vcpu[1].arch.timer_ppi_masked && pc[1].ppi_en[VT] == 0U);
    vt_bars = 0;
    vt_between = 0;
    host_on_barrier = vt_barrier;
    vt_wr(0, VGICR_ISENABLER0);
    host_on_barrier = NULL;
    FZ(pc[1].ppi_en[VT] != 0U);
    if (vt_between == 0U) {
        fail("no barrier between PPI 27's flag and its physical enable", __LINE__);
        printf("  %u barriers in the write, none there\n", vt_bars);
    }
}

/* pCPU p's vCPU has the vtimer in LR0 so, saved too; its physical PPI Active */
static void vt_list(u32 p, u64 state, bool hw)
{
    struct vcpu *v = cur(p);

    on(p);
    pc[p].ppi_act[VT] = 1;
    if (hw)
        vgic_inject_hw(v, VT, VT, 0xA0);
    else
        vgic_inject_sw(v, VT, 0xA0);
    FZ(LR_ID(live(p)[0]) == VT && ((live(p)[0] & ICH_LR_HW) != 0ULL) == hw);
    live(p)[0] = (live(p)[0] & ~(3ULL << 62)) | state;
    v->arch.ich_lr[0] = live(p)[0];
}
static void vt_expect(u32 p, u64 lr0, bool act, const char *what)
{
    if (live(p)[0] == lr0 && cur(p)->arch.ich_lr[0] == lr0 && (pc[p].ppi_act[VT] != 0U) == act)
        return;
    fail(what, __LINE__);
    printf("  pCPU %u: LR0 state %u (want %u), saved %u, physical PPI 27 %s\n", p, LR_ST(live(p)[0]),
           LR_ST(lr0), LR_ST(cur(p)->arch.ich_lr[0]), pc[p].ppi_act[VT] != 0U ? "Active" : "inactive");
}
/* GICR_ICACTIVER0 with bit 27: vCPU 1 in its timer's handler ends it there,
 * as its own deactivate would: a kdump kernel does no other. */
static void case_vtimer_icactiver0(void)
{
    static const u64 A = ICH_LR_STATE_ACTIVE, P = ICH_LR_STATE_PENDING;
    u64 lr, lr0;

    setup();
    vt_list(1, A, true);
    lr = live(1)[0];
    FZ((rd(false, sgi_frame(1, VGICR_ISACTIVER0)) & VT_BIT) != 0U);
    wr(false, sgi_frame(1, VGICR_ICACTIVER0), 4, ~VT_BIT);
    vt_expect(1, lr, true, "a GICR_ICACTIVER0 without bit 27 changed the vtimer");
    wr(false, sgi_frame(1, VGICR_ICACTIVER0), 4, ~0U);
    vt_expect(1, lr & ~A, false, "GICR_ICACTIVER0 left the vtimer Active");
    if ((rd(false, sgi_frame(1, VGICR_ISACTIVER0)) & VT_BIT) != 0U)
        fail("GICR_ISACTIVER0 reads the vtimer Active after its GICR_ICACTIVER0", __LINE__);

    setup();                                /* EL2's own, no physical link */
    vt_list(1, A | P, false);
    lr = live(1)[0];
    wr(false, sgi_frame(1, VGICR_ICACTIVER0), 4, ~0U);
    vt_expect(1, lr & ~A, true, "GICR_ICACTIVER0 on a software vtimer, Active and pending: want pending only");

    setup();
    vt_list(1, P, true);
    lr = live(1)[0];
    wr(false, sgi_frame(1, VGICR_ICACTIVER0), 4, ~0U);
    vt_expect(1, lr, true, "GICR_ICACTIVER0 changed a vtimer that is only pending");

    setup();                                /* another vCPU's frame: ignored */
    vt_list(1, A, true);
    vt_list(0, A, true);
    lr = live(1)[0];
    lr0 = live(0)[0];
    wr(false, sgi_frame(1, VGICR_ICACTIVER0), 4, ~0U);
    vt_expect(0, lr0, true, "GICR_ICACTIVER0 on another vCPU's frame ended the writer's own vtimer");
    vt_expect(1, lr, true, "GICR_ICACTIVER0 from another vCPU changed a live LR0");
}

/* ---- an SPI moved between pending sets is in no pCPU's hands ----------- *
 * Three vCPUs. vCPU 1 is in its CPU_OFF, the clears asked of it done, when
 * vCPU 0 clears SPI 36; it comes again, listed on vCPU 2, whose own CPU_OFF
 * hands it to vCPU 1, routed there. As vCPU 0 routes it to itself, vCPU 1
 * goes on: the clear on its record is older than the copy in its set. */
static bool two_clear;                      /* else the same without the clear */
static pthread_t two_th;
static void two_hold(void)                  /* the reroute's look at vCPU 1's set */
{
    ph_set(1);
    ph_wait(2);
}
static void *two_reroute(void *arg)
{
    (void)arg;
    on(0);
    at_lock(&vm[0].vcpu[1].arch.spi_lock.next, two_hold);
    reroute(0, 36, 0);
    return NULL;
}
static void two_mid(void)
{
    struct vcpu *t = &vm[0].vcpu[1];

    on(0);
    if (two_clear)
        clear_spi(0, 36);
    on(2);
    kick_take(2);
    vgic_inject_spi(&vm[0].vcpu[2], 36);
    FZ(listed_on(2, 36));
    on(0);
    reroute(0, 36, 1);
    off_vcpu(2);
    FZ(pend_on(t, 36) && clr_asked(t, 36) == two_clear);
    FZ(pthread_create(&two_th, NULL, two_reroute, NULL) == 0);
    ph_wait(1);
}
static void case_new_across_two_offs(bool clear)
{
    setup3();
    two_clear = clear;
    on(0);
    reroute(0, 36, 2);
    ph_set(0);
    on(1);
    vgic_inject_spi(&vm[0].vcpu[1], 50);    /* listed: its CPU_OFF puts it back */
    at_lock(&vm[0].vcpu[1].arch.spi_lock.next, two_mid);
    off_vcpu(1);
    ph_set(2);
    FZ(pthread_join(two_th, NULL) == 0);
    FZ(landed() && st(&vm[0].vcpu[1]) == VCPU_OFF && st(&vm[0].vcpu[2]) == VCPU_OFF);
    on(0);
    kick_take(0);
    if (!listed_on(0, 36))
        fail(clear ? "an SPI sent after a clear lost across two CPU_OFFs"
                   : "an SPI lost across two CPU_OFFs, no clear in between", __LINE__);
}

/* vCPU 1's reroute has taken SPI 36 from its own set and is about to pend it
 * on vCPU 0, whose clear then runs, or waits for the reroute. Either way 36
 * was sent before it, and is gone once it returned. */
static void clear36_in_hand(void)
{
    for (u32 c = 0; c < NVC; c++)
        FZ(!pend_on(&vm[0].vcpu[c], 36) && !listed_on(c, 36));
    on(0);
    clear_spi(0, 36);
}
static void case_clear_in_reroute(void)
{
    setup();
    on(0);
    reroute(0, 36, 1);
    vgic_inject_spi(&vm[0].vcpu[1], 36);
    FZ(pend_on(&vm[0].vcpu[1], 36));
    at_lock(&vm[0].vcpu[0].arch.spi_lock.next, clear36_in_hand);
    on(1);
    reroute(0, 36, 0);
    FZ(landed());
    for (u32 c = 0; c < NVC; c++) {
        on(c);
        kick_take(c);
    }
    gone(36, 0, "a cleared SPI back: the clear missed the copy a reroute was moving");
}

static void reroute_to_blocked(void)
{
    struct vcpu *u = &vm[0].vcpu[2];

    on(0);
    reroute(0, 36, 2);
    clear_spi(0, 36);                       /* that copy is done with */
    set_st(u, VCPU_BLOCKED);
    /* a raise that read the old route, up to its own look at lr_off */
    __atomic_fetch_or(&vm[0].vcpu[1].arch.spi_pend[0], 1ULL << 36, RLX);
}

/* A pending SPI moved to vCPU 0, by vCPU 1's reroute from its set or by its
 * CPU_OFF from its list: vCPU 0 is kicked if it runs, woken if it blocked.
 * A reroute by vCPU 0 itself lists it there at once, and takes along a
 * second copy, pended on vCPU 2 by a raise that read an older route. A
 * reroute that lands as the CPU_OFF is about to move it changes whom it
 * wakes. */
static void case_move_notifies(void)
{
    struct vcpu *t = &vm[0].vcpu[0], *v = &vm[0].vcpu[1];

    for (u32 how = 0; how < 4U; how++) {
        bool off = (how & 1U) != 0U, blocked = (how & 2U) != 0U;

        setup();
        on(0);
        reroute(0, 36, 1);
        vgic_inject_spi(v, 36);
        on(1);
        if (off) {
            kick_take(1);
            reroute(0, 36, 0);
        }
        FZ(listed_on(1, 36) == off && pend_on(v, 36) == !off);
        if (blocked)
            set_st(t, VCPU_BLOCKED);
        __atomic_store_n(&kick, 0U, RLX);
        if (off)
            off_vcpu(1);
        else
            reroute(0, 36, 0);
        FZ(pend_on(t, 36));
        if (blocked ? st(t) != VCPU_RUNNABLE : (__atomic_load_n(&kick, RLX) & 1U) == 0U)
            fail(off ? blocked ? "a CPU_OFF moved an SPI to a blocked vCPU and did not wake it"
                               : "a CPU_OFF moved an SPI to a running vCPU and did not kick it"
                     : blocked ? "a reroute moved an SPI to a blocked vCPU and did not wake it"
                               : "a reroute moved an SPI to a running vCPU and did not kick it", __LINE__);
    }

    setup3();
    on(0);
    reroute(0, 36, 1);
    vgic_inject_spi(v, 36);
    vgic_inject_spi(&vm[0].vcpu[2], 36);
    reroute(0, 36, 0);
    if (!listed_on(0, 36))
        fail("a reroute moved an SPI to its own vCPU and did not list it", __LINE__);
    if (pend_on(v, 36) || pend_on(&vm[0].vcpu[2], 36))
        fail("a reroute left a copy of its SPI in another vCPU's set", __LINE__);

    setup3();
    on(0);
    reroute(0, 36, 1);
    vgic_inject_spi(v, 36);
    at_lock(&vm[0].arch.vgic_lock.next, reroute_to_blocked);
    off_vcpu(1);
    FZ(landed() && pend_on(&vm[0].vcpu[2], 36));
    if (st(&vm[0].vcpu[2]) != VCPU_RUNNABLE)
        fail("a CPU_OFF moved an SPI to its new route and notified the old one", __LINE__);
}

/* What vCPU 0, on pCPU0, does that vCPU 1, bound to pCPU1, has to see: an
 * interrupt sent, one that waits made deliverable, one listed made more
 * urgent, one listed cleared. */
enum { KW_SPI, KW_SGI, KW_ISPENDR, KW_CTLR, KW_EN, KW_PRIO = KW_EN + NR_EN, KW_CLEAR, KW_NR };
static const char *const kw_name[KW_NR] = {
    "a device's SPI", "an SGI", "GICD_ISPENDR", "GICD_CTLR", "GICR_ISENABLER0", "GICR_IGROUPR0",
    "GICD_ISENABLER", "GICD_IGROUPR", "GICD_IPRIORITYR", "GICD_ICPENDR" };
static u32 kw_id(u32 w) { return w >= KW_EN && w < KW_PRIO ? en_reg[w - KW_EN].id : w == KW_SGI ? 3U : 36U; }
/* up to that: no kick is left, and vCPU 1 or VM1's vCPU is current on pCPU1 */
static void kw_setup(u32 w, bool current)
{
    struct vcpu *t = &vm[0].vcpu[1];

    setup();
    on(0);
    reroute(0, 36, 1);
    wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0xA0);
    if (w == KW_CTLR)
        wr(true, VGICD_CTLR, 4, 0);
    if (w >= KW_EN && w < KW_PRIO)
        en_write(w - KW_EN, 1, false);
    if (w >= KW_CTLR) {
        if (kw_id(w) >= 32U)
            vgic_inject_spi(t, 36);
        else
            vgic_sgi_putback(t, 1U << 3);
    }
    on(1);
    __atomic_store_n(&kick, 0U, RLX);
    vgic_flush(t);
    FZ(listed_on(1, kw_id(w)) == (w >= KW_PRIO));
    if (!current)
        switch_in(1, on_pcpu(1, 1));
    FZ((cur(1) == t) == current);
    on(0);
}
static void kw_do(u32 w)
{
    if (w == KW_SPI)
        vgic_inject_spi(&vm[0].vcpu[1], 36);
    else if (w == KW_SGI)
        vgic_sgi_trap((3ULL << 24) | 2U, true);
    else if (w == KW_ISPENDR)
        wr(true, VGICD_ISPENDR_BASE + 4U, 4, 1U << 4);
    else if (w == KW_CTLR)
        wr(true, VGICD_CTLR, 4, 2);
    else if (w < KW_PRIO)
        en_write(w - KW_EN, 1, true);
    else if (w == KW_PRIO)
        wr(true, VGICD_IPRIORITYR_BASE + 36U, 1, 0x20);
    else
        wr(true, VGICD_ICPENDR_BASE + 4U, 4, 1U << 4);
}
/* it is all in memory: a switch-in that looks from now on finds it */
static bool kw_stored(u32 w)
{
    const struct vcpu *t = &vm[0].vcpu[1];
    const u32 id = kw_id(w);

    if (w == KW_PRIO)
        return (vm[0].arch.vgicd.ipriorityr[36U / 4U] & 0xFFU) == 0x20U;
    if (w == KW_CLEAR)
        return clr_asked(t, 36) || (t->arch.ich_lr[1] | t->arch.ich_lr[2] | t->arch.ich_lr[3]) >> 62 == 0U;
    return vgicv3_irq_enabled(0, 1, id) && (__atomic_load_n(&vm[0].arch.vgicd.ctlr, RLX) & 2U) != 0U &&
           (id < 32U ? (__atomic_load_n(&t->arch.sgi_pending, RLX) & (1U << id)) != 0U : pend_on(t, id));
}
/* vCPU 1's list registers, live on pCPU1, tell of it */
static bool kw_seen(u32 w)
{
    for (u32 j = 1; w == KW_PRIO && j < 4U; j++)
        if (LR_ST(live(1)[j]) == 1U && LR_ID(live(1)[j]) == 36U)
            return LR_PRIO(live(1)[j]) == 0x20U;
    return listed_on(1, kw_id(w)) == (w != KW_CLEAR);
}

/* pCPU1 is kicked if vCPU 1 is current there. If it is not, another VM's
 * guest keeps its time, and vCPU 1's switch-in finds all by itself. */
static void case_kick_if_current(void)
{
    for (u32 w = 0; w < KW_NR; w++) {
        const char *what = NULL;

        kw_setup(w, true);
        kw_do(w);
        if ((__atomic_load_n(&kick, RLX) & 2U) == 0U)
            what = "a vCPU current on another pCPU is not kicked";
        on(1);
        kick_take(1);
        if (what == NULL && !kw_seen(w))
            what = "a vCPU took the kick and does not have it";
        if (what == NULL) {
            kw_setup(w, false);
            kw_do(w);
            if (__atomic_load_n(&kick, RLX) != 0U)
                what = "a pCPU is kicked, another VM's vCPU current there";
            on(1);
            __atomic_store_n(&kick, 0U, RLX);
            switch_in(1, &vm[0].vcpu[1]);
            if (what == NULL && !kw_seen(w))
                what = "a vCPU switched in later does not have it";
        }
        if (what != NULL) {
            fail(what, __LINE__);
            printf("  %s\n", kw_name[w]);
        }
    }
}

/* vCPU 1 is switched in at the n-th barrier, or the n-th lock, of vCPU 0's
 * way through each: it finds it, or is kicked. And one barrier has it all in
 * memory before, the look at who is current after it: without, on arm64 both
 * could read the old values. */
static u32 kw_now, bars_left;
static bool kw_was, kw_ran;
static void kw_switch(void)
{
    on(1);
    kw_was = kw_stored(kw_now);
    switch_in(1, &vm[0].vcpu[1]);
    kw_ran = true;
}
static void kw_barrier(void)
{
    if (bars_left-- != 0U)
        host_on_barrier = kw_barrier;       /* not yet: the next one */
    else
        hook_run(kw_switch);
}
static void kw_lock(void) { hook_run(kw_switch); }
static void case_kick_or_seen(void)
{
    for (u32 w = 0; w < KW_NR; w++) {
        bool stored = false, lost = false;

        for (u32 locks = 0; locks < 2U; locks++)
            for (u32 n = 0; !lost; n++) {
                kw_setup(w, false);
                kw_now = w;
                kw_ran = false;
                if (locks != 0U) {
                    any_left = n;
                    __atomic_store_n(&on_any_lock, kw_lock, RLX);
                } else {
                    bars_left = n;
                    host_on_barrier = kw_barrier;
                }
                kw_do(w);
                __atomic_store_n(&on_any_lock, NULL, RLX);
                FZ(landed());
                host_on_barrier = NULL;
                if (!kw_ran)
                    break;
                /* kicked: the look came after this barrier */
                stored = stored || (locks == 0U && kw_was && (__atomic_load_n(&kick, RLX) & 2U) != 0U);
                on(1);
                kick_take(1);
                lost = !kw_seen(w);
                if (lost) {
                    fail("a vCPU switched in meanwhile is not kicked and does not have it", __LINE__);
                    printf("  %s, at %s %u\n", kw_name[w], locks != 0U ? "lock" : "barrier", n);
                }
            }
        if (!stored && !lost) {
            fail("no barrier between a store for a vCPU and the look whether it is current", __LINE__);
            printf("  %s\n", kw_name[w]);
        }
    }
}

/* The other half: vCPU 1's switch-in has a barrier between its cur_vcpu and
 * its look at what waits. A sender right there sees it current. */
static bool rs_early;
static u32 rs_kick;
static void rs_send(void)
{
    rs_early = cur(1) == &vm[0].vcpu[1] && !listed_on(1, 37);
    on(0);
    vgic_inject_spi(&vm[0].vcpu[1], 36);
    rs_kick = __atomic_load_n(&kick, RLX) & 2U;
}
static void rs_barrier(void) { hook_run(rs_send); }
static void case_switch_in_barrier(void)
{
    struct vcpu *t = &vm[0].vcpu[1];

    kw_setup(KW_SPI, false);
    reroute(0, 37, 1);
    vgic_inject_spi(t, 37);
    __atomic_store_n(&kick, 0U, RLX);
    on(1);
    rs_early = false;
    rs_kick = 0;
    host_on_barrier = rs_barrier;
    switch_in(1, t);
    FZ(landed());
    host_on_barrier = NULL;
    if (!rs_early)
        fail("a switch-in has no barrier between its cur_vcpu and its look at the pending sets", __LINE__);
    else if (rs_kick == 0U)
        fail("a sender does not kick a vCPU it sees current, on its way in", __LINE__);
    kick_take(1);
    FZ(listed_on(1, 36) && listed_on(1, 37));
}

/* PSCI CPU_SUSPEND (vpsci.c) on this vGIC: the rest of what it calls */
static jmp_buf unwind;
void hv_restore(void) { longjmp(unwind, 1); }
void vcpu_arch_block(struct vcpu *v) { vgic_block(v); }
void sched_yield_cur(void) { }
void sched_enqueue(struct vcpu *v) { (void)v; FZ(!"queued by a CPU_SUSPEND"); }
void cpu_arch_kick(u32 pcpu) { gic_kick_pcpu(pcpu); }
void vm_guest_stop(struct vm *m, u32 event) { (void)m; (void)event; FZ(!"stopped by a CPU_SUSPEND"); }
static void suspend(void)
{
    static struct arch_regs r;

    r.x[0] = PSCI_CPU_SUSPEND_64;
    if (setjmp(unwind) == 0)
        psci_handle(&r);
    FZ(r.x[0] == PSCI_RET_SUCCESS);
}

/* vCPU 1 calls CPU_SUSPEND, IRQs masked, with an interrupt waiting that no
 * flush will place, so none will wake it: it must not stay blocked.
 *   listed: SPI 36 sits pending in a list register already;
 *   full:   SGI 3 waits in the set, the three list registers all Active;
 *   shared: SPI 36 waits disabled; another VM's vCPU then runs here, and
 *           takes the kick when vCPU 0 enables 36. */
static void case_suspend_pending(const char *how)
{
    struct vcpu *t = &vm[0].vcpu[1];
    u32 id = how[0] == 'f' ? 3U : 36U;

    setup();
    on(0);
    reroute(0, 36, 1);
    if (how[0] == 's')
        wr(true, VGICD_ICENABLER_BASE + 4U, 4, 1U << 4);
    on(1);
    if (how[0] == 'f') {
        for (u32 j = 1; j < 4U; j++)
            live(1)[j] = ICH_LR_STATE_ACTIVE | ICH_LR_GROUP1 | (3U + j);
        on(0);
        vgic_sgi_trap((3ULL << 24) | 2U, true);
        on(1);
    } else {
        vgic_inject_spi(t, 36);
    }
    kick_take(1);
    FZ(st(t) == VCPU_RUNNING && listed_on(1, id) == (how[0] == 'l'));
    suspend();
    if (how[0] == 's') {
        __atomic_store_n(&percpu[1].cur_vcpu, on_pcpu(1, 1), __ATOMIC_SEQ_CST);
        on(0);
        wr(true, VGICD_ISENABLER_BASE + 4U, 4, 1U << 4);
        on(1);
    }
    kick_take(1);
    if (st(t) != VCPU_RUNNABLE) {
        fail("a CPU_SUSPEND with an interrupt waiting left its vCPU blocked", __LINE__);
        printf("  %s: INTID %u %s\n", how, id, how[0] == 'l' ? "in a list register" : "in the pending set");
    }
}

/* A guest with EOImode 1 ends a passed-through line by ICC_DIR_EL1, which
 * EL2 issues for it. The flush in the same trap acknowledges a release that
 * came meanwhile (pt_seen), and ptdev then gives the line to another VM: a
 * DIR still under way would end that VM's interrupt. So a barrier between
 * the two (its kind, and the isb before it, only the disassembly shows). */
static u32 dirs, dir_ends, dir_seen;
static void dir_end(void)                   /* the first barrier after the DIR */
{
    dir_ends++;
    dir_seen = vm[0].vcpu[0].pt_seen;
}
static void dir_sent(u32 i)
{
    FZ(i == PHYS0);
    dirs++;
    host_on_barrier = dir_end;
}
static void case_dir_before_release_ack(void)
{
    const u32 id = pt_virt(0, 0);
    struct vcpu *v = &vm[0].vcpu[0];
    u32 was, slot = 0;

    setup();
    on(0);
    FZ(ptdev_assign(&vm[0], PHYS0, id, false) == 0);
    reroute(0, id, 0);
    dev_raise(0, 0);
    FZ(phys_take(0));
    kick_take(0);
    for (u32 j = 1; j < 4U; j++)
        if (LR_ID(live(0)[j]) == id)
            slot = j;
    FZ(slot != 0U && LR_ST(live(0)[slot]) == 1U && (live(0)[slot] & ICH_LR_HW) != 0ULL);
    /* acknowledged, and its priority dropped by the EOI */
    live(0)[slot] = (live(0)[slot] & ~(3ULL << 62)) | ICH_LR_STATE_ACTIVE;
    pc[0].sr[FZ_SR_ICH_VMCR_EL2] |= ICH_VMCR_VEOIM;
    was = v->pt_seen;
    vm[0].pt_gen++;                         /* another line's release */
    dirs = dir_ends = 0;
    on_dir = dir_sent;
    vgic_deactivate(id);
    on_dir = NULL;
    host_on_barrier = NULL;
    FZ(dirs == 1U && v->pt_seen == vm[0].pt_gen && v->pt_seen != was);
    if (dir_ends == 0U)
        fail("no barrier after a DIR EL2 issued for its guest: a release is acknowledged with it under way",
             __LINE__);
    else if (dir_seen != was)
        fail("a release is acknowledged before the barrier after a DIR EL2 issued for its guest", __LINE__);
    on(2);
    ptdev_release_vm(&vm[0]);
}

/* vCPU 0's ICPENDR of a passed-through line that waits for vCPU 1, or its
 * reroute to it, with VM1's vCPU current on pCPU1: the line stays disabled
 * till vCPU 1 is switched in. vCPU 1 current by the barrier in the write:
 * enabled at once, for its switch-in may have looked before. */
static bool hs_ran, hs_in_time;
static void hs_current(void)                /* no more of a switch-in: the write holds pt_lock */
{
    hs_ran = true;
    hs_in_time = pg[0].en == 0U;            /* past the disable */
    __atomic_store_n(&percpu[1].cur_vcpu, &vm[0].vcpu[1], __ATOMIC_SEQ_CST);
}
static void (*hs_hook)(void);
static void hs_barrier(void)                /* the bars_left-th from now */
{
    if (bars_left-- != 0U)
        host_on_barrier = hs_barrier;
    else
        hook_run(hs_hook);
}
static void hs_at_barrier(u32 n, void (*f)(void))
{
    hs_ran = false;
    hs_hook = f;
    bars_left = n;
    host_on_barrier = hs_barrier;
}
static void hs_setup(u32 id, bool route)
{
    setup();
    on(0);
    FZ(ptdev_assign(&vm[0], PHYS0, id, false) == 0);
    reroute(0, id, route ? 0 : 1);
    switch_in(1, on_pcpu(1, 1));
    on(1);
    if (!route) {
        dev_raise(0, 0);
        FZ(phys_take(1) && pend_on(&vm[0].vcpu[1], id) && pg[0].act != 0U);
    }
    on(0);
}
static void hs_write(u32 id, bool route)
{
    if (route)
        reroute(0, id, 1);
    else
        wr(true, VGICD_ICPENDR_BASE + 4U * (id / 32U), 4, 1U << (id % 32U));
}
static void hs_end(void)
{
    on(2);
    ptdev_release_vm(&vm[0]);
}
static void case_hold_or_open(bool route)
{
    const u32 id = pt_virt(0, 0);
    bool opened = false;

    hs_setup(id, route);
    hs_write(id, route);
    if (pg[0].en != 0U)
        fail("a line is enabled for a vCPU that is not current", __LINE__);
    switch_in(0, on_pcpu(1, 0));            /* its sibling's opens nothing */
    switch_in(0, &vm[0].vcpu[0]);
    if (pg[0].en != 0U)
        fail("a line is enabled by the switch-in of another vCPU than its own", __LINE__);
    on(1);
    switch_in(1, &vm[0].vcpu[1]);
    if (pg[0].en == 0U || pg[0].act != 0U)
        fail("a line stays disabled for a vCPU switched in", __LINE__);
    hs_end();
    hs_ran = true;
    for (u32 n = 0; hs_ran; n++) {
        hs_setup(id, route);
        hs_at_barrier(n, hs_current);
        hs_write(id, route);
        host_on_barrier = NULL;
        opened = opened || (hs_ran && hs_in_time && pg[0].en != 0U);
        hs_end();
    }
    if (!opened)
        fail("no barrier between holding a line and the look whether its vCPU is current", __LINE__);
}

/* Two lines wait for a vCPU each, neither current: the switch-in of one
 * enables its line, and the other line is not forgotten. */
static void case_hold_two(void)
{
    setup3();
    for (u32 l = 0; l < 2U; l++) {
        FZ(ptdev_assign(&vm[0], PHYS0 + l, pt_virt(0, l), l != 0U) == 0);
        reroute(0, pt_virt(0, l), 2);
        on(l);
        switch_in(l, on_pcpu(1, l));
        on(2);
    }
    for (u32 l = 0; l < 2U; l++)
        reroute(0, pt_virt(0, l), l);
    for (u32 c = 0; c < 2U; c++) {
        on(c);
        switch_in(c, &vm[0].vcpu[c]);
        if (pg[c].en == 0U)
            fail("a line stays disabled, its vCPU switched in, after another's was", __LINE__);
    }
    on(3);
    ptdev_release_vm(&vm[0]);
}

/* Two siblings route one line at once: vCPU 2 writes IROUTER to itself when
 * vCPU 0, that routes it to vCPU 1, has written the physical route. vCPU 2 is
 * current, but the line still points at pCPU1, where VM1 runs. */
static pthread_t sib;
static void *sib_run(void *a)
{
    (void)a;
    on(2);
    reroute(0, pt_virt(0, 0), 2);
    return NULL;
}
static void sib_reroutes(void)
{
    FZ(pthread_create(&sib, NULL, sib_run, NULL) == 0);
    while (vgicd_spi_target(&vm[0], pt_virt(0, 0)) != 2U)   /* then it waits for pt_lock */
        ;
}
static void case_two_reroutes(void)
{
    const u32 id = pt_virt(0, 0);

    setup3();
    on(0);
    FZ(ptdev_assign(&vm[0], PHYS0, id, false) == 0);
    on(1);
    switch_in(1, on_pcpu(1, 1));
    on(0);
    stolen = false;
    at_route = sib_reroutes;
    reroute(0, id, 1);
    FZ(at_route == NULL && pthread_join(sib, NULL) == 0);
    if (stolen)
        fail("a line is enabled for a sibling's new route before it points there", __LINE__);
    if (pg[0].en == 0U || pg[0].route != 2U)
        fail("of two reroutes the later leaves the line disabled or routed elsewhere", __LINE__);
    on(3);
    ptdev_release_vm(&vm[0]);
}

/* The same with the sibling between its IROUTER store and pt_lock: an ICPENDR,
 * or the switch-in of the new target, enables the line at that one's pCPU. */
static void case_reroute_not_done(bool held)
{
    const u32 id = pt_virt(0, 0);

    hs_setup(id, held);
    if (held)
        reroute(0, id, 1);
    __atomic_store_n(&vm[0].arch.vgicd.irouter[id - 32U], 0ULL, RLX);
    stolen = false;
    if (held) {
        switch_in(0, on_pcpu(1, 0));
        switch_in(0, &vm[0].vcpu[0]);
    } else {
        hs_write(id, false);
    }
    if (stolen || pg[0].en == 0U || pg[0].route != 0U)
        fail("a line is enabled where its last target runs, not its new one", __LINE__);
    hs_end();
}

/* The same of vCPU 1's PPI 27, enabled by vCPU 0: pCPU1's stays disabled, as
 * VM1's vCPU there has it, till vCPU 1 is switched in or current. */
static void vh_current(void)
{
    hs_ran = true;
    hs_in_time = !__atomic_load_n(&vm[0].vcpu[1].arch.timer_ppi_masked, RLX);
    __atomic_store_n(&percpu[1].cur_vcpu, &vm[0].vcpu[1], __ATOMIC_SEQ_CST);
}
static void vh_setup(void)
{
    struct vcpu *b = on_pcpu(1, 1);

    setup();
    vt_wr(1, VGICR_ICENABLER0);
    on(1);
    switch_in(1, b);
    wr(false, sgi_frame(b->vcpu_idx, VGICR_ICENABLER0), 4, VT_BIT);
    on(0);
    FZ(pc[1].ppi_en[VT] == 0U && vm[0].vcpu[1].arch.timer_ppi_masked && b->arch.timer_ppi_masked);
}
static void case_vtimer_enable_not_current(void)
{
    bool opened = false;

    vh_setup();
    vt_wr(0, VGICR_ISENABLER0);
    if (pc[1].ppi_en[VT] != 0U)
        fail("PPI 27 is enabled on a pCPU for a vCPU that is not current there", __LINE__);
    on(1);
    switch_in(1, &vm[0].vcpu[1]);
    if (pc[1].ppi_en[VT] == 0U)
        fail("PPI 27, enabled by a sibling, stays off for a vCPU switched in", __LINE__);
    hs_ran = true;
    for (u32 n = 0; hs_ran; n++) {
        vh_setup();
        hs_at_barrier(n, vh_current);
        vt_wr(0, VGICR_ISENABLER0);
        host_on_barrier = NULL;
        opened = opened || (hs_ran && hs_in_time && pc[1].ppi_en[VT] != 0U);
    }
    if (!opened)
        fail("no barrier between PPI 27's flag and the look whether its vCPU is current", __LINE__);
}

/* Both vCPUs on pCPU1, PPI 27 disabled by both; vCPU 0, there, enables vCPU
 * 1's: not physically, and vCPU 1's switch-in must not take it for done. */
static void case_vtimer_enable_same_pcpu(void)
{
    static const struct vm_config same = { .vcpu_pcpu = { 1, 1 }, .nr_vcpus = 2,
                                           .load_order = VM_LOAD_POST_LAUNCHED,
                                           .mem_base = RAM, .mem_size = RAM_SZ };

    setup();
    vm[0].config = &same;
    percpu[0].cur_vcpu = NULL;
    vt_wr(1, VGICR_ICENABLER0);
    on(1);
    switch_in(1, &vm[0].vcpu[0]);
    wr(false, sgi_frame(0, VGICR_ICENABLER0), 4, VT_BIT);
    FZ(pc[1].ppi_en[VT] == 0U);
    vt_wr(1, VGICR_ISENABLER0);
    if (pc[1].ppi_en[VT] != 0U)
        fail("PPI 27 is enabled for a sibling on the same pCPU, not current", __LINE__);
    switch_in(1, &vm[0].vcpu[1]);
    if (pc[1].ppi_en[VT] == 0U)
        fail("PPI 27, enabled by a sibling on the same pCPU, stays off", __LINE__);
    vm[0].config = &cfg[0];
}

/* lock_set: what VM m's guest on pCPU p makes the vGIC lock, nothing passed through */
static u32 vm_locks(u32 p, u32 m)
{
    struct vcpu *v = on_pcpu(m, p);
    u32 c = v->vcpu_idx;

    on(p);
    switch_in(p, v);
    lock_sets = 0;
    vgic_sgi_trap(1ULL << c | 5ULL << 24, true);            /* to itself: pend, flush */
    vgic_sgi_trap(1ULL << (c ^ 1U) | 5ULL << 24, true);     /* to its sibling */
    wr(false, sgi_frame(c, VGICR_ISPENDR0), 4, 1U << 3);
    wr(false, sgi_frame(c, VGICR_ICPENDR0), 4, 1U << 3);
    vgic_inject_spi(v, SPI0 + 16U * m + 2U);
    vgic_sgi_return(v, 1U << 4);
    vgic_block(v);
    vgic_restore(v);
    return lock_sets;
}
/* Another VM's guest cannot make this one's interrupts wait for a lock. */
static void case_no_lock_shared_by_vms(void)
{
    u32 *a[64], na, nb;

    setup();
    na = vm_locks(0, 0);
    memcpy(a, lock_set, sizeof(a));
    nb = vm_locks(1, 1);
    FZ(na > 8U && nb > 8U && na < 64U && nb < 64U);
    for (u32 i = 0; i < na * nb; i++)
        if (a[i / nb] == lock_set[i % nb]) {
            fail("two VMs take one lock in the interrupt path", __LINE__);
            return;
        }
}

/* vCPU 1's flush is about to hand SGI 3 back as vCPU 0's whole ICPENDR0
 * clears it: the clear's record is looked at under the lock, or it returns. */
static void wipe3(void)
{
    on(0);
    wr(false, sgi_frame(1, VGICR_ICPENDR0), 4, 1U << 3);
}
static void case_clear_before_return(void)
{
    setup();
    on(1);
    at_lock(&vm[0].vcpu[1].arch.spi_lock.next, wipe3);
    vgic_sgi_return(&vm[0].vcpu[1], 1U << 3);
    if (!landed())
        fail("an SGI is handed back without its vCPU's spi_lock", __LINE__);
    else if ((vm[0].vcpu[1].arch.sgi_pending & (1U << 3)) != 0U)
        fail("a cleared SGI handed back by a flush", __LINE__);
}

/* SGI 3 sent after a clear and listed before that clear's kick: it stays. */
static void flush_then_kick(void)
{
    on(1);
    vgic_flush(&vm[0].vcpu[1]);
    kick_take(1);
    on(0);
}
static void case_send_after_clear(void)
{
    setup();
    wipe3();
    on_unlock = flush_then_kick;
    __atomic_store_n(&unlock_at, &vm[0].vcpu[1].arch.spi_lock, RLX);
    vgic_sgi_trap((3ULL << 24) | 2U, true);
    if (!listed_on(1, 3))
        fail(unlock_at != NULL ? "an SGI is pended without its target's spi_lock" : "SGI lost to an older clear", __LINE__);
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

int main(void)
{
    u32 rounds = (u32)env("VGICRACE_ROUNDS", 4);

    seed = env("VGICRACE_SEED", (u64)time(NULL));
    tracing = getenv("VGICRACE_TRACE") != NULL;
    ops = (u32)env("VGICRACE_OPS", 20000);
    delay = (u32)env("VGICRACE_DELAY", 100);
    if (env("VGICRACE_DIRECTED", 1) != 0U) {
        (void)alarm(60);                    /* a deadlock ends the run */
        case_clear_two_copies();
        case_clear_cpu_off();
        case_clear_saved_read();
        case_clear_keeps_target_record();
        case_off_strands_evicted();
        case_off_late_raise();
        case_off_strands_lpi();
        case_off_hands_once();
        case_off_hands_past_off(false);
        case_off_hands_past_off(true);
        case_msi_across_its_cmd();
        case_clear_off_two_copies();
        case_clear_between_flushes(36);
        case_clear_between_flushes(3);
        case_clear_handed_before_record();
        case_send_after_clear_handed();
        case_send_after_clear_then_off(false);
        case_send_after_clear_then_off(true);
        case_send_after_clear_blocks();
        case_clear_in_init();
        case_off_lpi_past_off();
        case_enable_racing_send();
        case_enable_racing_retract();
        case_raise_after_dropped_copy();
        case_level_after_dropped_copy();
        case_wake_movi();
        case_wake_icactiver();
        case_wake_icactiver_pt();
        case_wake_icactiver0();
        case_new_across_two_offs(true);
        case_new_across_two_offs(false);
        case_clear_in_reroute();
        case_move_notifies();
        case_kick_if_current();
        case_kick_or_seen();
        case_switch_in_barrier();
        case_hold_or_open(false);
        case_hold_or_open(true);
        case_hold_two();
        case_two_reroutes();
        case_reroute_not_done(false);
        case_reroute_not_done(true);
        for (u32 off = 0; off < 2U; off++) {
            case_vtimer_enable_in_switch(off != 0U);
            case_vtimer_enable_in_irq(off != 0U);
            case_vtimer_masked_irq(off != 0U);
        }
        case_vtimer_enable_barrier();
        case_vtimer_enable_not_current();
        case_vtimer_enable_same_pcpu();
        case_vtimer_icactiver0();
        case_suspend_pending("listed");
        case_suspend_pending("full");
        case_suspend_pending("shared");
        case_dir_before_release_ack();
        case_no_lock_shared_by_vms();
        case_clear_before_return();
        case_send_after_clear();
        (void)alarm(0);
    }
    for (u32 i = 0; i < rounds && bad == 0U; i++, seed++)
        run();
    printf("vgic_race: seed %llu, %u rounds x %u steps x %u pCPUs: %llu acks, %llu kicks, "
           "%llu acks after a clear and a later send\n", (unsigned long long)(seed - 1U), rounds, ops, NP,
           (unsigned long long)n_ack, (unsigned long long)n_kick,
           (unsigned long long)n_stale_tol);
    printf("  passthrough: %llu taken, %llu linked acks, %llu level serviced, %llu binds, %llu refused; "
           "%llu device model level serviced\n", (unsigned long long)n_pt,
           (unsigned long long)n_pt_ack, (unsigned long long)n_pt_lvl, (unsigned long long)n_bind,
           (unsigned long long)n_busy, (unsigned long long)n_dm_lvl);
    printf("  vITS: %llu guest operations, %llu MSIs translated, %llu dropped, %llu LPIs taken, "
           "%llu from garbled tables\n", (unsigned long long)n_its, (unsigned long long)n_msi,
           (unsigned long long)n_drop, (unsigned long long)n_lpi, (unsigned long long)n_garb);
    FZ(rounds == 0U || bad != 0U || (n_pt_ack != 0U && n_pt_lvl != 0U && n_bind != 0U && n_dm_lvl != 0U &&
                                     n_lpi != 0U && n_msi != 0U && n_drop != 0U));
    if (bad != 0U) {
        printf("FAIL vgic_race: %llu failures\n", (unsigned long long)bad);
        return 1;
    }
    printf("PASS vgic_race\n");
    return 0;
}
