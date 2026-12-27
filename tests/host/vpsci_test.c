/* SPDX-License-Identifier: BSD-3-Clause */
/* The PSCI dispatch (vpsci.c) on the host, under ASan and UBSan: a
 * directed table of every function's answers and side effects, then
 * random calls from random vCPUs against random target states. The real
 * vCPU state machine is linked in; the scheduler, the vGIC and the
 * unwind are stubs that record what they were asked and check it. */
#include <setjmp.h>
#include <string.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <printk.h>
#include <sched.h>
#include <cpu.h>
#include <vgic.h>
#include <arch/psci.h>
#include <arch/hypercall.h>
#include <arch/sysreg.h>
#include "vpsci.h"
#include "host_test.h"

int tests_run, tests_failed;

struct vm vm[NR_VMS];
static const struct vm_config cfg[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 2 },
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];

static jmp_buf unwind;
static u32 restores, cpu_offs, blocks, stops, stop_event, kicks, last_kick, bad;
static u32 enq[NR_VMS][VCPUS_PER_VM];
static struct vm *stop_vm;
static u32 yields;
static bool lr_pending, spi_pending;    /* what CPU_SUSPEND finds after blocking */
static u64 seed = 0x9E3779B97F4A7C15ULL;

static u64 rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

int printk(const char *fmt, ...) { (void)fmt; return 0; }

void hv_restore(void) { restores++; longjmp(unwind, 1); }
void vgic_cpu_off(void) { cpu_offs++; }
void vcpu_arch_block(struct vcpu *v) { blocks++; if (v != current_vcpu() || v->state != VCPU_BLOCKED) bad++; }
bool vgic_has_pending(struct vcpu *v) { if (v != current_vcpu()) bad++; return lr_pending; }
bool vgic_spi_any(struct vcpu *v) { if (v != current_vcpu()) bad++; return spi_pending; }
/* as the scheduler's: the current vCPU, RUNNABLE, goes to its queue */
void sched_yield_cur(void) { yields++; if (current_vcpu()->state != VCPU_RUNNABLE) bad++; }
void cpu_arch_kick(u32 pcpu) { kicks++; last_kick = pcpu; if (pcpu >= (u32)NR_CPUS) bad++; }
void vm_guest_stop(struct vm *m, u32 event) { stops++; stop_vm = m; stop_event = event; }

/* Only a target CPU_ON has just moved to ON_PENDING may be queued. */
void sched_enqueue(struct vcpu *v)
{
    u32 i = (u32)(v->owner - vm), j = v->vcpu_idx;

    if (i >= (u32)NR_VMS || j >= (u32)VCPUS_PER_VM || v != &vm[i].vcpu[j] ||
        __atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_ON_PENDING)
        bad++;
    else
        enq[i][j]++;
}

static void reset(void)
{
    memset(vm, 0, sizeof(vm));
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i].id = (u16)i;
        vm[i].config = &cfg[i];
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
            vm[i].vcpu[j].arch.hcr_el2 = HCR_EL2_TVM | 0x80000001ULL;
        }
    }
    memset(enq, 0, sizeof(enq));
}

/* One call from vm[i].vcpu[j]: x0 after the call, or ~0 - 0x100 for a
 * call that unwound (CPU_OFF, SUSPEND, SYSTEM_*). */
#define UNWOUND 0xFFFFFFFFFFFFFEFFULL
static u64 suspend_x0;                   /* what a CPU_SUSPEND left for its return */
static u64 call(u32 i, u32 j, u64 fn, u64 a1, u64 a2, u64 a3)
{
    struct arch_regs r;

    memset(&r, 0, sizeof(r));
    r.x[0] = fn; r.x[1] = a1; r.x[2] = a2; r.x[3] = a3;
    percpu[0].cur_vcpu = &vm[i].vcpu[j];
    if (setjmp(unwind) != 0) {
        suspend_x0 = r.x[0];
        return UNWOUND;
    }
    psci_handle(&r);
    return r.x[0];
}

