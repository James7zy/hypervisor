/* SPDX-License-Identifier: BSD-3-Clause */
/* Several Service VM vCPUs, one thread each, make random hypercalls on
 * the same three guests at once (hypercall.c, vm_lifecycle.c, virq.c,
 * ptdev.c, irq_owner.c, io_req.c and arm64's s2_table.c over the real
 * page pool), under ThreadSanitizer; another thread is the guests' pCPUs
 * confirming pauses, another walks their tables as GPA2HPA does. Only
 * the arch is faked; what it is asked is checked where it is asked, the
 * one place a concurrent run can: a table edit only under the lifecycle
 * lock on a CREATED or stopped VM, a create on an EMPTY slot, a teardown
 * on a CREATED or stopped VM, an interrupt only into a VM with a vCPU
 * on and not torn down. At the end every VM is destroyed and created
 * again: no table page, line or binding kept.
 * HCRACE_OPS: calls per thread; HCRACE_SEED. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <types.h>
#include <hypercall.h>
#include <io_req.h>
#include <irq_owner.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <pgpool.h>
#include <ptdev.h>
#include <sbuf.h>
#include <trace.h>
#include <virq.h>
#include "s2_table.h"

#define RLX  __ATOMIC_RELAXED
#define NSVC 3U                     /* Service VM threads, pCPUs 0..2 */
#define NP   5U                     /* + the guests' pCPU, the walker */
#define OWN_RW    (HC_MEM_OP_MAP | ((u64)(VM_MEM_R | VM_MEM_W) << 2))
#define OWN_RO    (HC_MEM_OP_PROTECT | ((u64)VM_MEM_R << 2))

/* as hypercall_test's, and a second post-launched VM: VM2 and VM3 have
 * their RAM only in a 1 MB window, and compete for pCPUs 2..5 */
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .mem_base = 0x40000000ULL, .mem_size = 0x10000000ULL, .ram_pa = 0xC0000000ULL,
            .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .mem_base = 0x01000000ULL, .mem_size = 0x1000ULL, .ram_pa = 0x40200000ULL,
            .vcpu_pcpu = { 1, 2 }, .nr_vcpus = 2 },
    [2] = { .load_order = VM_LOAD_POST_LAUNCHED, .vcpu_pcpu = { 3, 4 }, .nr_vcpus = 2,
            .mem_base = 0x40000000ULL, .mem_size = 0x100000ULL },
    [3] = { .load_order = VM_LOAD_POST_LAUNCHED, .vcpu_pcpu = { 4, 5 }, .nr_vcpus = 2,
            .mem_base = 0x40000000ULL, .mem_size = 0x100000ULL },
};
#define NT (NR_VMS - 1U)            /* the targets, VM1 .. */
struct percpu percpu[NR_CPUS];
_Thread_local struct percpu *host_this_percpu;

