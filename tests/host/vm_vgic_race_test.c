/* SPDX-License-Identifier: BSD-3-Clause */
/* A guest reset, or destroyed and created again, by the Service VM
 * (vm_lifecycle.c) while its two vCPUs run on the real virtual GIC
 * (vgic.c, vgic_v3_mmio.c, vgic_sgi.c, vgic_lr_place.c) and its lines fire:
 * the device model's (virq.c, under irq_lock as HC_VM_IRQLINE) and a
 * passed-through edge SPI (ptdev.c, bound and released meanwhile), one
 * thread per pCPU, under ThreadSanitizer. The arch hooks the lifecycle
 * calls are arm64's vGIC parts (guest/vm.c), the physical GIC a flag set
 * per SPI. A teardown pauses the guest first: each vCPU pCPU saves its
 * vCPU at its safe point (vgic_save) and waits; vgic_vm_reset runs at the
 * reset, the pending sets go at vcpu_arch_destroy.
 * Checked:
 *   - TSan: no data race;
 *   - an SPI is taken by the guest only if this boot enabled it, and (but
 *     the passed-through one, which may fire again for the next guest) only
 *     if this boot sent it; an LPI (its vITS: MSIs from the device thread,
 *     the guest's own commands) only if this boot sent it;
 *   - a HW list register links only the line bound to this VM;
 *   - a released line is left disabled and inactive at the GIC.
 * VMVGIC_OPS: the service calls; VMVGIC_SEED. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <mmio.h>
#include <board.h>
#include <virq.h>
#include <ptdev.h>
#include <io_req.h>
#include <sched.h>
#include <cpu.h>
#include "vgic.h"
#include "vgic_sgi.h"
#include "vgic_its.h"
#include "vgic_v3_mmio.h"
#include "gic_v3.h"
#include <arch/sysreg.h>   /* last: the shim's register file */

#define RLX   __ATOMIC_RELAXED
#define NP    4U             /* 0: Service VM, 1-2: VM1's vCPUs, 3: the device */
#define SPI0  40U            /* VM1's SPIs 40..47 */
#define PTV   44U            /* the passed-through one, from */
#define PHYS  80U
#define DML   41U            /* the device model's line */
/* its RAM, holding its vITS tables (a static VM given a PCI function) */
#define RAM    0x40000000ULL
#define RAM_SZ 0x20000ULL
#define PA     0x880000000ULL
#define VTR   ((4ULL << 29) | (4ULL << 26) | 3ULL)
#define VMCR_BOOT  ((0xFFULL << 24) | (1ULL << 1))
#define LR_ST(lr)  ((u32)((lr) >> 62))
#define LR_ID(lr)  ((u32)((lr) & ICH_LR_VINTID_MASK))
#define LR_PRIO(lr) ((u32)(((lr) >> ICH_LR_PRIO_SHIFT) & 0xFFULL))

struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0 }, .nr_vcpus = 1 },
    [1] = { .vcpu_pcpu = { 1, 2 }, .nr_vcpus = 2, .mem_base = RAM, .mem_size = RAM_SZ, .ram_pa = PA,
            .arch.pt_bdf = { 0x10 } },
};
struct percpu percpu[NR_CPUS];
_Thread_local struct percpu *host_this_percpu;
static _Thread_local u32 me;
static _Thread_local u64 rng;

