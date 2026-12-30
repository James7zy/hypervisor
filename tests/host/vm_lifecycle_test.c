/* SPDX-License-Identifier: BSD-3-Clause */
/* The VM lifecycle state machine (ADR-0037) against
 * fake arch hooks that take real resources -- pages from a pg_pool for the
 * "second-stage tables", bits of a bitmap for the "VM identifier" -- so a
 * missing or unpaired hook call shows up as a leak. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <time.h>
#include <setjmp.h>
#include <string.h>
#include <vm.h>
#include <vm_config.h>
#include <pgpool.h>
#include <io_req.h>
#include <percpu.h>
#include <cpu.h>
#include "host_test.h"

int tests_run, tests_failed;

struct vm vm[NR_VMS];
/* VM0 the Service VM on pCPU0, VM1 static on 0-1; VM2 and VM3
 * post-launched, both on 2-3 by the board. */
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .ram_pa = 0x100000, .mem_size = 0x100000, .nr_vcpus = 1 },   /* the boot image overlap check */
    [1] = { .vcpu_pcpu = {0, 1}, .nr_vcpus = 2 },
    [2] = { .load_order = VM_LOAD_POST_LAUNCHED, .vcpu_pcpu = {2, 3}, .nr_vcpus = 2 },
    [3] = { .load_order = VM_LOAD_POST_LAUNCHED, .vcpu_pcpu = {2, 3}, .nr_vcpus = 2 },
};
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];

static int n_kick, last_kick = -1;
void cpu_arch_kick(u32 pcpu)
{
    n_kick++;
    last_kick = (int)pcpu;
}

bool vm_has_pcpu(const struct vm *v, u32 pcpu)
{
    for (u32 i = 0; i < (u32)v->config->nr_vcpus; i++)
        if (v->config->vcpu_pcpu[i] == pcpu)
            return true;
    return false;
}

/* a VM's RAM and its kept boot image, and what was cleaned. */
static u8 part[4096], image[512];
static struct vm_config rcfg;
static int n_clean;
static const void *clean_p;
static size_t clean_len, clean_total;
/* the RAM is reached through the arch's window; open windows. */
static int map_fail, n_mapped;
/* the clock: each step (one map) costs 1 ms, so a 2 ms budget is two */
static u64 now_us;
u64 cpu_arch_now(void) { return now_us; }
u64 cpu_arch_timer_freq(void) { return 1000000; }
void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    (void)len;
    now_us += 1000;
    if (map_fail)
        return NULL;
    n_mapped++;
    return (void *)pa;
}
void cpu_arch_unmap_ram(void *va, size_t len)
{
    (void)va;
    (void)len;
    n_mapped--;
}
void cpu_arch_dcache_clean(const void *p, size_t len)
{
    if (n_clean++ == 0 || p == part) {     /* a new reboot starts at 0 */
        clean_p = p;
        clean_total = 0;
    } else {
        TEST_ASSERT(p == (const u8 *)clean_p + clean_total);   /* in order */
    }
    clean_len = len;
    clean_total += len;
}

static u64 mem[16 * 512] __attribute__((aligned(4096)));
static struct pg_pool pool;
static u64 *tables[NR_VMS];
static u32 ids;                         /* bit i = identifier i in use */
static u32 vm_id_bit[NR_VMS];           /* the identifier each VM holds */
static int arch_create_fail, arch_destroy_rc;
static int n_create, n_destroy, n_vreset, n_vdestroy, n_vuart, n_vwdt, n_dmline, n_iommu, n_ptrel, n_ptreset;
static int n_throttle;

/* the platform power-off, which does not return. */
static int n_sysoff;
static jmp_buf sysoff_at;
int printk(const char *fmt, ...) { (void)fmt; return 0; }
void cpu_arch_system_off(void)
{
    n_sysoff++;
    longjmp(sysoff_at, 1);
}

static void stop(struct vm *v, u32 event)
{
    if (!setjmp(sysoff_at))
        vm_guest_stop(v, event);
}

/* every OFF of vm_guest_stop (the linker's --wrap): whoever sees OFF must
 * find `leaving` set already */
static bool load_races, off_races;     /* vCPU1's, between the stop's look and its OFF */
enum vcpu_state __real_vcpu_state_stop(enum vcpu_state *s);
enum vcpu_state __wrap_vcpu_state_stop(enum vcpu_state *s);
enum vcpu_state __wrap_vcpu_state_stop(enum vcpu_state *s)
{
    const struct vcpu *v = (const void *)((const char *)s - __builtin_offsetof(struct vcpu, state));

    TEST_ASSERT(*s != VCPU_RUNNING || v->leaving == 1U ||
                !"a running vCPU set OFF before it is marked leaving");
    if (load_races && v->vcpu_idx == 1U && *s == VCPU_RUNNABLE)
        *s = VCPU_RUNNING;
    if (off_races && v->vcpu_idx == 1U && *s == VCPU_RUNNING)
        *s = VCPU_OFF;
    return __real_vcpu_state_stop(s);
}

/* The last VM to power off powers the platform off, whichever it is; a
 * reset is not a power-off, and a VM with a reboot pending is on. */
static void system_off_case(void)
{
    struct vm *svc = &vm[0], *u = &vm[1];

    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].config = &vm_configs[i];
        vm[i].restart = 0;
        for (u32 j = 0; j < VCPUS_PER_VM; j++)
            vm[i].vcpu[j].state = VCPU_OFF;
    }
    x86_this_percpu = &percpu[0];
    n_sysoff = 0;
    svc->vcpu[0].state = VCPU_RUNNING;
    u->vcpu[1].state = VCPU_BLOCKED;
    stop(u, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_sysoff == 0);                     /* the Service VM is on */
    stop(svc, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_sysoff == 1);
    svc->vcpu[0].state = VCPU_RUNNING;              /* Service VM first */
    u->vcpu[0].state = VCPU_RUNNABLE;
    stop(svc, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_sysoff == 1);
    stop(u, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_sysoff == 2);
    svc->vcpu[0].state = VCPU_RUNNING;
    stop(svc, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(n_sysoff == 2);
    svc->vcpu[0].state = VCPU_RUNNING;
    u->restart = 1;                                 /* rebooting: on */
    stop(svc, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_sysoff == 2);
    u->restart = 0;
    svc->vcpu[0].state = VCPU_RUNNING;
    u->scrub_left = 1;                              /* its RAM coming back: on */
    stop(svc, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_sysoff == 2);
    u->scrub_left = 0;
}

static u64 create_scrub;     /* scrub_left as create saw it */
int vm_arch_create(struct vm *m)
{
    n_create++;
    create_scrub = m->scrub_left;
    if (arch_create_fail)
        return -1;
    tables[m->id] = pg_pool_alloc(&pool);
    if (tables[m->id] == NULL)
        return -1;
    for (u32 i = 0; i < 16; i++)
        if (!(ids & (1U << i))) {
            ids |= 1U << i;
            vm_id_bit[m->id] = 1U << i;
            return 0;
        }
    return -1;
}