static u64 bad;
#define FZ(c) do { if (!(c) && __atomic_fetch_add(&bad, 1, RLX) < 8U) \
                       printf("FAIL line %d: %s\n", __LINE__, #c); } while (0)

static bool cas_state(struct vcpu *v, enum vcpu_state o, enum vcpu_state n)
{
    return __atomic_compare_exchange_n(&v->state, &o, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static bool held(const struct spinlock *l)
{
    return __atomic_load_n(&l->next, RLX) != __atomic_load_n(&l->owner, RLX);
}

static bool stopped(const struct vm *m)
{
    bool p, q;

    vm_pause_query(m, &p, &q);
    return p && q;
}

/* ---- the arch ---------------------------------------------------------- */
/* arm64's tables: every edit and walk under one lock, as stage2.c's
 * s2_op_lock; the pool is shared by the VMs */
static struct spinlock tbl_lock = SPINLOCK_INIT;
static u64 tbl_mem[64 * 512] __attribute__((aligned(4096)));
static struct pg_pool tbl_pool;
static u64 *tbl_root[NR_VMS];
static bool torn[NR_VMS];           /* vcpu_arch_destroy .. vm_arch_create / reset */

int vm_arch_create(struct vm *m)
{
    FZ(held(&m->lc_lock) && m->lc == VM_LC_EMPTY);
    __atomic_store_n(&torn[m->id], false, RLX);
    return 0;
}
void vm_arch_reset(struct vm *m)
{
    FZ(held(&m->lc_lock));
    __atomic_store_n(&torn[m->id], false, RLX);
}
int vm_arch_destroy(struct vm *m)
{
    FZ(held(&m->lc_lock) && (m->lc == VM_LC_CREATED || stopped(m)));
    spin_lock(&tbl_lock);
    s2_teardown(tbl_root[m->id], &tbl_pool);    /* the tables go, an empty root waits */
    spin_unlock(&tbl_lock);
    return 0;
}
void vcpu_arch_destroy(struct vcpu *v) { __atomic_store_n(&torn[v->owner->id], true, RLX); }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg) { (void)v; (void)cfg; }
void vm_arch_dev_quiesce(struct vm *m) { (void)m; }
bool vm_arch_pmu_ok(void) { return true; }
int vm_arch_tee(struct vm *m, bool on) { (void)m; (void)on; return VM_LC_OK; }
bool vm_tee_client(const struct vm *m) { return vm_is_service(m) || m->config->tee; }
void iommu_vm_release(struct vm *m) { (void)m; }
bool iommu_vm_owns(const struct vm *m) { (void)m; return false; }
void iommu_vm_ram_ro(const struct vm *m) { (void)m; }
void iommu_vm_map(struct vm *m, u64 gpa, u64 len) { (void)m; (void)gpa; (void)len; }
void iommu_vm_unmap(struct vm *m, u64 gpa, u64 len) { (void)m; (void)gpa; (void)len; }
void vuart_reset(struct vm *m) { (void)m; }
void vwdt_reset(struct vm *m) { (void)m; }
int sched_vm_start(struct vm *v) { return vm_start(v); }
int sched_vm_pause(struct vm *v) { return vm_pause(v); }
int sched_vm_resume(struct vm *v) { return vm_resume(v); }
void vcpu_arch_io_complete(struct vcpu *v, u64 value)
{
    (void)value;
    FZ(held(&v->owner->lc_lock));
    v->io_wait.active = false;
}
void sched_wake_io(struct vcpu *v) { (void)cas_state(v, VCPU_BLOCKED_IO, VCPU_RUNNABLE); }

int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    bool flush = false;
    int rc;

    FZ(held(&m->lc_lock) && (m->lc == VM_LC_CREATED || (m->lc == VM_LC_STARTED && stopped(m))));
    u32 attr = op == HC_MEM_OP_UNMAP ? 0U : s2_attr_from_prot(prot);
    if (attr == S2_ATTR_INVALID)
        return VM_MEM_EINVAL;
    spin_lock(&tbl_lock);
    rc = op == HC_MEM_OP_MAP ? s2_map(tbl_root[m->id], &tbl_pool, ipa, pa, len, attr, &flush) :
         op == HC_MEM_OP_UNMAP ? s2_unmap(tbl_root[m->id], &tbl_pool, ipa, len, &flush) :
         s2_protect(tbl_root[m->id], &tbl_pool, ipa, len, attr, &flush);
    spin_unlock(&tbl_lock);
    return rc == 0 ? 0 : rc == S2_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL;
}

/* the Service VM's RAM by formula; a guest's through its table */
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    int rc;

    if (m == &vm[0]) {
        *pa = gpa | 0x80000000ULL;
        return 0;
    }
    spin_lock(&tbl_lock);
    rc = s2_lookup(tbl_root[m->id], gpa, pa);
    spin_unlock(&tbl_lock);
    /* only Service VM RAM is ever handed on */
    FZ(rc != 0 || (*pa >= 0xC0000000ULL && *pa < 0xD0000000ULL));
    return rc == 0 ? 0 : VM_MEM_EINVAL;
}

/* an interrupt reaches only a VM with a vCPU on, not torn down */
static u64 n_raise, n_msi;
static void live(struct vm *m)
{
    FZ(vm_any_vcpu_on(m) && !__atomic_load_n(&torn[m->id], RLX));
}
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    return virq < 32U || virq > 1019U ? NULL : &m->vcpu[0];
}
void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    (void)virq; (void)flags;
    live(v->owner);
    __atomic_fetch_add(&n_raise, 1, RLX);
}
int vm_arch_inject_msi(struct vm *m, u64 addr, u64 data, u64 devid)
{
    (void)addr; (void)data; (void)devid;
    live(m);
    __atomic_fetch_add(&n_msi, 1, RLX);
    return 0;
}

