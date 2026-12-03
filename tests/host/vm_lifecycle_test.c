/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-045/common slice A: the VM lifecycle state machine (ADR-0037) against
 * fake arch hooks that take real resources -- pages from a pg_pool for the
 * "second-stage tables", bits of a bitmap for the "VM identifier" -- so a
 * missing or unpaired hook call shows up as a leak. */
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
const struct vm_config vm_configs[NR_VMS] = { [1] = { .vcpu_pcpu = {0, 1} } };
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];

static int n_kick, last_kick = -1;
void cpu_arch_kick(u32 pcpu)
{
    n_kick++;
    last_kick = (int)pcpu;
}

static u64 mem[16 * 512] __attribute__((aligned(4096)));
static struct pg_pool pool;
static u64 *tables[NR_VMS];
static u32 ids;                         /* bit i = identifier i in use */
static u32 vm_id_bit[NR_VMS];           /* the identifier each VM holds */
static int arch_create_fail, arch_destroy_rc;
static int n_create, n_destroy, n_vreset, n_vdestroy, n_vuart, n_dmline, n_iommu, n_ptrel, n_ptreset;

int vm_arch_create(struct vm *m)
{
    n_create++;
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

int vm_arch_destroy(struct vm *m)
{
    n_destroy++;
    if (arch_destroy_rc != 0)
        return arch_destroy_rc;
    pg_pool_free(&pool, tables[m->id]);
    tables[m->id] = NULL;
    ids &= ~vm_id_bit[m->id];
    vm_id_bit[m->id] = 0;
    return 0;
}

/* HV-028/common: a destroyed VM's devices stop reaching its RAM. */
void iommu_vm_release(struct vm *m)
{
    (void)m;
    n_iommu++;
}

/* HV-048: passthrough bindings released on destroy, re-armed on reset. */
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

/* DM-011: the VM's console state is emptied on create, reset, destroy. */
/* DM-006/AMD: every line is offered back for the device model. */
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
    n_create = n_destroy = n_vreset = n_vdestroy = n_vuart = n_dmline = n_iommu = 0;
    n_ptrel = n_ptreset = 0;
    arch_create_fail = 0;
    arch_destroy_rc = 0;
}

int main(void)
{
    struct vm *m = &vm[1], *svc = &vm[0];

    TEST_ASSERT(pg_pool_init(&pool, mem, 16) == 0);
    io_req_pages_init(NR_VMS);
    for (u32 i = 0; i < NR_VMS; i++)
        vm[i].id = i;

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
    TEST_ASSERT(m->lc == VM_LC_EMPTY && n_vreset == 0 && n_vuart == 0);

    /* create: arch create once, every vCPU OFF, vCPU0 reset. */
    reset_counts();
    m->vcpu[1].state = VCPU_RUNNABLE;               /* stale state is cleared */
    TEST_ASSERT(vm_create(m, &vm_configs[1]) == VM_LC_OK);
    TEST_ASSERT(m->lc == VM_LC_CREATED && m->config == &vm_configs[1]);
    TEST_ASSERT(n_create == 1 && n_vreset == 1 && n_vuart == 1);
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
    TEST_ASSERT(m->lc == VM_LC_STARTED);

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
    TEST_ASSERT(n_vdestroy == VCPUS_PER_VM && n_vreset == 1 && n_create == 0 && n_vuart == 1);
    TEST_ASSERT(n_iommu == 0);         /* a reset keeps its devices */
    TEST_ASSERT(n_ptreset == 1 && n_ptrel == 0);   /* and its bindings, re-armed */
    TEST_ASSERT(n_dmline == VIRQ_MAX);      /* a DM level line high at reset drops */
    /* Never launched again: the next entry loads it fresh instead of
     * resuming the CPU state it had before the reset. */
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        TEST_ASSERT(m->vcpu[i].state == VCPU_OFF && !m->vcpu[i].launched);

    /* destroy that the arch cannot do yet: nothing changes. */
    reset_counts();
    arch_destroy_rc = VM_LC_ENOSYS;
    TEST_ASSERT(vm_destroy(m) == VM_LC_ENOSYS);
    TEST_ASSERT(m->lc == VM_LC_CREATED && n_vdestroy == 0 && tables[1] != NULL && n_vuart == 0 &&
                n_iommu == 0 && n_ptrel == 0);

    /* destroy from CREATED: arch destroy and every vCPU, slot EMPTY. */
    reset_counts();
    TEST_ASSERT(vm_destroy(m) == VM_LC_OK);
    TEST_ASSERT(m->lc == VM_LC_EMPTY && n_destroy == 1 && n_vdestroy == VCPUS_PER_VM && n_vuart == 1 &&
                n_iommu == 1 && n_ptrel == 1 && n_ptreset == 0);
    TEST_ASSERT(n_dmline == VIRQ_MAX);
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

    printf("vm_lifecycle %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