static u64 bad;
#define FZ(c) do { if (!(c) && __atomic_fetch_add(&bad, 1, RLX) < 8U) \
                       printf("FAIL line %d: %s\n", __LINE__, #c); } while (0)

static u32 rnd(u32 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (u32)(rng % n);
}
static u64 seed;
static void on(u32 p)
{
    me = p;
    host_this_percpu = &percpu[p];
    rng = seed * 0x9E3779B97F4A7C15ULL + p + 1U;
}

/* ---- the hardware ------------------------------------------------------ */
static struct { u64 sr[FZ_SR_NR]; } pc[NR_CPUS];        /* its thread only */
static u8 p_en[1020], p_act[1020], p_pend[1020];        /* the distributor */
static u32 kick;
static u64 *live(u32 p) { return &pc[p].sr[FZ_SR_ICH_LR0_EL2]; }

u64 fz_sysreg_read(enum fz_sysreg r) { return r == FZ_SR_ICH_VTR_EL2 ? VTR : pc[me].sr[r]; }
void fz_sysreg_write(enum fz_sysreg r, u64 v) { if (r != FZ_SR_ICH_VTR_EL2) pc[me].sr[r] = v; }
static void pset(u8 *a, u32 i, u8 v) { if (i < 1020U) __atomic_store_n(&a[i], v, RLX); }
void gic_spi_config(u32 i, bool level, u32 pcpu)
{
    (void)level; (void)pcpu;
    pset(p_en, i, 0);
    pset(p_pend, i, 0);
    pset(p_en, i, 1);
}
void gic_spi_route(u32 i, u32 pcpu) { (void)i; (void)pcpu; }
void gic_spi_enable(u32 i) { pset(p_en, i, 1); }
static void reroute_hold(u32 i);
void gic_spi_disable(u32 i) { pset(p_en, i, 0); reroute_hold(i); }
void gic_spi_clear_active(u32 i) { pset(p_act, i, 0); }
void gic_spi_set_pending(u32 i) { pset(p_pend, i, 1); }
void gic_spi_clear_pending(u32 i) { pset(p_pend, i, 0); }
bool gic_spi_pending(u32 i) { return i < 1020U && __atomic_load_n(&p_pend[i], RLX) != 0U; }
void gic_priority_drop(u32 i) { (void)i; }
void gic_deactivate(u32 i) { pset(p_act, i, 0); }
void gic_ppi_set_enable(u32 cpu, u32 i, bool en) { (void)cpu; (void)i; (void)en; }
bool gic_ppi_get_active(u32 cpu, u32 i) { (void)cpu; (void)i; return false; }
void gic_ppi_set_pending(u32 cpu, u32 i, bool p) { (void)cpu; (void)i; (void)p; }
void gic_ppi_set_active(u32 cpu, u32 i, bool a) { (void)cpu; (void)i; (void)a; }
void gic_kick_pcpu(u32 cpu) { __atomic_fetch_or(&kick, 1U << (cpu % NP), __ATOMIC_RELEASE); }

/* ---- the arch: arm64's vGIC parts of guest/vm.c ------------------------- */
static u32 gen;                 /* boots of VM1: a teardown's vcpu_arch_destroy moves it */
int vm_arch_create(struct vm *m) { vgic_vm_init(m); return 0; }
void vcpu_arch_destroy(struct vcpu *v)
{
    spin_lock(&v->arch.spi_lock);
    for (u32 i = 0; i < VGIC_SPI_WORDS; i++)
        __atomic_store_n(&v->arch.spi_pend[i], 0ULL, RLX);
    spin_unlock(&v->arch.spi_lock);
    for (u32 i = 0; i < 4U; i++)
        v->arch.ich_lr[i] = 0;
    if (v->vcpu_idx == 0U)
        __atomic_add_fetch(&gen, 1, RLX);
}
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    (void)cfg;
    if (v->vcpu_idx == 0U)
        vgic_vm_reset(v->owner);
    vgic_init(v);
}
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    /* no raise reads an EMPTY VM's vGIC: a create may be zeroing it */
    FZ(m == NULL || __atomic_load_n(&m->lc, RLX) != VM_LC_EMPTY);
    return m == NULL || virq < 32U || virq > 1019U ? NULL : &m->vcpu[vgicd_spi_target(m, virq)];
}
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    if ((flags & VIRQ_RAISE_RESAMPLE) != 0U && virq < VGIC_SPI_WORDS * 64U)
        __atomic_fetch_or(&v->owner->arch.vgicd.resample[virq / 64U], 1ULL << (virq % 64U), RLX);
    vgic_inject_spi(v, virq);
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
void vm_arch_ptdev_settle(struct vm *m, u32 g) { vgic_pt_settle(m, g); }
void vm_arch_ptdev_eoi(struct vm *m, u32 phys) { (void)m; (void)phys; }
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data, u64 *pa, u32 *pd)
{
    (void)m; (void)bdf; (void)idx; (void)k; (void)addr; (void)data; (void)pa; (void)pd;
    return -1;
}
void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k) { (void)bdf; (void)idx; (void)k; }
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }
int vm_arch_inject_msi(struct vm *m, u64 a, u64 d, u64 id) { (void)m; (void)a; (void)d; (void)id; return -1; }
void vm_arch_reset(struct vm *m) { (void)m; }
int vm_arch_destroy(struct vm *m) { (void)m; return 0; }
void vm_arch_dev_quiesce(struct vm *m) { (void)m; }
int vm_arch_tee(struct vm *m, bool on) { (void)m; (void)on; return 0; }
bool vm_arch_pmu_ok(void) { return true; }
bool vm_arch_pmu(const struct vm *m) { (void)m; return false; }
void iommu_vm_release(struct vm *m) { (void)m; }
void vuart_reset(struct vm *m) { (void)m; }
void vwdt_reset(struct vm *m) { (void)m; }
static mmio_handler_t gicd, gicr, gits;
static void *its_ctx;
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)len;
    if (base == BOARD_GIC_DIST_BASE)
        gicd = h;
    else if (base == BOARD_GIC_RDIST_BASE)
        gicr = h;
    else if (base == BOARD_GIC_ITS_BASE && m == &vm[1]) {
        gits = h;
        its_ctx = ctx;
    }
    return 0;
}

/* Stage-2: VM1's RAM window to its own; EL2 maps nothing outside */
static u64 ram[RAM_SZ / 8U];
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    if (m != &vm[1] || gpa < RAM || gpa >= RAM + RAM_SZ)
        return -1;
    *pa = PA + (gpa - RAM);
    return 0;
}
void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    FZ(pa >= PA && pa + len <= PA + RAM_SZ);
    return pa >= PA && pa + len <= PA + RAM_SZ ? (u8 *)ram + (pa - PA) : NULL;
}
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }

/* ---- the rest of the hypervisor ---------------------------------------- */
u64 cpu_arch_now(void) { return 0; }
u64 cpu_arch_timer_freq(void) { return 62500000ULL; }
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline) { (void)t; (void)pcpu; (void)deadline; }
void hv_timer_del(struct hv_timer *t) { (void)t; }
void cpu_arch_kick(u32 pcpu) { (void)pcpu; }
void cpu_arch_halt(void) { printf("FAIL: cpu_arch_halt\n"); exit(1); }
int printk(const char *fmt, ...) { (void)fmt; return 0; }
bool vm_is_service(const struct vm *v) { return v->id == 0U; }
void vm_service_upcall(void) {}
/* the teardowns run on a guest whose pCPUs wait at their safe point */
void vm_pause_query(const struct vm *v, bool *paused, bool *quiesced)
{
    (void)v;
    *paused = *quiesced = true;
}
bool vm_has_pcpu(const struct vm *v, u32 pcpu)
{
    for (u32 i = 0; i < (u32)v->config->nr_vcpus; i++)
        if (v->config->vcpu_pcpu[i] == pcpu)
            return true;
    return false;
}
bool vm_any_vcpu_on(const struct vm *v)
{
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        if (__atomic_load_n(&v->vcpu[i].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            return true;
    return false;
}

/* ---- the guest, on pCPU 1 or 2 ------------------------------------------ */
static u32 en_gen[1020], sent_gen[1020];    /* the boot that enabled / sent it */
static bool bound;                          /* PHYS is VM1's: the service's own */
static bool released;                       /* since its release returned */
static u32 pt_boot = ~0U;                   /* the boot PHYS was last bound in */
static struct { u32 act[16], nact; u8 aprio[16]; } g[3];
static pthread_mutex_t running[3] = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_MUTEX_INITIALIZER,
                                      PTHREAD_MUTEX_INITIALIZER };
static u32 want_pause, stop;
static bool loaded[3];
static u64 n_ack, n_hw, n_pt, n_dm, n_lpi, n_msi;     /* coverage */
/* LPIs of device 0's events 0..3 (8192..8195): the boot that sent one */
#define NEV 4U
static u32 lpi_gen[NEV];
static u64 steps;                       /* guest steps on vCPU0 */

static enum vcpu_state st(struct vcpu *v) { return __atomic_load_n(&v->state, __ATOMIC_ACQUIRE); }
static bool cas_st(struct vcpu *v, enum vcpu_state from, enum vcpu_state to)
{
    return __atomic_compare_exchange_n(&v->state, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void wr(u64 off, u32 size, u64 data)
{
    struct mmio_access a = { .offset = off, .size = (u8)size, .is_write = true, .data = data };

    (void)gicd(&a, NULL);
}

static void guest_ack(u32 p)
{
    u64 *lr = live(p);
    int best = -1;

    for (u32 j = 0; j < 4U; j++)
        if (LR_ST(lr[j]) == 1U && (lr[j] & ICH_LR_GROUP1) != 0ULL &&
            (best < 0 || LR_PRIO(lr[j]) < LR_PRIO(lr[best])))
            best = (int)j;
    if (best < 0 || g[p].nact >= 16U ||
        (g[p].nact != 0U && LR_PRIO(lr[best]) >= g[p].aprio[g[p].nact - 1U]))
        return;
    u32 id = LR_ID(lr[best]);
    bool pt = __atomic_load_n(&pt_boot, RLX) == gen;     /* bound at some time in this boot */

    if (id >= VGIC_LPI_BASE) {          /* sent in this boot, by its device or INT */
        FZ(id < VGIC_LPI_BASE + NEV && __atomic_load_n(&lpi_gen[(id - VGIC_LPI_BASE) % NEV], RLX) == gen);
        __atomic_fetch_add(&n_lpi, 1, RLX);
        lr[best] = (lr[best] & ~(3ULL << 62)) | ICH_LR_STATE_ACTIVE;
        g[p].act[g[p].nact] = id;
        g[p].aprio[g[p].nact++] = (u8)LR_PRIO(lr[best]);
        return;
    }
    FZ(id >= SPI0 && id < SPI0 + 8U);
    FZ(__atomic_load_n(&en_gen[id], RLX) == gen);   /* enabled by this boot */
    /* and sent in it -- the passed-through one also fires for the next guest */
    FZ((id == PTV && pt) || __atomic_load_n(&sent_gen[id], RLX) == gen);
    /* linked: the line this VM held in this boot (a list register keeps
     * the link of one released until its vCPU checks again) */
    if ((lr[best] & ICH_LR_HW) != 0ULL)
        FZ(id == PTV && ((lr[best] >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL) == PHYS && pt);
    __atomic_fetch_add((lr[best] & ICH_LR_HW) != 0ULL ? &n_hw : &n_ack, 1, RLX);
    lr[best] = (lr[best] & ~(3ULL << 62)) | ICH_LR_STATE_ACTIVE;
    g[p].act[g[p].nact] = id;
    g[p].aprio[g[p].nact++] = (u8)LR_PRIO(lr[best]);
}

static void guest_eoi(u32 p)
{
    u64 *lr = live(p);

    if (g[p].nact == 0U)
        return;
    u32 id = g[p].act[--g[p].nact];
    for (u32 j = 0; j < 4U; j++)
        if (LR_ID(lr[j]) == id && (lr[j] & ICH_LR_STATE_ACTIVE) != 0ULL) {
            if ((lr[j] & ICH_LR_HW) != 0ULL)        /* deactivates the physical one */
                gic_deactivate((u32)((lr[j] >> ICH_LR_PINTID_SHIFT) & 0x1FFFULL));
            lr[j] &= ~ICH_LR_STATE_ACTIVE;
            break;
        }
}

/* ---- its vITS: tables in its RAM, commands from vCPU 0 ------------------- */
#define DEVT  (RAM + 0x1000)
#define COLT  (RAM + 0x2000)
#define CMDQ  (RAM + 0x3000)
#define ITT   (RAM + 0x4000)
#define PROP  (RAM + 0x10000)
static u32 cw;                          /* the next command slot: vCPU 0's */
static void gw(u64 gpa, u64 v) { __atomic_store_n(&ram[(gpa - RAM) / 8U], v, RLX); }
static void its_wr(u64 off, u64 v)
{
    struct mmio_access a = { .offset = off, .size = 8, .is_write = true, .data = v };

    (void)gits(&a, its_ctx);
}
static void its_cmd(u64 c0, u64 c1, u64 c2)
{
    gw(CMDQ + cw, c0);
    gw(CMDQ + cw + 8U, c1);
    gw(CMDQ + cw + 16U, c2);
    gw(CMDQ + cw + 24U, 0);
    cw = (cw + 32U) % 0x1000U;
    its_wr(0x88U, cw);                  /* GITS_CWRITER */
}
static void its_boot(void)
{
    struct mmio_access a = { .offset = VGICR_PROPBASER, .size = 8, .is_write = true,
                             .data = PROP | 13U };

    for (u32 i = 0; i < NEV; i++)
        __atomic_store_n((u8 *)ram + (PROP - RAM) + i, 0xA1, RLX);
    for (u32 c = 0; c < 2U; c++) {
        a.offset = (u64)c * VGICR_STRIDE + VGICR_PROPBASER;
        a.size = 8;
        a.data = PROP | 13U;
        (void)gicr(&a, NULL);
        a.offset = (u64)c * VGICR_STRIDE + VGICR_CTLR;
        a.size = 4;
        a.data = 1;                     /* EnableLPIs */
        (void)gicr(&a, NULL);
    }
    its_wr(0x100U, (1ULL << 63) | DEVT);    /* GITS_BASER0, 1, CBASER, CTLR */
    its_wr(0x108U, (1ULL << 63) | COLT);
    its_wr(0x80U, (1ULL << 63) | CMDQ);
    cw = 0;
    its_wr(0, 1);
    its_cmd(0x08U, 1, (1ULL << 63) | ITT);  /* MAPD device 0, 4 events */
    for (u32 c = 0; c < 2U; c++)
        its_cmd(0x09U, 0, (1ULL << 63) | (u64)c << 16 | c);        /* MAPC */
    for (u32 e = 0; e < NEV; e++)
        its_cmd(0x0AU, (u64)(VGIC_LPI_BASE + e) << 32 | e, e % 2U); /* MAPTI */
}
static void its_op(void)
{
    u32 e = rnd(NEV);

    switch (rnd(4)) {
    case 0:
        __atomic_store_n(&lpi_gen[e], gen, RLX);
        its_cmd(0x03U, e, 0);                                       /* INT */
        break;
    case 1: its_cmd(0x01U, e, rnd(2)); break;                       /* MOVI */
    case 2: its_cmd(0x0FU, e, 0); break;                            /* DISCARD */
    default: its_cmd(0x0AU, (u64)(VGIC_LPI_BASE + e) << 32 | e, rnd(2)); break;   /* MAPTI */
    }
}

static void guest_gic(u32 p, struct vcpu *v)
{
    u32 id = SPI0 + rnd(8);

    if (v->vcpu_idx == 0U && rnd(4) == 0U) {
        its_op();
        return;
    }
    switch (rnd(8)) {
    case 0: case 1:
        __atomic_store_n(&en_gen[id], gen, RLX);     /* first: the sibling may take it at once */
        wr(VGICD_ISENABLER_BASE + 4U * (id / 32U), 4, 1ULL << (id % 32U));
        break;
    case 2: if (rnd(4) == 0U) wr(VGICD_ICENABLER_BASE + 4U * (id / 32U), 4, 1ULL << (id % 32U)); break;
    case 3:
        __atomic_store_n(&sent_gen[id], gen, RLX);
        wr(VGICD_ISPENDR_BASE + 4U * (id / 32U), 4, 1ULL << (id % 32U));
        break;
    case 4: wr(VGICD_ICPENDR_BASE + 4U * (id / 32U), 4, 1ULL << (id % 32U)); break;
    case 5: wr(VGICD_IROUTER_BASE + 8U * (id - 32U), 8, rnd(2)); break;
    case 6: wr(VGICD_IPRIORITYR_BASE + id, 1, 0x40U * rnd(4)); break;
    default:
        if (v->vcpu_idx == 0U && cas_st(&vm[1].vcpu[1], VCPU_OFF, VCPU_ON_PENDING))   /* CPU_ON */
            gic_kick_pcpu(2);
        break;
    }
    (void)p;
}

/* boot: the groups on, the distributor enabled (vgic_fuzz_test's boot_regs) */
static void boot_regs(void)
{
    wr(VGICD_CTLR, 4, 2);
    wr(VGICD_IGROUPR_BASE + 4U, 4, ~0U);
}

static void *vcpu_main(void *arg)
{
    u32 p = (u32)(uintptr_t)arg;
    struct vcpu *v = &vm[1].vcpu[p - 1U];

    on(p);
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&want_pause, __ATOMIC_ACQUIRE)) {   /* the safe point */
            if (loaded[p]) {
                pthread_mutex_lock(&running[p]);
                vgic_save(v);
                (void)cas_st(v, VCPU_RUNNING, VCPU_RUNNABLE);
                __atomic_store_n(&percpu[p].cur_vcpu, NULL, __ATOMIC_RELEASE);
                __atomic_store_n(&loaded[p], false, RLX);
                pthread_mutex_unlock(&running[p]);
            }
            continue;
        }
        pthread_mutex_lock(&running[p]);
        if (!loaded[p] && (st(v) == VCPU_RUNNABLE || st(v) == VCPU_ON_PENDING)) {
            __atomic_store_n(&percpu[p].cur_vcpu, v, __ATOMIC_SEQ_CST);
            if (!v->launched) {             /* vcpu_arch_load: a fresh boot's */
                vgic_init(v);
                vgic_restore(v);
                pc[p].sr[FZ_SR_ICH_VMCR_EL2] = VMCR_BOOT;
                g[p].nact = 0;
                if (v->vcpu_idx == 0U) {
                    boot_regs();
                    its_boot();
                }
                v->launched = true;
            } else {
                vgic_restore(v);
            }
            (void)cas_st(v, VCPU_ON_PENDING, VCPU_RUNNING);
            (void)cas_st(v, VCPU_RUNNABLE, VCPU_RUNNING);
            __atomic_store_n(&loaded[p], true, RLX);
        }
        if ((__atomic_fetch_and(&kick, ~(1U << p), __ATOMIC_ACQUIRE) & (1U << p)) != 0U && loaded[p]) {
            vgic_lr_clear_asked(v);
            vgic_flush(v);
        }
        if (loaded[p] && st(v) == VCPU_RUNNING) {
            u32 r = rnd(4);

            if (p == 1U)
                __atomic_fetch_add(&steps, 1, RLX);
            if (r == 0U)
                guest_gic(p, v);
            else if (r == 1U)
                guest_ack(p);
            else if (r == 2U)
                guest_eoi(p);
            else
                vgic_flush(v);              /* a maintenance interrupt, an exit */
        }
        pthread_mutex_unlock(&running[p]);
    }
    return NULL;
}

/* pCPU3: the device model's line, as HC_VM_IRQLINE, and the passed-through
 * device's edges, taken by EL2 while the GIC has them enabled and inactive */
static void *dev_main(void *arg)
{
    (void)arg;
    on(3);
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        struct vm *m = &vm[1];

        if (rnd(16) == 0U) {                /* an MSI, as HC_VM_INJECT_MSI */
            u32 e = rnd(NEV);

            spin_lock(&m->irq_lock);
            if (!m->irq_shut && vm_any_vcpu_on(m)) {
                __atomic_store_n(&lpi_gen[e], __atomic_load_n(&gen, RLX), RLX);
                if (vits_inject_msi(m, BOARD_GIC_ITS_BASE + GITS_TRANSLATER, e, 0) == 0)
                    __atomic_fetch_add(&n_msi, 1, RLX);
            }
            spin_unlock(&m->irq_lock);
        } else if (rnd(2) == 0U) {
            spin_lock(&m->irq_lock);
            if (!m->irq_shut && vm_any_vcpu_on(m)) {
                __atomic_store_n(&sent_gen[DML], __atomic_load_n(&gen, RLX), RLX);
                if (virq_pulse(m, DML, VIRQ_SRC_DM) == 0)
                    __atomic_fetch_add(&n_dm, 1, RLX);
            }
            spin_unlock(&m->irq_lock);
        } else if (__atomic_load_n(&released, __ATOMIC_SEQ_CST) &&
                   __atomic_load_n(&p_en[PHYS], __ATOMIC_SEQ_CST)) {
            /* re-read: an assign may have begun meanwhile */
            FZ(!__atomic_load_n(&released, __ATOMIC_SEQ_CST));  /* no reroute brought it back */
        } else if (__atomic_load_n(&p_en[PHYS], RLX) &&
                   !__atomic_exchange_n(&p_act[PHYS], 1, RLX)) {
            __atomic_store_n(&p_pend[PHYS], 0, RLX);
            if (!ptdev_irq(PHYS))
                pset(p_act, PHYS, 0);       /* not ours: EL2 deactivates it */
            else
                __atomic_fetch_add(&n_pt, 1, RLX);
        }
    }
    return NULL;
}