/* passthrough lines: what is bound is bound in this VM only */
static u8 bound[IRQ_OWNER_MAX];     /* VM id + 1, 0: none */
int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)virt; (void)level;
    if (phys >= IRQ_OWNER_MAX)
        return -1;
    FZ(__atomic_exchange_n(&bound[phys], (u8)(m->id + 1U), RLX) == 0U);
    return 0;
}
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)virt;
    FZ(__atomic_exchange_n(&bound[phys], 0U, RLX) == m->id + 1U);
    return true;
}
void vm_arch_ptdev_eoi(struct vm *m, u32 phys) { (void)m; (void)phys; }
void vm_arch_ptdev_settle(struct vm *m, u32 gen) { (void)m; (void)gen; }
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                     u64 *paddr, u32 *pdata)
{
    (void)m; (void)bdf; (void)idx; (void)k; (void)addr; (void)data; (void)paddr; (void)pdata;
    return -1;
}
void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k) { (void)bdf; (void)idx; (void)k; }
void sched_wake(struct vcpu *v) { (void)v; }
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }
int vm_arch_dev_assign(struct vm *m, u64 dev)
{
    (void)dev;
    FZ(held(&m->lc_lock) && m->lc == VM_LC_CREATED);
    return VM_DEV_ENODEV;
}
int vm_arch_dev_deassign(struct vm *m, u64 dev) { return vm_arch_dev_assign(m, dev); }
int vm_arch_dev_intx(struct vm *m, u64 dev) { (void)m; (void)dev; return VM_DEV_ENODEV; }
int sbuf_setup(struct vm *svm, u64 pcpu, u64 id, u64 gpa, u64 *prev)
{
    (void)svm; (void)pcpu; (void)id; (void)gpa; (void)prev;
    return -1;
}
void trace_2l(u32 evid, u64 e, u64 f) { (void)evid; (void)e; (void)f; }
int printk(const char *fmt, ...) { (void)fmt; return 0; }
u64 cpu_arch_timer_freq(void) { return 1000000U; }
u64 cpu_arch_now(void) { return 0; }
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline) { (void)t; (void)pcpu; (void)deadline; }
void hv_timer_del(struct hv_timer *t) { (void)t; }

/* ---- the threads -------------------------------------------------------- */
static u32 ops;
static u64 seed;
static u64 n_ok[32];                /* calls that succeeded, by index in ids[] */
static _Thread_local u64 rng;
static u32 done_svc;

static u64 rnd(u64 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return n != 0U ? rng % n : rng;
}

static void on(u32 p) { host_this_percpu = &percpu[p]; }

/* the Service VM's well-formed calls on VM1 or VM2 (hypercall_test's
 * fz_plausible, without its shadow); a quarter are left as drawn */
static void call(void)
{
    static const u32 ids[] = {
        HC_VM_CREATE, HC_VM_START, HC_VM_RESET, HC_VM_DESTROY, HC_VM_PAUSE, HC_VM_RESUME,
        HC_VM_QUERY, HC_VM_MEM_REGION, HC_VM_MEM_REGION, HC_VM_MEM_REGION, HC_VM_GPA2HPA,
        HC_VM_IRQLINE, HC_VM_IRQLINE, HC_VM_INJECT_MSI, HC_PTDEV_ASSIGN, HC_PTDEV_RELEASE,
        HC_VM_IRQ_THROTTLE, HC_DEV_ASSIGN, HC_IO_REQ_DONE, HC_VM_SET_MMIO_WINDOW,
        HC_VM_SET_AFFINITY, HC_VM_SET_AFFINITY,
    };
    u32 k = (u32)rnd(sizeof(ids) / sizeof(ids[0])), id = ids[k], t = 1U + (u32)rnd(NT);
    u64 base = t == 1U ? 0x01000000ULL : rnd(4) != 0U ? 0x40000000ULL : 0x10000000ULL;
    u64 a[5] = { t, 0, 0, 0, 0 }, ret = 0;

    switch (id) {
    case HC_VM_MEM_REGION:
        a[1] = rnd(3) == 0U ? HC_MEM_OP_UNMAP : rnd(2) != 0U ? OWN_RW : OWN_RO;
        /* also across a 2 MB line, where MAP splits its run */
        a[2] = base + (rnd(2) != 0U ? 0x1000U * rnd(8) : 0x1FE000U + 0x1000U * rnd(4));
        a[3] = 0x40000000ULL + 0x1000U * rnd(64);
        a[4] = 0x1000U * (1U + rnd(3));
        break;
    case HC_VM_GPA2HPA: a[1] = base + 0x1000U * rnd(8); break;
    case HC_VM_IRQLINE: a[1] = 32U + rnd(8); a[2] = rnd(3); break;
    case HC_PTDEV_ASSIGN: a[1] = 40U + rnd(4); a[2] = 40U + rnd(4); a[3] = rnd(2); break;
    case HC_PTDEV_RELEASE: a[1] = 40U + rnd(4); break;
    case HC_VM_IRQ_THROTTLE: a[1] = rnd(1000); break;
    case HC_IO_REQ_DONE: a[1] = rnd(2); break;
    case HC_VM_SET_MMIO_WINDOW: a[1] = 0x10000000ULL; a[2] = 0x2F000000ULL; break;
    case HC_VM_SET_AFFINITY:        /* pCPUs 2..5, real-time a third of the time */
        a[2] = 1U + rnd(2);
        a[1] = (2U + rnd(4)) | (a[2] == 2U ? (2U + rnd(4)) << 8 : 0U);
        a[3] = rnd(3) == 0U ? HC_AFFINITY_RT : 0U;
        break;
    default: break;
    }
    if (rnd(4) == 0U)
        a[rnd(5)] = rnd(0);
    s64 rc = hypercall_dispatch(&vm[0], id, a, &ret);
    if (rc == HC_OK)
        __atomic_fetch_add(&n_ok[k], 1, RLX);
    FZ(rc == HC_OK || rc == HC_EINVAL || rc == HC_EBUSY || rc == HC_ENODEV || rc == HC_EPERM ||
       rc == HC_ENOSYS);
}