static void directed(void)
{
    static const u32 implemented[] = {
        PSCI_VERSION, PSCI_CPU_OFF, PSCI_CPU_SUSPEND_32, PSCI_CPU_SUSPEND_64,
        PSCI_CPU_ON_32, PSCI_CPU_ON_64, PSCI_AFFINITY_INFO_32, PSCI_AFFINITY_INFO_64,
        PSCI_MIGRATE_INFO_TYPE, PSCI_SYSTEM_OFF, PSCI_SYSTEM_RESET,
        PSCI_SYSTEM_RESET2_32, PSCI_SYSTEM_RESET2_64, PSCI_FEATURES, SMCCC_VERSION,
    };
    struct vcpu *t = &vm[1].vcpu[1];

    reset();
    vm[1].vcpu[0].state = VCPU_RUNNING;
    TEST_ASSERT(call(1, 0, PSCI_VERSION, 0, 0, 0) == PSCI_VERSION_1_1);
    for (u32 k = 0; k < sizeof(implemented) / sizeof(implemented[0]); k++)
        TEST_ASSERT(call(1, 0, PSCI_FEATURES, implemented[k], 0, 0) == PSCI_RET_SUCCESS);
    TEST_ASSERT(call(1, 0, PSCI_FEATURES, 0x84000013U, 0, 0) == PSCI_RET_NOT_SUPPORTED);
    TEST_ASSERT(call(1, 0, PSCI_FEATURES, 0xFFFFFFFF00000000ULL | PSCI_CPU_ON_64, 0, 0)
                == PSCI_RET_SUCCESS);   /* the queried ID is a uint32 */
    TEST_ASSERT(call(1, 0, 0x8400001FU, 0, 0, 0) == PSCI_RET_NOT_SUPPORTED);
    TEST_ASSERT(call(1, 0, PSCI_MIGRATE_INFO_TYPE, 0, 0, 0) == PSCI_TOS_NOT_PRESENT_MP);

    /* AFFINITY_INFO: level 0 only, Aff0 < VCPUS_PER_VM, nothing above */
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 1, 0, 0) == PSCI_AFF_LEVEL_OFF);
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 0, 0, 0) == PSCI_AFF_LEVEL_ON);
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 2, 0, 0) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 0x100, 0, 0) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 0, 1, 0) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_32, 0xFFFFFFFF00000001ULL, 0xFFFFFFFF00000000ULL, 0)
                == PSCI_AFF_LEVEL_OFF);
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 0xFFFFFFFF00000001ULL, 0, 0)
                == PSCI_RET_INVALID_PARAMETERS);

    /* CPU_ON: bad targets refused before anything is touched */
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 2, 0x1000, 7) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 0x10001, 0x1000, 7) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 0, 0x1000, 7) == PSCI_RET_ALREADY_ON);
    TEST_ASSERT(enq[1][0] == 0U && enq[1][1] == 0U && kicks == 0U);

    /* another sibling's CPU_ON is authoring the target: ON_PENDING, its
     * registers and queue left to that one */
    t->on_claim = 1U;
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 1, 0x1000, 7) == PSCI_RET_ON_PENDING);
    TEST_ASSERT(t->state == VCPU_OFF && t->regs.elr_el2 == 0ULL && enq[1][1] == 0U &&
                kicks == 0U && t->on_claim == 1U);
    t->on_claim = 0U;

    /* the VM is stopping (vm_guest_stop): no vCPU starts, the claim is
     * given back */
    vm[1].stopping = 1U;
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 1, 0x1000, 7) == PSCI_RET_INTERNAL_FAILURE);
    TEST_ASSERT(t->state == VCPU_OFF && t->regs.elr_el2 == 0ULL && enq[1][1] == 0U &&
                kicks == 0U && t->on_claim == 0U);
    vm[1].stopping = 0U;

    /* CPU_ON of an OFF vCPU: a warm-reset register file, queued and kicked once */
    for (u32 k = 0; k < 31U; k++)
        t->regs.x[k] = 0xDEAD0000ULL + k;
    t->regs.sp_el1 = 0xBAD;
    t->launched = true;
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_32, 0xFFFFFFFF00000001ULL, 0xFFFFFFFF40080000ULL,
                     0x123456789ULL) == PSCI_RET_SUCCESS);
    TEST_ASSERT(t->state == VCPU_ON_PENDING && enq[1][1] == 1U && kicks == 1U && last_kick == 3U);
    TEST_ASSERT(t->on_claim == 0U);                 /* released once published */
    TEST_ASSERT(t->regs.elr_el2 == 0x40080000ULL && t->regs.x[0] == 0x23456789ULL);
    TEST_ASSERT(t->regs.spsr_el2 == 0x3C5ULL && t->regs.sp_el1 == 0ULL && !t->launched);
    TEST_ASSERT((t->arch.hcr_el2 & HCR_EL2_TVM) == 0ULL &&
                t->arch.hcr_el2 == (vm[1].vcpu[0].arch.hcr_el2 & ~HCR_EL2_TVM));
    {
        u64 any = 0;

        for (u32 k = 1; k < 31U; k++)
            any |= t->regs.x[k];
        TEST_ASSERT(any == 0ULL);
    }
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 1, 0, 0) == PSCI_AFF_LEVEL_ON_PENDING);

    /* a second CPU_ON while the first is pending: ON_PENDING, nothing redone */
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 1, 0x5000, 9) == PSCI_RET_ON_PENDING);
    TEST_ASSERT(enq[1][1] == 1U && kicks == 1U && t->regs.elr_el2 == 0x40080000ULL);
    t->state = VCPU_RUNNING;
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 1, 0x5000, 9) == PSCI_RET_ALREADY_ON);
    TEST_ASSERT(t->on_claim == 0U);                 /* a refusal releases it too */
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 1, 0, 0) == PSCI_AFF_LEVEL_ON);

    /* CPU_OFF: the caller alone, through the vGIC's CPU_OFF, then unwinds */
    TEST_ASSERT(call(1, 1, PSCI_CPU_OFF, 0, 0, 0) == UNWOUND);
    TEST_ASSERT(t->state == VCPU_OFF && cpu_offs == 1U && restores == 1U &&
                vm[1].vcpu[0].state == VCPU_RUNNING);

    /* CPU_SUSPEND: SUCCESS written, the caller blocks, then unwinds */
    TEST_ASSERT(call(1, 0, PSCI_CPU_SUSPEND_64, 0, 0, 0) == UNWOUND);
    TEST_ASSERT(vm[1].vcpu[0].state == VCPU_BLOCKED && blocks == 1U && restores == 2U);
    vm[1].vcpu[0].state = VCPU_RUNNING;

    /* SYSTEM_RESET2: warm only, whatever the upper halves hold */
    TEST_ASSERT(call(1, 0, PSCI_SYSTEM_RESET2_64, 1, 0, 0) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(call(1, 0, PSCI_SYSTEM_RESET2_32, 0x80000000ULL, 0, 0) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(stops == 0U);
    TEST_ASSERT(call(1, 0, PSCI_SYSTEM_RESET2_64, 0xFFFFFFFF00000000ULL, 0, 0) == UNWOUND);
    TEST_ASSERT(stops == 1U && stop_vm == &vm[1] && stop_event == VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(call(1, 0, PSCI_SYSTEM_RESET, 0, 0, 0) == UNWOUND &&
                stop_event == VM_LIFELINE_GUEST_RESET);
    TEST_ASSERT(call(1, 0, PSCI_SYSTEM_OFF, 0, 0, 0) == UNWOUND &&
                stops == 3U && stop_event == VM_LIFELINE_GUEST_OFF);
}

/* CPU_SUSPEND looks again once blocked (as a trapped WFI does): an
 * interrupt listed or waiting before that is woken for by nobody. Each
 * place on its own, then none. */
static void suspend_recheck(void)
{
    struct vcpu *v = &vm[1].vcpu[0];

    for (u32 k = 0; k < 4U; k++) {
        u32 b = blocks, y = yields;

        v->state = VCPU_RUNNING;
        lr_pending = k == 0U;
        spi_pending = k == 1U;
        v->arch.sgi_pending = k == 2U ? 1U << 3 : 0U;
        TEST_ASSERT(call(1, 0, PSCI_CPU_SUSPEND_64, 0, 0, 0) == UNWOUND &&
                    suspend_x0 == PSCI_RET_SUCCESS && blocks == b + 1U);
        if (k == 0U)
            TEST_ASSERT(v->state == VCPU_RUNNABLE && yields == y + 1U && "listed: suspended for good");
        else if (k == 1U)
            TEST_ASSERT(v->state == VCPU_RUNNABLE && yields == y + 1U && "SPI waiting: suspended for good");
        else if (k == 2U)
            TEST_ASSERT(v->state == VCPU_RUNNABLE && yields == y + 1U && "SGI waiting: suspended for good");
        else
            TEST_ASSERT(v->state == VCPU_BLOCKED && yields == y && "nothing waiting: it sleeps");
    }
    lr_pending = spi_pending = false;
}

static const u32 fns[] = {
    PSCI_VERSION, PSCI_CPU_OFF, PSCI_CPU_SUSPEND_32, PSCI_CPU_SUSPEND_64,
    PSCI_CPU_ON_32, PSCI_CPU_ON_64, PSCI_AFFINITY_INFO_32, PSCI_AFFINITY_INFO_64,
    PSCI_MIGRATE_INFO_TYPE, PSCI_SYSTEM_OFF, PSCI_SYSTEM_RESET,
    PSCI_SYSTEM_RESET2_32, PSCI_SYSTEM_RESET2_64, PSCI_FEATURES, TRNG_VERSION,
};

/* What CPU_ON and AFFINITY_INFO must answer for a valid target in state s. */
static u64 cpu_on_answer(u32 s)
{
    return s == VCPU_OFF ? PSCI_RET_SUCCESS
         : s == VCPU_ON_PENDING ? PSCI_RET_ON_PENDING : PSCI_RET_ALREADY_ON;
}

static u64 affinity_answer(u32 s)
{
    return s == VCPU_OFF ? PSCI_AFF_LEVEL_OFF
         : s == VCPU_ON_PENDING ? PSCI_AFF_LEVEL_ON_PENDING : PSCI_AFF_LEVEL_ON;
}

/* Random calls: whatever the arguments, a target is queued only on its
 * OFF -> ON_PENDING step, never for another VM, CPU_ON and AFFINITY_INFO
 * answer what the target's state says, and nothing out of range reaches
 * a stub (ASan/UBSan watch the arrays). */
static void fuzz(void)
{
    u32 ons = 0, pend = 0, answers = 0;

    reset();
    for (u32 n = 0; n < 200000U; n++) {
        u64 r = rnd();
        u32 i = (u32)(r & 1U), j = (u32)((r >> 1) & 1U);
        u64 fn = (r & 0x700U) ? fns[(r >> 12) % (sizeof(fns) / sizeof(fns[0]))]
                              : (u32)rnd();
        u64 a1 = (r & 0x800U) ? rnd() : (rnd() & 0x101U);
        u64 a2 = (rnd() & 1U) ? rnd() : 0ULL;
        u32 before[NR_VMS][VCPUS_PER_VM];
        u32 q[NR_VMS][VCPUS_PER_VM];

        for (u32 a = 0; a < (u32)NR_VMS; a++)
            for (u32 b = 0; b < (u32)VCPUS_PER_VM; b++) {
                if ((rnd() & 1U) == 0U)
                    vm[a].vcpu[b].state = (enum vcpu_state)(rnd() % (VCPU_BLOCKED_IO + 1U));
                before[a][b] = vm[a].vcpu[b].state;
            }
        vm[i].vcpu[j].state = VCPU_RUNNING;   /* the caller runs */
        before[i][j] = VCPU_RUNNING;
        memcpy(q, enq, sizeof(q));

        u64 x0 = call(i, j, fn, a1, a2, rnd());
        u32 base = (u32)fn & ~SMCCC_SMC64;
        u64 t1 = ((u32)fn & SMCCC_SMC64) ? a1 : (u32)a1;
        u64 t2 = ((u32)fn & SMCCC_SMC64) ? a2 : (u32)a2;
        bool valid = t1 < (u64)VCPUS_PER_VM;   /* Aff0 only, in range */

        if ((u32)fn == PSCI_CPU_ON_32 || (u32)fn == PSCI_CPU_ON_64) {
            if (x0 != (valid ? cpu_on_answer(before[i][t1]) : PSCI_RET_INVALID_PARAMETERS))
                bad++;
            answers++;
        } else if ((u32)fn == PSCI_AFFINITY_INFO_32 || (u32)fn == PSCI_AFFINITY_INFO_64) {
            if (x0 != (valid && (u32)t2 == 0U ? affinity_answer(before[i][t1])
                                              : PSCI_RET_INVALID_PARAMETERS))
                bad++;
            answers++;
        }

        for (u32 a = 0; a < (u32)NR_VMS; a++)
            for (u32 b = 0; b < (u32)VCPUS_PER_VM; b++) {
                u32 added = enq[a][b] - q[a][b];
                bool on = before[a][b] == VCPU_OFF && vm[a].vcpu[b].state == VCPU_ON_PENDING;

                if (added > 1U || (added == 1U) != on || (on && a != i))
                    bad++;
                ons += on ? 1U : 0U;
            }
        if (base == (PSCI_CPU_ON_32 & ~SMCCC_SMC64) && x0 == PSCI_RET_ON_PENDING)
            pend++;
    }
    TEST_ASSERT(bad == 0U);
    TEST_ASSERT(ons > 200U && pend > 100U && answers > 20000U);
    printf("vpsci fuzz: %u CPU_ONs, %u ON_PENDING answers, %u answers checked\n",
           ons, pend, answers);
}

/* A VM with fewer vCPUs than slots: the guest has no CPU at the others,
 * so they are no PSCI target (slot 1 stays OFF, nothing queued). */
static void one_vcpu(void)
{
    static const struct vm_config one = { .vcpu_pcpu = { 2, 3 }, .nr_vcpus = 1 };

    reset();
    vm[1].config = &one;
    vm[1].vcpu[0].state = VCPU_RUNNING;
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 0, 0, 0) == PSCI_AFF_LEVEL_ON);
    TEST_ASSERT(call(1, 0, PSCI_AFFINITY_INFO_64, 1, 0, 0) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(call(1, 0, PSCI_CPU_ON_64, 1, 0x40080000ULL, 0) == PSCI_RET_INVALID_PARAMETERS);
    TEST_ASSERT(vm[1].vcpu[1].state == VCPU_OFF && enq[1][1] == 0U && kicks == 0U);
}

int main(void)
{
    one_vcpu();
    directed();
    suspend_recheck();
    TEST_ASSERT(bad == 0U);
    fuzz();
    printf("vpsci_test: %d run, %d failed\n", tests_run, tests_failed);
    return tests_failed != 0;
}