/* the arch's TEE clients as the OP-TEE mediator keeps them: one
 * VM_CREATED per client, VM_DESTROYED only for one (optee_med.c), and
 * destroy lets it go (arm64 vm_arch_destroy). tee_rc: registering's answer. */
static bool tee_on[NR_VMS];
static int tee_slow;                    /* 1: the next call takes 20 ms, then 2 */
static int n_tee_created, n_tee_destroyed, tee_rc;
int vm_arch_tee(struct vm *m, bool on)
{
    if (__atomic_load_n(&tee_slow, __ATOMIC_ACQUIRE) == 1) {
        __atomic_store_n(&tee_slow, 2, __ATOMIC_RELEASE);
        nanosleep(&(struct timespec){ .tv_nsec = 20000000L }, NULL);
    }
    if (on && tee_rc != VM_LC_OK)
        return tee_rc;
    n_tee_created += on && !tee_on[m->id];
    n_tee_destroyed += !on && tee_on[m->id];
    tee_on[m->id] = on;
    return VM_LC_OK;
}

int vm_arch_destroy(struct vm *m)
{
    n_destroy++;
    if (arch_destroy_rc != 0)
        return arch_destroy_rc;
    n_tee_destroyed += tee_on[m->id];
    tee_on[m->id] = false;
    pg_pool_free(&pool, tables[m->id]);
    tables[m->id] = NULL;
    ids &= ~vm_id_bit[m->id];
    vm_id_bit[m->id] = 0;
    return 0;
}

/* its devices quieted on reset and destroy -- before the IOMMU
 * lets them go (quiesce_iommu: n_iommu when it ran). */
static int n_quiesce, quiesce_iommu = -1;
static int slow;                /* 1: a function's reset has 2 s, or until 3 */
void vm_arch_dev_quiesce(struct vm *m)
{
    (void)m;
    n_quiesce++;
    quiesce_iommu = n_iommu;
    if (__atomic_load_n(&slow, __ATOMIC_ACQUIRE) == 1) {
        __atomic_store_n(&slow, 2, __ATOMIC_RELEASE);
        for (u32 i = 0; i < 2000U && __atomic_load_n(&slow, __ATOMIC_ACQUIRE) != 3; i++)
            nanosleep(&(struct timespec){ .tv_nsec = 1000000L }, NULL);
        __atomic_store_n(&slow, 0, __ATOMIC_RELEASE);
    }
}

/* the firmware forgets the last guest: reset only. */
static int n_arch_reset;
void vm_arch_reset(struct vm *m)
{
    (void)m;
    n_arch_reset++;
}

/* a CPU with a PMU unless a case takes it away */
static bool pmu_ok = true;
bool vm_arch_pmu_ok(void)
{
    return pmu_ok;
}

/* a destroyed VM's devices stop reaching its RAM. */
void iommu_vm_release(struct vm *m)
{
    (void)m;
    n_iommu++;
}

/* passthrough bindings released on destroy, re-armed on reset. */
void ptdev_release_vm(struct vm *m)
{
    (void)m;
    n_ptrel++;
}

void ptdev_reset_vm(struct vm *m)
{
    (void)m;
    n_ptreset++;
}

void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    (void)v; (void)cfg;
    n_vreset++;
}

void vcpu_arch_destroy(struct vcpu *v)
{
    (void)v;
    n_vdestroy++;
}

/* the VM's console state is emptied on create, reset, destroy. */
/* every line is offered back for the device model. */
int virq_release(struct vm *m, u32 virq, u8 src)
{
    (void)m;
    if (src == VIRQ_SRC_DM && virq < VIRQ_MAX)
        n_dmline++;
    return -1;
}

void vuart_reset(struct vm *m)
{
    (void)m;
    n_vuart++;
}

/* and its watchdog stops, wherever the vuart is emptied. */
void vwdt_reset(struct vm *m)
{
    (void)m;
    n_vwdt++;
}

/* the Service VM's throttle goes with the guest. */
void virq_throttle_reset(struct vm *m)
{
    (void)m;
    n_throttle++;
}

bool vm_is_service(const struct vm *v)
{
    return v->id == 0U;
}

static int n_upcall;
void vm_service_upcall(void)
{
    n_upcall++;
}

/* The pause machinery is the scheduler's (ADR-0028); the test decides. */
static bool fake_quiesced;
void vm_pause_query(const struct vm *v, bool *paused, bool *quiesced)
{
    *paused = vm_is_paused(v);
    *quiesced = *paused && fake_quiesced;
}

static void pause(struct vm *m, bool quiesced)
{
    m->pause_state |= 1ULL;
    fake_quiesced = quiesced;
}

static void reset_counts(void)
{
    n_create = n_destroy = n_vreset = n_vdestroy = n_vuart = n_vwdt = n_dmline = n_iommu = 0;
    n_ptrel = n_ptreset = n_throttle = n_quiesce = n_arch_reset = 0;
    quiesce_iommu = -1;
    arch_create_fail = 0;
    arch_destroy_rc = 0;
}

/* Only a vCPU stopped while it ran is `leaving`, till its own pCPU sees OFF
 * (sched_test): a second stop leaves the mark alone, a reset clears it. */