/* pCPU0: the Service VM. A reset or a destroy and create waits for its
 * device model to pause the guest; a passthrough bind or release does not
 * (HC_PTDEV_ASSIGN / RELEASE on a running guest). */
static void service(u32 ops)
{
    struct vm *m = &vm[1];

    on(0);
    for (u32 i = 0; i < ops; i++) {
        u32 op = rnd(4);

        if (op == 2U) {
            if (!bound) {
                __atomic_store_n(&released, false, __ATOMIC_SEQ_CST);
                __atomic_store_n(&pt_boot, gen, RLX);   /* first: its edge may come at once */
                bound = ptdev_assign(m, PHYS, PTV, false) == 0;
            }
        } else if (op == 3U) {
            if (bound) {
                FZ(ptdev_release(m, PHYS) == 0);
                bound = false;
                __atomic_store_n(&released, true, __ATOMIC_SEQ_CST);
            }
        } else {
            __atomic_store_n(&want_pause, 1U, __ATOMIC_RELEASE);
            for (;;) {                      /* both saved at their safe point */
                pthread_mutex_lock(&running[1]);
                pthread_mutex_lock(&running[2]);
                if (!loaded[1] && !loaded[2])
                    break;
                pthread_mutex_unlock(&running[2]);
                pthread_mutex_unlock(&running[1]);
            }
            if (op == 0U) {
                FZ(vm_reset(m) == VM_LC_OK);
                if (bound)
                    __atomic_store_n(&pt_boot, gen, RLX);   /* a reset keeps the binding */
            } else {
                FZ(vm_destroy(m) == VM_LC_OK);
                bound = false;
                FZ(vm_create(m, &vm_configs[1]) == VM_LC_OK);
            }
            FZ(vm_start(m) == VM_LC_OK);
            __atomic_store_n(&want_pause, 0U, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&running[2]);
            pthread_mutex_unlock(&running[1]);
        }
        /* the guest runs a while: vCPU0 some steps */
        u64 until = __atomic_load_n(&steps, RLX) + 50U + rnd(400);
        for (u32 k = 0; k < 10000000U && __atomic_load_n(&steps, RLX) < until; k++)
            ;
    }
}