static void *svc_main(void *arg)
{
    u32 p = (u32)(uintptr_t)arg;

    on(p);
    rng = seed * 0x9E3779B97F4A7C15ULL + p + 1U;
    for (u32 i = 0; i < ops; i++)
        call();
    __atomic_fetch_add(&done_svc, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* the guests' pCPUs. A pause is confirmed at the safe point, the top of
 * the loop, and a paused VM runs nothing; else its vCPU0 runs, or asks
 * the device model (an MMIO exit: the request published, then BLOCKED_IO)
 * and the device model completes it -- IO_REQ_DONE's waiter. */
static void *guest_main(void *arg)
{
    on((u32)(uintptr_t)arg);
    rng = seed * 0x9E3779B97F4A7C15ULL + 99U;
    while (__atomic_load_n(&done_svc, __ATOMIC_ACQUIRE) < NSVC) {
        struct vm *m = &vm[1U + rnd(NT)];
        struct vcpu *v = &m->vcpu[0];
        u64 ps = __atomic_load_n(&m->pause_state, __ATOMIC_ACQUIRE);
        struct io_req_page *page = io_req_page_get(m->id);

        for (u32 p = 0; p < NR_CPUS; p++)
            __atomic_store_n(&m->pause_ack[p], ps, __ATOMIC_RELEASE);
        if ((ps & 1U) != 0U || page == NULL)
            continue;
        if (rnd(2) == 0U) {
            (void)cas_state(v, VCPU_RUNNABLE, VCPU_RUNNING);
        } else if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) == VCPU_RUNNING) {
            __atomic_store_n(&v->io_wait.active, true, __ATOMIC_RELAXED);
            if (!cas_state(v, VCPU_RUNNING, VCPU_BLOCKED_IO))  /* stopped meanwhile */
                __atomic_store_n(&v->io_wait.active, false, __ATOMIC_RELAXED);
            else
                __atomic_store_n(&page->slot[0].processed, ACRN_IOREQ_STATE_COMPLETE,
                                 __ATOMIC_RELEASE);
        }
    }
    return NULL;
}

/* GPA2HPA's walk while the tables change */
static void *walk_main(void *arg)
{
    on((u32)(uintptr_t)arg);
    rng = seed * 0x9E3779B97F4A7C15ULL + 77U;
    while (__atomic_load_n(&done_svc, __ATOMIC_ACQUIRE) < NSVC) {
        u64 pa;
        u32 t = 1U + (u32)rnd(NT);

        (void)vm_arch_gpa2hpa(&vm[t], (t == 1U ? 0x01000000ULL : 0x40000000ULL) +
                              0x1000U * rnd(0x200), &pa);
    }
    return NULL;
}