static void leaving_case(void)
{
    static const enum vcpu_state from[] = { VCPU_RUNNING, VCPU_RUNNABLE, VCPU_BLOCKED, VCPU_BLOCKED_IO,
                                            VCPU_ON_PENDING, VCPU_OFF };
    struct vm *m = &vm[1];

    if (m->lc != VM_LC_EMPTY) {
        pause(m, true);
        TEST_ASSERT(vm_destroy(m) == VM_LC_OK);
    }
    TEST_ASSERT(vm_create(m, &vm_configs[1]) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    x86_this_percpu = &percpu[0];                   /* stopped by its vCPU0 */
    for (u32 i = 0; i < sizeof(from) / sizeof(from[0]); i++) {
        u32 want = from[i] == VCPU_RUNNING ? 1U : 0U;

        for (u32 j = 0; j < VCPUS_PER_VM; j++)
            m->vcpu[j].leaving = 0U;
        m->vcpu[0].state = VCPU_RUNNING;
        m->vcpu[1].state = from[i];
        vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
        TEST_ASSERT(m->vcpu[1].state == VCPU_OFF);
        TEST_ASSERT(m->vcpu[0].leaving == 1U && (m->vcpu[1].leaving == want ||
                    !"leaving after a stop: 1 for a vCPU that ran, else 0"));
        vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
        TEST_ASSERT(m->vcpu[0].leaving == 1U && (m->vcpu[1].leaving == want ||
                    !"a second stop changed leaving"));
    }
    m->vcpu[1].leaving = 0U;
    m->vcpu[0].state = VCPU_RUNNING;
    m->vcpu[1].state = VCPU_RUNNABLE;
    load_races = true;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    load_races = false;
    TEST_ASSERT(m->vcpu[1].leaving == 1U || !"a vCPU loaded as the stop came is not marked leaving");
    m->vcpu[1].leaving = 0U;
    m->vcpu[1].state = VCPU_RUNNING;
    off_races = true;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    off_races = false;
    TEST_ASSERT(m->vcpu[1].leaving == 0U || !"a vCPU that went OFF as the stop came is left marked leaving");
    m->vcpu[0].leaving = m->vcpu[1].leaving = 1U;
    pause(m, true);
    TEST_ASSERT(vm_reset(m) == VM_LC_OK);
    TEST_ASSERT((m->vcpu[0].leaving == 0U && m->vcpu[1].leaving == 0U) ||
                !"leaving kept across a reset");
    TEST_ASSERT(vm_destroy(m) == VM_LC_OK);
}

/* the device model's affinity for post-launched VMs, checked
 * against every other VM (vm_set_affinity, and again at vm_start). */
static int set(struct vm *m, u8 p0, u8 p1, bool rt)
{
    return vm_set_affinity(m, (const u8[VCPUS_PER_VM]){p0, p1}, 2U, rt, false, false);
}

static void affinity_case(void)
{
    struct vm *v2 = &vm[2], *v3 = &vm[3];

    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].config = &vm_configs[i];
        vm[i].lc = i < 2 ? VM_LC_STARTED : VM_LC_EMPTY;
    }
    /* A static VM's pinning is the board's; an EMPTY slot has no config
     * of its own to change. */
    TEST_ASSERT(set(&vm[1], 2, 3, false) == VM_LC_EPERM);
    TEST_ASSERT(set(v2, 2, 3, false) == VM_LC_EINVAL);

    /* create works on a copy of the board's entry. */
    TEST_ASSERT(vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(v2->config != &vm_configs[2] && v2->config->vcpu_pcpu[0] == 2 &&
                v2->config->vcpu_pcpu[1] == 3 && !v2->config->rt);

    /* A count of its own, 1..VCPUS_PER_VM, until the next create puts
     * back the board's. */
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3}, 0U, false, false, false) == VM_LC_EINVAL);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3}, VCPUS_PER_VM + 1U, false, false, false) ==
                VM_LC_EINVAL);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3}, 1U, false, false, false) == VM_LC_OK);
    TEST_ASSERT(v2->config->nr_vcpus == 1 && v2->config->vcpu_pcpu[0] == 3);
    TEST_ASSERT(vm_destroy(v2) == VM_LC_OK && vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(v2->config->nr_vcpus == 2 && v2->config->vcpu_pcpu[0] == 2);

    /* The PMU: real-time only, on a CPU that has one; create forgets it. */
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){2, 3}, 2U, false, true, false) == VM_LC_EINVAL);
    pmu_ok = false;
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){2, 3}, 2U, true, true, false) == VM_LC_EINVAL);
    pmu_ok = true;
    TEST_ASSERT(!v2->config->pmu && !v2->config->rt);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){2, 3}, 2U, true, true, false) == VM_LC_OK);
    TEST_ASSERT(v2->config->pmu && v2->config->rt);
    TEST_ASSERT(vm_destroy(v2) == VM_LC_OK && vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(!v2->config->pmu && !v2->config->rt);

    /* The TEE: the arch registers the client (vm_arch_tee) once every
     * other check passed; its refusal is the call's and changes nothing.
     * Cleared, the client goes; a reset keeps the flag (vm_arch_reset
     * registers the new guest); destroy lets it go and create forgets it. */
    n_tee_created = n_tee_destroyed = 0;
    TEST_ASSERT(!v2->config->tee);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){0, 2}, 2U, false, false, true) ==
                VM_LC_EBUSY);                                   /* the Service VM's pCPU0 */
    TEST_ASSERT(n_tee_created == 0 && !tee_on[2]);
    tee_rc = VM_LC_EINVAL;                                      /* no TEE here */
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3, 2}, 2U, false, false, true) ==
                VM_LC_EINVAL);
    tee_rc = VM_LC_ENOSPC;                                      /* the TEE full: */
    TEST_ASSERT(VM_LC_ENOSPC != VM_LC_EBUSY);                   /* not a pCPU taken */
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3, 2}, 2U, true, false, true) ==
                VM_LC_ENOSPC);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3}, 1U, true, true, true) ==
                VM_LC_ENOSPC);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){0, 2}, 2U, false, false, true) ==
                VM_LC_EBUSY);                                   /* a pCPU taken, the TEE full */
    tee_rc = VM_LC_OK;
    TEST_ASSERT(!v2->config->tee && !v2->config->rt && !v2->config->pmu && v2->config->nr_vcpus == 2 &&
                v2->config->vcpu_pcpu[0] == 2 && n_tee_created == 0 && !tee_on[2]);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3, 2}, 2U, false, false, true) == VM_LC_OK);
    TEST_ASSERT(v2->config->tee && v2->config->vcpu_pcpu[0] == 3 && tee_on[2] && n_tee_created == 1);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){3, 2}, 2U, false, false, true) == VM_LC_OK);
    TEST_ASSERT(n_tee_created == 1 && n_tee_destroyed == 0);   /* still one client */
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){2, 3}, 2U, false, false, false) == VM_LC_OK);
    TEST_ASSERT(!v2->config->tee && !tee_on[2] && n_tee_destroyed == 1);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){2, 3}, 2U, false, false, true) == VM_LC_OK);
    TEST_ASSERT(tee_on[2] && n_tee_created == 2);
    TEST_ASSERT(vm_start(v2) == VM_LC_OK);
    TEST_ASSERT(vm_set_affinity(v2, (const u8[VCPUS_PER_VM]){2, 3}, 2U, false, false, false) ==
                VM_LC_EINVAL && v2->config->tee && tee_on[2]);  /* started */
    pause(v2, true);
    n_arch_reset = 0;
    TEST_ASSERT(vm_reset(v2) == VM_LC_OK && v2->lc == VM_LC_CREATED);
    TEST_ASSERT(v2->config->tee && n_arch_reset == 1 && n_tee_destroyed == 1);
    TEST_ASSERT(vm_destroy(v2) == VM_LC_OK && !tee_on[2] && n_tee_destroyed == 2);
    TEST_ASSERT(vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(!v2->config->tee && !tee_on[2] && n_tee_created == 2);

    /* The declaration itself. */
    TEST_ASSERT(set(v2, 2, NR_CPUS, false) == VM_LC_EINVAL);    /* no such pCPU */
    TEST_ASSERT(set(v2, 3, 3, true) == VM_LC_EINVAL);           /* real-time shares itself */
    /* Other VMs: the Service VM's pCPU0 for nobody; VM1's pCPU1 shared
     * with a non-real-time VM only. Nothing of a refusal sticks. */
    reset_counts();
    TEST_ASSERT(set(v2, 0, 2, false) == VM_LC_EBUSY);
    TEST_ASSERT(set(v2, 3, 0, true) == VM_LC_EBUSY);
    vm[1].lc = VM_LC_EMPTY;     /* a static VM counts while it is off too */
    TEST_ASSERT(set(v2, 1, 2, true) == VM_LC_EBUSY);
    vm[1].lc = VM_LC_STARTED;
    TEST_ASSERT(set(v2, 1, 2, true) == VM_LC_EBUSY);
    TEST_ASSERT(v2->config->vcpu_pcpu[0] == 2 && v2->config->vcpu_pcpu[1] == 3 &&
                !v2->config->rt && n_ptreset == 0);
    TEST_ASSERT(set(v2, 1, 1, false) == VM_LC_OK);
    TEST_ASSERT(v2->config->vcpu_pcpu[0] == 1 && v2->config->vcpu_pcpu[1] == 1);
    TEST_ASSERT(n_ptreset == 1);                    /* its lines re-routed */
    TEST_ASSERT(vm_configs[2].vcpu_pcpu[0] == 2);   /* the board's untouched */

    /* Real-time on 3-2, swapped: adopted as declared. */
    TEST_ASSERT(set(v2, 3, 2, true) == VM_LC_OK);
    TEST_ASSERT(v2->config->vcpu_pcpu[0] == 3 && v2->config->vcpu_pcpu[1] == 2 &&
                v2->config->rt);

    /* Its pCPUs are nobody else's: VM3 refused there, rt or not -- and at
     * start too, where VM3's create put back the board's 2-3. */
    TEST_ASSERT(vm_create(v3, &vm_configs[3]) == VM_LC_OK);
    TEST_ASSERT(set(v3, 1, 2, false) == VM_LC_EBUSY);
    TEST_ASSERT(set(v3, 3, 1, false) == VM_LC_EBUSY);
    TEST_ASSERT(vm_start(v3) == VM_LC_EBUSY && v3->lc == VM_LC_CREATED);
    /* ...and VM3, only created on them, does not refuse VM2's start. */
    TEST_ASSERT(vm_start(v2) == VM_LC_OK && v2->lc == VM_LC_STARTED);
    TEST_ASSERT(set(v3, 1, 1, false) == VM_LC_OK && vm_start(v3) == VM_LC_OK);

    /* Started: no change any more (a reset back to CREATED allows one). */
    TEST_ASSERT(set(v2, 3, 2, true) == VM_LC_EINVAL);
    TEST_ASSERT(v2->config->vcpu_pcpu[0] == 3 && v2->config->rt);

    /* Destroyed and created again: the board's affinity, not real-time. */
    pause(v2, true);
    TEST_ASSERT(vm_destroy(v2) == VM_LC_OK);
    TEST_ASSERT(vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(v2->config->vcpu_pcpu[0] == 2 && v2->config->vcpu_pcpu[1] == 3 &&
                !v2->config->rt);
    pause(v2, true);
    TEST_ASSERT(vm_destroy(v2) == VM_LC_OK);
    pause(v3, true);
    TEST_ASSERT(vm_destroy(v3) == VM_LC_OK);

    /* The first to hold a pCPU wins. A real-time VM2 resets, CREATED while
     * its device model loads it again; VM3's creates its VM meanwhile. */
    TEST_ASSERT(vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(vm_create(v3, &vm_configs[3]) == VM_LC_OK);
    TEST_ASSERT(set(v2, 3, 2, true) == VM_LC_OK);       /* its first launch: VM3 only created */
    TEST_ASSERT(vm_start(v2) == VM_LC_OK);
    TEST_ASSERT(vm_destroy(v3) == VM_LC_OK);
    pause(v2, true);
    TEST_ASSERT(vm_reset(v2) == VM_LC_OK && vm_create(v2, &vm_configs[2]) == VM_LC_EINVAL);
    TEST_ASSERT(vm_create(v3, &vm_configs[3]) == VM_LC_OK && v2->lc == VM_LC_CREATED);
    TEST_ASSERT(vm_start(v3) == VM_LC_EBUSY && set(v3, 2, 3, false) == VM_LC_EBUSY);
    TEST_ASSERT(vm_start(v2) == VM_LC_OK && v2->config->rt);
    pause(v2, true);
    TEST_ASSERT(vm_destroy(v2) == VM_LC_OK);
    /* Started on the board's own, VM3 holds them, its reset included, to
     * its destroy. */
    TEST_ASSERT(vm_start(v3) == VM_LC_OK && vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(set(v2, 3, 2, true) == VM_LC_EBUSY);
    pause(v3, true);
    TEST_ASSERT(vm_reset(v3) == VM_LC_OK && set(v2, 3, 2, true) == VM_LC_EBUSY);
    TEST_ASSERT(vm_destroy(v3) == VM_LC_OK && vm_create(v3, &vm_configs[3]) == VM_LC_OK);
    TEST_ASSERT(set(v2, 3, 2, true) == VM_LC_OK);
    TEST_ASSERT(vm_destroy(v3) == VM_LC_OK && vm_destroy(v2) == VM_LC_OK);

    /* A refused call holds nothing: the TEE full, a pCPU of the Service
     * VM's, a real-time VM on one pCPU twice. */
    TEST_ASSERT(vm_create(v2, &vm_configs[2]) == VM_LC_OK && vm_create(v3, &vm_configs[3]) == VM_LC_OK);
    tee_rc = VM_LC_ENOSPC;
    TEST_ASSERT(vm_set_affinity(v3, (const u8[VCPUS_PER_VM]){2, 3}, 2U, false, false, true) == VM_LC_ENOSPC);
    tee_rc = VM_LC_OK;
    TEST_ASSERT(set(v3, 0, 2, false) == VM_LC_EBUSY && set(v3, 2, 2, true) == VM_LC_EINVAL);
    TEST_ASSERT(set(v2, 3, 2, true) == VM_LC_OK);
    /* A destroy that fails keeps the hold: its vCPUs not stopped yet, or
     * the arch's part refused. */
    TEST_ASSERT(vm_start(v2) == VM_LC_OK && vm_destroy(v2) == VM_LC_EBUSY);
    TEST_ASSERT(set(v3, 2, 1, false) == VM_LC_EBUSY);
    pause(v2, true);
    arch_destroy_rc = VM_LC_EBUSY;
    TEST_ASSERT(vm_destroy(v2) == VM_LC_EBUSY && set(v3, 2, 1, false) == VM_LC_EBUSY);
    arch_destroy_rc = 0;
    /* Set before any start is a hold too, and one destroyed unstarted ends;
     * two that are not real-time share. Set again, the old pCPUs are free,
     * and the VM that took them keeps them. */
    TEST_ASSERT(vm_destroy(v2) == VM_LC_OK && vm_create(v2, &vm_configs[2]) == VM_LC_OK);
    TEST_ASSERT(set(v3, 2, 3, false) == VM_LC_OK && set(v2, 3, 2, true) == VM_LC_EBUSY);
    TEST_ASSERT(set(v2, 3, 2, false) == VM_LC_OK && set(v3, 2, 3, true) == VM_LC_EBUSY);
    TEST_ASSERT(set(v2, 1, 1, false) == VM_LC_OK && set(v3, 2, 3, true) == VM_LC_OK);
    TEST_ASSERT(set(v2, 2, 3, false) == VM_LC_EBUSY && v2->config->vcpu_pcpu[0] == 1 && vm_start(v2) == VM_LC_OK);
    pause(v2, true);
    TEST_ASSERT(vm_destroy(v3) == VM_LC_OK && vm_destroy(v2) == VM_LC_OK);
}

/* Two CPUs claim pCPUs 2-3 at once: VM3's call comes while VM2's
 * SET_AFFINITY is between its check and its hold (in vm_arch_tee). It
 * waits, then finds them held. */
static int claim_rc;

static void *claim_thread(void *arg)
{
    claim_rc = vm_set_affinity(arg, (const u8[VCPUS_PER_VM]){3, 2}, 2U, true, false, true);
    __atomic_store_n(&tee_slow, 2, __ATOMIC_RELEASE);   /* refused before it */
    return NULL;
}

static void claim_race(void)
{
    struct vm *v2 = &vm[2], *v3 = &vm[3];
    pthread_t t;

    for (u32 i = 0; i < 2U; i++) {
        TEST_ASSERT(vm_create(v2, &vm_configs[2]) == VM_LC_OK && vm_create(v3, &vm_configs[3]) == VM_LC_OK);
        __atomic_store_n(&tee_slow, 1, __ATOMIC_RELEASE);
        TEST_ASSERT(pthread_create(&t, NULL, claim_thread, v2) == 0);
        while (__atomic_load_n(&tee_slow, __ATOMIC_ACQUIRE) == 1)
            ;
        TEST_ASSERT((i == 0U ? set(v3, 2, 3, false) : vm_start(v3)) == VM_LC_EBUSY);
        TEST_ASSERT(pthread_join(t, NULL) == 0 && claim_rc == VM_LC_OK && vm_start(v2) == VM_LC_OK);
        pause(v2, true);
        pause(v3, true);
        TEST_ASSERT(vm_destroy(v3) == VM_LC_OK && vm_destroy(v2) == VM_LC_OK);
    }
}

static void *destroy_thread(void *arg)
{
    claim_rc = vm_destroy(arg);
    return NULL;
}

static int create_rc, creating;

static void *create_thread(void *arg)
{
    __atomic_store_n(&creating, 1, __ATOMIC_RELEASE);
    create_rc = vm_create(arg, &vm_configs[2]);
    __atomic_store_n(&creating, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* A create of VM2 waits for VM2's slow destroy, VM3's claims do not. And
 * VM2's old hold is over at every point of that create. */
static void create_race(void)
{
    struct vm *v2 = &vm[2], *v3 = &vm[3];
    pthread_t d, c;
    int rc = VM_LC_OK;

    for (u32 i = 0; i < 200U; i++) {
        TEST_ASSERT(vm_create(v2, &vm_configs[2]) == VM_LC_OK && vm_create(v3, &vm_configs[3]) == VM_LC_OK);
        TEST_ASSERT(set(v2, 3, 2, true) == VM_LC_OK);
        if (i == 0U) {
            __atomic_store_n(&slow, 1, __ATOMIC_RELEASE);
            TEST_ASSERT(pthread_create(&d, NULL, destroy_thread, v2) == 0);
            while (__atomic_load_n(&slow, __ATOMIC_ACQUIRE) == 1)
                ;
        } else {
            TEST_ASSERT(vm_destroy(v2) == VM_LC_OK);
        }
        __atomic_store_n(&creating, 1, __ATOMIC_RELEASE);
        TEST_ASSERT(pthread_create(&c, NULL, create_thread, v2) == 0);
        if (i == 0U) {
            nanosleep(&(struct timespec){ .tv_nsec = 20000000L }, NULL);    /* it waits by now */
            TEST_ASSERT(set(v3, 1, 1, false) == VM_LC_OK && vm_start(v3) == VM_LC_OK);
            TEST_ASSERT(__atomic_exchange_n(&slow, 3, __ATOMIC_ACQ_REL) == 2);
            TEST_ASSERT(pthread_join(d, NULL) == 0 && claim_rc == VM_LC_OK);
            pause(v3, true);
            TEST_ASSERT(vm_reset(v3) == VM_LC_OK);
        }
        while (__atomic_load_n(&creating, __ATOMIC_ACQUIRE) != 0)
            rc |= set(v3, 2, 3, true);
        TEST_ASSERT(pthread_join(c, NULL) == 0 && create_rc == VM_LC_OK && rc == VM_LC_OK);
        TEST_ASSERT(set(v3, 2, 3, true) == VM_LC_OK);
        TEST_ASSERT(vm_destroy(v3) == VM_LC_OK && vm_destroy(v2) == VM_LC_OK);
    }
}

static int stop_done;

static void *stop_thread(void *arg)
{
    vm_guest_stop(arg, VM_LIFELINE_GUEST_RESET);   /* boot_len 0: a lifeline only, no system off */
    __atomic_store_n(&stop_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* A line a guest can repeat at will prints the first 8 times, then one
 * in 1024 (a count wrapping to 0 prints too), counted per VM and kind:
 * neither another kind nor another VM is silenced by a flood. */
static void test_vm_log(void)
{
    struct vm *a = &vm[1], *b = &vm[0];

    memset(a->log_count, 0, sizeof(a->log_count));
    memset(b->log_count, 0, sizeof(b->log_count));
    for (u32 n = 1; n <= 8U; n++)
        TEST_ASSERT(vm_log_ok(a, VM_LOG_HVC) && a->log_count[VM_LOG_HVC] == n);
    TEST_ASSERT(!vm_log_ok(a, VM_LOG_HVC));
    for (u32 k = 0; k < VM_LOG_KINDS; k++)         /* the other kinds still print */
        TEST_ASSERT(k == VM_LOG_HVC || vm_log_ok(a, k));
    for (u32 n = 2; n <= 8U; n++)                    /* an UNDEF flood spares RAZ and done */
        TEST_ASSERT(vm_log_ok(a, VM_LOG_UNDEF));
    TEST_ASSERT(!vm_log_ok(a, VM_LOG_UNDEF) && vm_log_ok(a, VM_LOG_SYSREG) && vm_log_ok(a, VM_LOG_DONE));
    TEST_ASSERT(vm_log_ok(b, VM_LOG_HVC) && b->log_count[VM_LOG_HVC] == 1U);   /* another VM's own */
    while (a->log_count[VM_LOG_HVC] < 1023U)
        TEST_ASSERT(!vm_log_ok(a, VM_LOG_HVC));
    TEST_ASSERT(vm_log_ok(a, VM_LOG_HVC) && !vm_log_ok(a, VM_LOG_HVC));   /* the 1024th */
    a->log_count[VM_LOG_SYSREG] = ~0U;
    TEST_ASSERT(vm_log_ok(a, VM_LOG_SYSREG) && a->log_count[VM_LOG_SYSREG] == 0U);
    memset(a->log_count, 0, sizeof(a->log_count));
    memset(b->log_count, 0, sizeof(b->log_count));
}

int main(void)
{
    int rc;
    struct vm *m = &vm[1], *svc = &vm[0];

    test_vm_log();

    TEST_ASSERT(pg_pool_init(&pool, mem, 16) == 0);
    io_req_pages_init(NR_VMS);
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &vm_configs[i];      /* as vm_init leaves every slot */
    }

    /* EMPTY: only create is legal. */
    TEST_ASSERT(m->lc == VM_LC_EMPTY);
    TEST_ASSERT(vm_start(m) == VM_LC_EINVAL);
    TEST_ASSERT(vm_reset(m) == VM_LC_EINVAL);
    TEST_ASSERT(vm_destroy(m) == VM_LC_EINVAL);

    /* An arch create that fails leaves the slot EMPTY. */
    reset_counts();
    arch_create_fail = 1;
    /* One answer for any arch failure: never confused with EINVAL. */
    TEST_ASSERT(vm_create(m, &vm_configs[1]) == VM_LC_ENOMEM);
    TEST_ASSERT(m->lc == VM_LC_EMPTY && n_vreset == 0 && n_vuart == 0 && n_vwdt == 0);

    /* create: arch create once, every vCPU OFF, vCPU0 reset. */
    reset_counts();
    m->vcpu[1].state = VCPU_RUNNABLE;               /* stale state is cleared */
    TEST_ASSERT(vm_create(m, &vm_configs[1]) == VM_LC_OK);
    TEST_ASSERT(m->lc == VM_LC_CREATED && m->config == &vm_configs[1]);
    TEST_ASSERT(n_create == 1 && n_vreset == 1 && n_vuart == 1 && n_vwdt == 1 && n_throttle == 1);
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        TEST_ASSERT(m->vcpu[i].state == VCPU_OFF && m->vcpu[i].owner == m &&
                    m->vcpu[i].vcpu_idx == i && !m->vcpu[i].launched);
    TEST_ASSERT(vm_create(m, &vm_configs[1]) == VM_LC_EINVAL);
    TEST_ASSERT(vm_reset(m) == VM_LC_EINVAL);

    /* start: vCPU0 RUNNABLE, once. */
    TEST_ASSERT(vm_start(m) == VM_LC_OK);
    TEST_ASSERT(m->lc == VM_LC_STARTED && m->vcpu[0].state == VCPU_RUNNABLE);
    TEST_ASSERT(m->vcpu[1].state == VCPU_OFF);
    TEST_ASSERT(vm_start(m) == VM_LC_EINVAL);
    TEST_ASSERT(vm_create(m, &vm_configs[1]) == VM_LC_EINVAL);

    /* reset/destroy of a running VM need it paused AND quiesced. */
    TEST_ASSERT(vm_reset(m) == VM_LC_EBUSY);
    TEST_ASSERT(vm_destroy(m) == VM_LC_EBUSY);
    pause(m, false);
    TEST_ASSERT(vm_reset(m) == VM_LC_EBUSY);
    TEST_ASSERT(vm_destroy(m) == VM_LC_EBUSY);
    TEST_ASSERT(m->lc == VM_LC_STARTED && n_arch_reset == 0);   /* refused: firmware untouched */

    /* reset: back to CREATED, every vCPU destroyed and OFF, vCPU0 reset,
     * no longer paused. */
    reset_counts();
    pause(m, true);
    m->vcpu[1].state = VCPU_RUNNABLE;
    m->vcpu[0].launched = m->vcpu[1].launched = true;   /* it has run */
    /* ...and vCPU1 was waiting on an MMIO access the device model holds. */
    m->vcpu[1].io_wait.active = true;
    io_req_page_get(1)->slot[1].processed = ACRN_IOREQ_STATE_PROCESSING;
    TEST_ASSERT(vm_reset(m) == VM_LC_OK);
    /* The access is dropped with it: no waiter, the slot is free again. */
    TEST_ASSERT(!m->vcpu[1].io_wait.active);
    TEST_ASSERT(io_req_page_get(1)->slot[1].processed == ACRN_IOREQ_STATE_FREE);
    TEST_ASSERT(m->lc == VM_LC_CREATED && !vm_is_paused(m));
    TEST_ASSERT(n_vdestroy == VCPUS_PER_VM && n_vreset == 1 && n_create == 0 && n_vuart == 1 &&
                n_vwdt == 1);
    TEST_ASSERT(n_iommu == 0);         /* a reset keeps its devices */
    TEST_ASSERT(n_quiesce == 1 && n_arch_reset == 1);   /* quiet, firmware told */
    TEST_ASSERT(n_ptreset == 1 && n_ptrel == 0);   /* and its bindings, re-armed */
    TEST_ASSERT(n_dmline == VIRQ_MAX);      /* a DM level line high at reset drops */
    TEST_ASSERT(n_throttle == 1);           /* the rebooted guest is unthrottled */
    /* Never launched again: the next entry loads it fresh instead of
     * resuming the CPU state it had before the reset. */
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        TEST_ASSERT(m->vcpu[i].state == VCPU_OFF && !m->vcpu[i].launched);

    /* destroy that the arch cannot do yet: nothing changes. */
    reset_counts();
    arch_destroy_rc = VM_LC_ENOSYS;
    TEST_ASSERT(vm_destroy(m) == VM_LC_ENOSYS);
    TEST_ASSERT(m->lc == VM_LC_CREATED && n_vdestroy == 0 && tables[1] != NULL && n_vuart == 0 &&
                n_iommu == 0 && n_ptrel == 0 && n_quiesce == 0);

    /* destroy from CREATED: arch destroy and every vCPU, slot EMPTY. */
    reset_counts();
    TEST_ASSERT(vm_destroy(m) == VM_LC_OK);
    TEST_ASSERT(m->lc == VM_LC_EMPTY && n_destroy == 1 && n_vdestroy == VCPUS_PER_VM && n_vuart == 1 &&
                n_vwdt == 1 && n_iommu == 1 && n_ptrel == 1 && n_ptreset == 0);
    TEST_ASSERT(n_quiesce == 1 && quiesce_iommu == 0);   /* quiet, then out of the domain */
    TEST_ASSERT(n_arch_reset == 0);                      /* vm_arch_destroy's */
    TEST_ASSERT(n_dmline == VIRQ_MAX && n_throttle == 1);
    TEST_ASSERT(pg_pool_used(&pool) == 0 && ids == 0);

    /* The Service VM is never reset or destroyed. */
    TEST_ASSERT(vm_create(svc, &vm_configs[0]) == VM_LC_OK);
    TEST_ASSERT(vm_start(svc) == VM_LC_OK);
    pause(svc, true);
    TEST_ASSERT(vm_reset(svc) == VM_LC_EPERM);
    TEST_ASSERT(vm_destroy(svc) == VM_LC_EPERM);
    TEST_ASSERT(svc->lc == VM_LC_STARTED);

    /* create -> start -> pause -> destroy, 100 times: nothing leaks. */
    reset_counts();
    u32 base_used = pg_pool_used(&pool), base_ids = ids;
    for (u32 i = 0; i < 100; i++) {
        TEST_ASSERT(vm_create(m, &vm_configs[1]) == VM_LC_OK);
        TEST_ASSERT(vm_start(m) == VM_LC_OK);
        m->pause_state = (u64)i << 1;               /* a later epoch, not paused */
        pause(m, true);
        TEST_ASSERT(vm_destroy(m) == VM_LC_OK);
    }
    TEST_ASSERT(n_create == 100 && n_destroy == 100);
    TEST_ASSERT(pg_pool_used(&pool) == base_used && ids == base_ids);
    TEST_ASSERT(m->lc == VM_LC_EMPTY);

    /* Lifeline: each post records the event, counts up, notifies once; the
     * 8-bit count wraps rather than spilling into the event field. */
    TEST_ASSERT(m->lifeline == 0U);
    vm_lifeline_post(m, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(m->lifeline == (1U << 8 | VM_LIFELINE_GUEST_OFF) && n_upcall == 1);
    vm_lifeline_post(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(m->lifeline == (2U << 8 | VM_LIFELINE_GUEST_RESET) && n_upcall == 2);
    m->lifeline = 0xFFU << 8 | VM_LIFELINE_GUEST_OFF;
    vm_lifeline_post(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(m->lifeline == VM_LIFELINE_GUEST_RESET);

    /* The guest stops itself from vCPU0 on pCPU0: every vCPU OFF, only a
     * sibling running on another pCPU is kicked, then the lifeline. */
    m->config = &vm_configs[1];
    percpu[1].cpu_id = 1;
    m->lifeline = 0;
    m->vcpu[0].state = VCPU_RUNNING;
    m->vcpu[1].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(n_kick == 1 && last_kick == 1);
    TEST_ASSERT(m->vcpu[0].state == VCPU_OFF && m->vcpu[1].state == VCPU_OFF);
    TEST_ASSERT(m->lifeline == (1U << 8 | VM_LIFELINE_GUEST_RESET) && n_upcall == 4);
    m->vcpu[0].state = VCPU_RUNNING;                /* a parked sibling: no kick */
    m->vcpu[1].state = VCPU_BLOCKED;
    vm_guest_stop(m, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_kick == 1 && m->vcpu[1].state == VCPU_OFF);
    m->vcpu[1].state = VCPU_RUNNABLE;
    vm_guest_stop(m, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_kick == 1 && m->vcpu[1].state == VCPU_OFF);
    x86_this_percpu = &percpu[1];                   /* from vCPU1: vCPU0's pCPU */
    m->vcpu[0].state = VCPU_RUNNING;
    m->vcpu[1].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(n_kick == 2 && last_kick == 0 && m->lifeline == (4U << 8 | VM_LIFELINE_GUEST_OFF));
    TEST_ASSERT(m->stopping == 1U && m->vcpu[0].on_claim == 0U && m->vcpu[1].on_claim == 0U);

    /* a sibling's CPU_ON holds vCPU1's claim: the stop waits for it, then
     * stops the vCPU that CPU_ON started */
    {
        pthread_t th;

        m->vcpu[0].state = VCPU_BLOCKED;            /* the stop's progress: OFF once past it */
        m->vcpu[1].state = VCPU_OFF;
        m->vcpu[1].on_claim = 1U;
        __atomic_store_n(&stop_done, 0, __ATOMIC_RELEASE);
        TEST_ASSERT(pthread_create(&th, NULL, stop_thread, m) == 0);
        while (__atomic_load_n(&m->vcpu[0].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            ;
        nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
        TEST_ASSERT(__atomic_load_n(&stop_done, __ATOMIC_ACQUIRE) == 0);
        __atomic_store_n(&m->vcpu[1].state, VCPU_ON_PENDING, __ATOMIC_RELEASE);
        __atomic_store_n(&m->vcpu[1].on_claim, 0U, __ATOMIC_RELEASE);
        TEST_ASSERT(pthread_join(th, NULL) == 0);
        TEST_ASSERT(stop_done == 1 && m->vcpu[1].state == VCPU_OFF && m->vcpu[1].on_claim == 0U);
    }

    /* a VM that keeps its boot image is rebooted from it, by
     * vCPU0's pCPU (pCPU0) once every pCPU of it confirmed the pause. */
    rcfg = vm_configs[1];
    rcfg.ram_pa = (uintptr_t)part;
    rcfg.mem_size = sizeof(part);
    rcfg.boot_off = 1024;
    rcfg.boot_len = sizeof(image);
    rcfg.boot_copy_pa = (uintptr_t)image;
    memset(image, 0xB0, sizeof(image));
    x86_this_percpu = &percpu[0];
    TEST_ASSERT(vm_create(m, &rcfg) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    TEST_ASSERT(vm_restart(m) == VM_LC_EINVAL);    /* nothing asked */
    m->fault_reports = 9U;                          /* the last boot's faults, past its loud ones */
    m->fault_parks = 10U;
    m->log_count[VM_LOG_HVC] = 11U;                 /* and its logged calls */
    memset(part, 0x5A, sizeof(part));               /* the last boot's data */
    n_kick = 0;
    m->vcpu[0].state = VCPU_RUNNING;
    m->vcpu[1].state = VCPU_BLOCKED;
    vm_guest_stop(m, VM_LIFELINE_GUEST_OFF);        /* power-off: it stays off */
    TEST_ASSERT(!m->restart && !vm_is_paused(m) && n_kick == 0);
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    /* Paused, and pCPU1 kicked to its safe point to confirm. */
    TEST_ASSERT(m->restart && vm_is_paused(m) && n_kick == 1 && last_kick == 1);
    TEST_ASSERT((m->lifeline & 0xFFU) == VM_LIFELINE_GUEST_RESET);
    fake_quiesced = false;                          /* pCPU1 not there yet */
    TEST_ASSERT(vm_restart(m) == VM_LC_EBUSY && m->restart && part[0] == 0x5A);
    fake_quiesced = true;
    reset_counts();
    n_clean = 0;
    clean_total = 0;
    /* VM_SCRUB_CHUNK is 640 here, two steps a call: the RAM comes back
     * in four calls, the window [1024, 1536) split across the first two;
     * in between the slot is EMPTY, not rebuilt, the request word gone. */
    TEST_ASSERT(vm_restart(m) == VM_LC_EBUSY && m->lc == VM_LC_EMPTY && !m->restart);
    TEST_ASSERT(m->scrub_left == sizeof(part) - 1280 && n_create == 0);
    TEST_ASSERT(part[1023] == 0 && part[1024] == 0xB0 && part[1280] == 0x5A);
    TEST_ASSERT(vm_create(m, &rcfg) == VM_LC_EBUSY);    /* not the Service VM's yet */
    /* the Service VM's destroy and reset wait for it, then act on the
     * rebuilt VM: never told "gone" while it comes back */
    TEST_ASSERT(vm_destroy(m) == VM_LC_EBUSY && vm_reset(m) == VM_LC_EBUSY);
    TEST_ASSERT(vm_restart(m) == VM_LC_EBUSY && vm_restart(m) == VM_LC_EBUSY);
    TEST_ASSERT(m->scrub_left == sizeof(part) - 3 * 1280 && n_mapped == 0);
    TEST_ASSERT(vm_restart(m) == VM_LC_OK && m->scrub_left == 0);
    TEST_ASSERT(m->fault_reports == 9U && m->fault_parks == 10U);   /* its own reboot: the count goes on */
    TEST_ASSERT(m->log_count[VM_LOG_HVC] == 11U);
    TEST_ASSERT(create_scrub != 0);         /* created before it read 0: never off */
    TEST_ASSERT(!m->restart && m->lc == VM_LC_STARTED && !vm_is_paused(m));
    TEST_ASSERT(m->vcpu[0].state == VCPU_RUNNABLE && m->vcpu[1].state == VCPU_OFF);
    TEST_ASSERT(n_destroy == 1 && n_iommu == 1 && n_create == 1 && n_vreset == 1);
    bool fresh = true;
    for (u32 i = 0; i < sizeof(part); i++)
        fresh &= part[i] == (i >= 1024 && i < 1024 + sizeof(image) ? 0xB0 : 0);
    TEST_ASSERT(fresh);
    TEST_ASSERT(n_clean == 7 && clean_p == part && clean_total == sizeof(part) &&
                clean_len == sizeof(part) - 3 * 1280);   /* the 7th step's 256 */
    TEST_ASSERT(n_mapped == 0);                     /* the window closed */

    /* The Service VM's call wins: resumed, destroyed or reset first, the
     * request is dropped and the RAM left alone. */
    memset(part, 0x5A, sizeof(part));
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(vm_resume(m) == 0);
    TEST_ASSERT(vm_restart(m) == VM_LC_EINVAL && !m->restart && part[0] == 0x5A);
    m->vcpu[0].state = VCPU_RUNNING;                /* resumed, then its own pause */
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(vm_resume(m) == 0 && vm_pause(m) == 0);
    TEST_ASSERT(vm_restart(m) == VM_LC_EINVAL && !m->restart && part[0] == 0x5A);
    TEST_ASSERT(vm_resume(m) == 0);
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(vm_reset(m) == VM_LC_OK && !m->restart);
    TEST_ASSERT(m->stopping == 0U);                 /* a reset VM's vCPUs may start again */
    TEST_ASSERT(m->fault_reports == 9U && m->fault_parks == 10U);   /* the DM's reset of it: the same guest */
    TEST_ASSERT(vm_start(m) == VM_LC_OK);
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(vm_destroy(m) == VM_LC_OK && !m->restart);
    TEST_ASSERT(vm_restart(m) == VM_LC_EINVAL && part[0] == 0x5A);
    TEST_ASSERT(m->fault_reports == 9U && m->fault_parks == 10U);   /* destroyed: the slot's last guest */

    /* A rebuild that fails leaves the slot EMPTY and the request gone. */
    TEST_ASSERT(vm_create(m, &rcfg) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    TEST_ASSERT(m->fault_reports == 0U && m->fault_parks == 0U);   /* a new guest: its first faults print */
    TEST_ASSERT(m->log_count[VM_LOG_HVC] == 0U);                   /* and its first logged calls */
    m->fault_reports = 9U;
    m->fault_parks = 10U;
    TEST_ASSERT(vm_create(m, &rcfg) == VM_LC_EINVAL && m->fault_reports == 9U && m->fault_parks == 10U);
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    arch_create_fail = 1;
    while ((rc = vm_restart(m)) == VM_LC_EBUSY)         /* the RAM first */
        ;
    TEST_ASSERT(rc == VM_LC_ENOMEM && m->lc == VM_LC_EMPTY && !m->restart &&
                m->scrub_left == 0);
    arch_create_fail = 0;

    /* RAM the arch cannot map: the same, and the RAM is left alone. */
    TEST_ASSERT(vm_create(m, &rcfg) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    memset(part, 0x5A, sizeof(part));
    map_fail = 1;
    TEST_ASSERT(vm_restart(m) == VM_LC_EINVAL && m->lc == VM_LC_EMPTY &&
                !m->restart && part[0] == 0x5A);
    map_fail = 0;
    /* ... and when it fails half way: dropped there, the slot left EMPTY
     * and free for the Service VM to create again. */
    TEST_ASSERT(vm_create(m, &rcfg) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    memset(part, 0x5A, sizeof(part));
    TEST_ASSERT(vm_restart(m) == VM_LC_EBUSY && m->scrub_left != 0);
    map_fail = 1;
    TEST_ASSERT(vm_restart(m) == VM_LC_EINVAL && m->lc == VM_LC_EMPTY &&
                m->scrub_left == 0 && part[1280] == 0x5A);
    map_fail = 0;
    TEST_ASSERT(vm_restart(m) == VM_LC_EINVAL);         /* nothing left asked */

    /* Under the Service VM's own pause (a second-stage edit) the reset only
     * stops it: the pause and what follows stay the Service VM's. */
    TEST_ASSERT(vm_create(m, &rcfg) == VM_LC_OK && vm_start(m) == VM_LC_OK);
    pause(m, false);
    m->vcpu[0].state = VCPU_RUNNING;
    vm_guest_stop(m, VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(!m->restart && m->vcpu[0].state == VCPU_OFF);

    /* vm_init's check: the window inside the VM's RAM, the copy outside
     * every static VM's RAM (VM0's here is [0x100000, 0x200000)). */
    struct vm_config c = rcfg;
    TEST_ASSERT(vm_boot_image_ok(&c));
    c.boot_len = 0;
    c.boot_off = ~(uintptr_t)0;
    TEST_ASSERT(vm_boot_image_ok(&c));              /* no image: nothing to check */
    c = rcfg;
    c.boot_off = sizeof(part) - sizeof(image) + 1;  /* runs past the RAM */
    TEST_ASSERT(!vm_boot_image_ok(&c));
    c.boot_off = sizeof(part) + 1;
    TEST_ASSERT(!vm_boot_image_ok(&c));
    c = rcfg;
    c.boot_copy_pa = 0x100000 - sizeof(image) + 1;  /* its last byte in VM0 */
    TEST_ASSERT(!vm_boot_image_ok(&c));
    c.boot_copy_pa = 0x100000 - sizeof(image);      /* just below */
    TEST_ASSERT(vm_boot_image_ok(&c));
    c.boot_copy_pa = 0x200000;                      /* just above */
    TEST_ASSERT(vm_boot_image_ok(&c));
    c.boot_copy_pa = ~(uintptr_t)0 - 8;             /* wraps */
    TEST_ASSERT(!vm_boot_image_ok(&c));
    c = rcfg;
    c.load_order = VM_LOAD_POST_LAUNCHED;           /* the DM reloads those */
    TEST_ASSERT(!vm_boot_image_ok(&c));

    leaving_case();
    system_off_case();
    affinity_case();
    claim_race();
    create_race();
    printf("vm_lifecycle %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