/* Directed: a release lands while a reroute holds the line disabled
 * (vgic_v3_mmio.c's IROUTER write, under pt_lock). The reroute, on
 * pCPU1, waits in its disable until the release has begun, then a while
 * for it to finish, which it must not before the reroute is done: else
 * the reroute enables a line the guest no longer holds. */
static u32 hold_armed, hold_in, unbind_begun, unbind_done;
static void reroute_hold(u32 i)
{
    if (i != PHYS || me != 1U || !__atomic_load_n(&hold_armed, __ATOMIC_ACQUIRE))
        return;
    __atomic_store_n(&hold_armed, 0U, RLX);
    __atomic_store_n(&hold_in, 1U, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&unbind_begun, __ATOMIC_ACQUIRE))
        ;
    struct timespec t0, t;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    do                                  /* 50 ms: the release is a few stores */
        clock_gettime(CLOCK_MONOTONIC, &t);
    while (!__atomic_load_n(&unbind_done, __ATOMIC_ACQUIRE) &&
           (t.tv_sec - t0.tv_sec) * 1000000000L + (t.tv_nsec - t0.tv_nsec) < 50000000L);
}
static void *reroute_main(void *arg)
{
    struct vm *m = &vm[1];

    (void)arg;
    on(1);
    __atomic_store_n(&percpu[1].cur_vcpu, &m->vcpu[0], __ATOMIC_RELEASE);
    wr(VGICD_IROUTER_BASE + 8U * (PTV - 32U), 8, vgicd_spi_target(m, PTV) ^ 1U);
    return NULL;
}
static void case_release_in_reroute(void)
{
    struct vm *m = &vm[1];
    pthread_t r;

    on(0);
    if (!bound)
        FZ(ptdev_assign(m, PHYS, PTV, false) == 0);
    bound = false;
    FZ(__atomic_load_n(&p_en[PHYS], RLX));
    __atomic_store_n(&hold_armed, 1U, __ATOMIC_RELEASE);
    FZ(pthread_create(&r, NULL, reroute_main, NULL) == 0);
    while (!__atomic_load_n(&hold_in, __ATOMIC_ACQUIRE))
        ;
    __atomic_store_n(&unbind_begun, 1U, __ATOMIC_RELEASE);
    FZ(ptdev_release(m, PHYS) == 0);
    __atomic_store_n(&unbind_done, 1U, __ATOMIC_RELEASE);
    FZ(pthread_join(r, NULL) == 0);
    FZ(!__atomic_load_n(&p_en[PHYS], RLX));        /* released: left disabled */
    FZ(!ptdev_bound(m, PHYS));
}