static void setup(void)
{
    memset(vm, 0, sizeof(vm));
    memset(bound, 0, sizeof(bound));
    memset(torn, 0, sizeof(torn));
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &vm_configs[i], .lc = VM_LC_STARTED };
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
            vm[i].vcpu[j].state = VCPU_OFF;
        }
        vm[i].vcpu[0].state = VCPU_RUNNABLE;
    }
    io_req_pages_init(NR_VMS);
    vm[0].io_req_base_ipa = 0x09100000ULL;
    FZ(pg_pool_init(&tbl_pool, tbl_mem, 64) == 0);
    for (u32 t = 1; t < (u32)NR_VMS; t++)
        tbl_root[t] = pg_pool_alloc(&tbl_pool);
}

/* No pCPU of a started post-launched VM is the Service VM's, nor shared
 * with a static or started VM when either is real-time. */
static void affinity_ok(void)
{
    for (u32 i = 1; i < (u32)NR_VMS; i++) {
        const struct vm *a = &vm[i];

        if (a->config->load_order != VM_LOAD_POST_LAUNCHED || a->lc != VM_LC_STARTED)
            continue;
        for (u32 j = 0; j < (u32)NR_VMS; j++) {
            const struct vm *b = &vm[j];

            if (j == i || (b->config->load_order == VM_LOAD_POST_LAUNCHED && b->lc != VM_LC_STARTED))
                continue;
            for (u32 k = 0; k < a->config->nr_vcpus; k++)
                FZ(!vm_has_pcpu(b, a->config->vcpu_pcpu[k]) ||
                   !(a->config->rt || b->config->rt || j == 0U));
        }
    }
}

static void lc(u32 id, u32 t)
{
    u64 a[5] = { t, 0, 0, 0, 0 }, ret;

    (void)hypercall_dispatch(&vm[0], id, a, &ret);
}

static void run(void)
{
    pthread_t th[NP];

    setup();
    u32 used = tbl_pool.used;
    for (u32 p = 0; p < NP; p++)
        FZ(pthread_create(&th[p], NULL, p < NSVC ? svc_main : p == NSVC ? guest_main : walk_main,
                          (void *)(uintptr_t)p) == 0);
    for (u32 p = 0; p < NP; p++)
        FZ(pthread_join(th[p], NULL) == 0);
    affinity_ok();
    /* every VM goes, every VM comes back: nothing kept */
    on(0);
    for (u32 t = 1; t < (u32)NR_VMS; t++) {
        if (vm[t].lc == VM_LC_STARTED) {
            if ((vm[t].pause_state & 1U) == 0U)
                lc(HC_VM_PAUSE, t);
            for (u32 p = 0; p < NR_CPUS; p++)
                vm[t].pause_ack[p] = vm[t].pause_state;
        }
        if (vm[t].lc != VM_LC_EMPTY)
            lc(HC_VM_DESTROY, t);
        FZ(vm[t].lc == VM_LC_EMPTY);
        lc(HC_VM_CREATE, t);
        FZ(vm[t].lc == VM_LC_CREATED && !vm[t].irq_shut);
        for (u32 i = 0; i < VIRQ_MAX; i++)
            FZ(vm[t].virq.line[i].owner != VIRQ_SRC_DM && vm[t].virq.line[i].owner != VIRQ_SRC_PTDEV);
    }
    FZ(tbl_pool.used == used);
    for (u32 i = 0; i < IRQ_OWNER_MAX; i++) {
        FZ(bound[i] == 0U);
        FZ((irq_owner_query(i) & 3U) != HC_IRQ_OWNER_USER_VM);
    }
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

int main(void)
{
    u32 rounds = (u32)env("HCRACE_ROUNDS", 4);

    seed = env("HCRACE_SEED", (u64)time(NULL));
    ops = (u32)env("HCRACE_OPS", 20000);
    for (u32 i = 0; i < rounds && bad == 0U; i++, seed++)
        run();
    printf("hcall_race: seed %llu, %u rounds x %u calls x %u threads: %llu raises, %llu MSIs\n",
           (unsigned long long)(seed - 1U), rounds, ops, NSVC, (unsigned long long)n_raise,
           (unsigned long long)n_msi);
    for (u32 k = 0; k < 22U; k++)
        printf(" %llu", (unsigned long long)n_ok[k]);
    printf(" succeeded\n");
    if (bad != 0U) {
        printf("FAIL hcall_race: %llu failures\n", (unsigned long long)bad);
        return 1;
    }
    printf("PASS hcall_race\n");
    return 0;
}