/* Directed: a passed-through interrupt has read its binding when a
 * destroy, run as it next takes irq_lock, releases it; then it takes
 * the lock. It must not reach the EMPTY VM (vm_arch_virq_route above):
 * its next create may be zeroing the vGIC the raise reads. */
u32 *race_lock_at;
void race_lock_seen(u32 *p) { (void)p; }
void race_unlock_seen(struct spinlock *l) { (void)l; }
static void (*on_lock)(void);
void race_lock_hook(void)
{
    __atomic_store_n(&race_lock_at, NULL, RLX);
    on_lock();
}
static void destroy_vm1(void)
{
    u32 was = me;

    on(0);
    FZ(vm_destroy(&vm[1]) == VM_LC_OK);
    on(was);
}
static void case_raise_after_destroy(void)
{
    struct vm *m = &vm[1];

    on(0);
    if (!bound)
        FZ(ptdev_assign(m, PHYS, PTV, false) == 0);
    bound = false;
    on(3);
    FZ(!__atomic_exchange_n(&p_act[PHYS], 1, RLX));
    on_lock = destroy_vm1;
    __atomic_store_n(&race_lock_at, &m->irq_lock.next, RLX);
    (void)ptdev_irq(PHYS);
    FZ(__atomic_load_n(&race_lock_at, RLX) == NULL && m->lc == VM_LC_EMPTY);   /* it landed */
    pset(p_act, PHYS, 0);
    on(0);
}

/* Directed, after it: the destroy left the VM shut to interrupts; created
 * and started again, given the line and enabling it, its guest must get
 * the next edge, HW-linked in vCPU 0's list. */
static void case_raise_after_recreate(void)
{
    struct vm *m = &vm[1];
    struct vcpu *v = &m->vcpu[0];
    bool listed = false;

    on(0);
    FZ(m->lc == VM_LC_EMPTY);
    FZ(vm_create(m, &vm_configs[1]) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    FZ(ptdev_assign(m, PHYS, PTV, false) == 0);
    on(1);
    __atomic_store_n(&percpu[1].cur_vcpu, v, __ATOMIC_SEQ_CST);
    vgic_init(v);                       /* vcpu_main's fresh load */
    vgic_restore(v);
    (void)cas_st(v, VCPU_ON_PENDING, VCPU_RUNNING);
    (void)cas_st(v, VCPU_RUNNABLE, VCPU_RUNNING);
    boot_regs();
    wr(VGICD_ISENABLER_BASE + 4U, 4, 1U << (PTV - 32U));
    on(3);
    FZ(!__atomic_exchange_n(&p_act[PHYS], 1, RLX));
    (void)ptdev_irq(PHYS);              /* true when dropped too: no proof */
    on(1);
    vgic_flush(v);                      /* the kick's */
    for (u32 j = 1; j < 4U; j++)
        listed = listed || (LR_ID(live(1)[j]) == PTV && LR_ST(live(1)[j]) == 1U &&
                            (live(1)[j] & ICH_LR_HW) != 0ULL);
    FZ(listed || !"a VM created again after a destroy gets no interrupt");
    on(0);
    FZ(ptdev_release(m, PHYS) == 0);
}

/* Directed: VM1's vCPU 0, in its guest on pCPU1 under the real run loop
 * (sched.c), is servicing the passed-through line, HW-linked in its list,
 * when the Service VM takes the line back and VM1's watchdog, its timer on
 * pCPU2, stops the VM (a reset, as a sibling's SYSTEM_RESET would). Till
 * pCPU1 is back in its loop the guest may still EOI, which deactivates the
 * physical line whoever has it: VM0 must not get it before, and must then. */
static jmp_buf out_of_loop;
void cpu_arch_idle(void) { longjmp(out_of_loop, 1); }
void cpu_arch_irq_enable(void) {}
void cpu_arch_irq_disable(void) {}
void cpu_arch_system_off(void) { printf("FAIL: powered off by a guest reset\n"); exit(1); }
void cpu_arch_dcache_clean(const void *p, size_t len) { (void)p; (void)len; }
void vcpu_arch_put(struct vcpu *v) { vgic_save(v); }
void vcpu_arch_resume(struct vcpu *v) { vgic_restore(v); }
void vcpu_arch_load(struct vcpu *v)
{
    vgic_init(v);
    vgic_restore(v);
    g[me].nact = 0;
}
static void edge_taken(void)                /* EL2 acknowledges PHYS */
{
    on(3);
    FZ(__atomic_load_n(&p_en[PHYS], RLX) && !__atomic_exchange_n(&p_act[PHYS], 1, RLX));
}
void vcpu_arch_run(struct vcpu *v)          /* the guest, till the stop's kick */
{
    struct vm *m = v->owner;
    bool linked = false;
    int rc;

    boot_regs();
    __atomic_store_n(&en_gen[PTV], gen, RLX);
    wr(VGICD_ISENABLER_BASE + 4U, 4, 1U << (PTV - 32U));
    edge_taken();
    FZ(ptdev_irq(PHYS));
    on(1);
    vgic_flush(v);
    guest_ack(1);
    for (u32 j = 1; j < 4U; j++)
        linked = linked || (LR_ID(live(1)[j]) == PTV && LR_ST(live(1)[j]) == 2U &&
                            (live(1)[j] & ICH_LR_HW) != 0ULL);
    FZ(linked);
    on(0);
    FZ(ptdev_release(m, PHYS) == 0);
    FZ(st(v) == VCPU_RUNNING && ptdev_assign(&vm[0], PHYS, PTV, false) == PTDEV_EBUSY);
    on(2);
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    FZ(st(v) == VCPU_OFF);
    on(0);
    rc = ptdev_assign(&vm[0], PHYS, PTV, false);
    FZ(rc == PTDEV_EBUSY || !"a line given away while its stopped guest still runs");
    if (rc == 0) {
        edge_taken();                       /* VM0's */
        on(1);
        guest_eoi(1);
        FZ(p_act[PHYS] != 0U || !"the stopped guest's EOI ended the new owner's interrupt");
        pset(p_act, PHYS, 0);
        on(0);
        FZ(ptdev_release(&vm[0], PHYS) == 0);
    }
    on(1);
}
static void case_stop_before_assign(void)
{
    struct vm *m = &vm[1];

    on(0);
    FZ(vm_destroy(m) == VM_LC_OK && vm_create(m, &vm_configs[1]) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    FZ(vm_create(&vm[0], &vm_configs[0]) == VM_LC_OK);
    FZ(ptdev_assign(m, PHYS, PTV, false) == 0);
    __atomic_store_n(&pt_boot, gen, RLX);
    percpu[1].cur_vcpu = percpu[2].cur_vcpu = NULL;
    sched_init();
    on(1);
    if (setjmp(out_of_loop) == 0)
        sched_loop(1);
    on(0);
    FZ(ptdev_assign(&vm[0], PHYS, PTV, false) == 0 ||
       !"a line still refused after its stopped guest's pCPU left it");
    FZ(ptdev_release(&vm[0], PHYS) == 0);
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

int main(void)
{
    pthread_t t[NP];
    u32 ops = (u32)env("VMVGIC_OPS", 1200);

    seed = env("VMVGIC_SEED", (u64)time(NULL));
    for (u32 p = 0; p < NR_CPUS; p++)
        percpu[p].cpu_id = p;
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &vm_configs[i];
        virq_init(&vm[i]);
    }
    on(0);
    vgicv3_mmio_init();
    vgic_probe();
    FZ(gicd != NULL);
    FZ(vm_create(&vm[1], &vm_configs[1]) == VM_LC_OK);
    FZ(vm_start(&vm[1]) == VM_LC_OK);
    for (u32 p = 1; p < NP; p++)
        FZ(pthread_create(&t[p], NULL, p < 3U ? vcpu_main : dev_main, (void *)(uintptr_t)p) == 0);
    service(ops);
    __atomic_store_n(&stop, 1U, __ATOMIC_RELEASE);
    for (u32 p = 1; p < NP; p++)
        FZ(pthread_join(t[p], NULL) == 0);
    case_release_in_reroute();
    /* gone: the binding released, the line quiet */
    case_raise_after_destroy();
    case_raise_after_recreate();
    case_stop_before_assign();
    FZ(!p_en[PHYS]);
    FZ(!ptdev_bound(&vm[1], PHYS));
    printf("vm_vgic_race: seed %llu, %u service calls, %u boots, %llu acks + %llu linked, "
           "%llu device model pulses, %llu passed-through edges, %llu MSIs, %llu LPIs taken\n",
           (unsigned long long)seed, ops, gen, (unsigned long long)n_ack, (unsigned long long)n_hw,
           (unsigned long long)n_dm, (unsigned long long)n_pt, (unsigned long long)n_msi,
           (unsigned long long)n_lpi);
    FZ(n_ack != 0U && n_hw != 0U && n_pt != 0U && n_msi != 0U && n_lpi != 0U);
    if (bad != 0U) {
        printf("FAIL vm_vgic_race: %llu failures\n", (unsigned long long)bad);
        return 1;
    }
    printf("PASS vm_vgic_race\n");
    return 0;
}
