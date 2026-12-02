/* SPDX-License-Identifier: BSD-3-Clause */
/* The real generic loop, with x86's existing host-safe layout/lock hooks. */
#include <setjmp.h>
#include <sched.h>
#include <hv_timer.h>
#include <cpu.h>
#include <vm_config.h>
#include "host_test.h"

int tests_run;
int tests_failed;
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
static const struct vm_config config = { .vcpu_pcpu = {0, 0} };
static struct vcpu *resident;
static jmp_buf finished;
static int run_count;
static int resume_a_count;
/* RUN_YIELD: A gives up the pCPU from inside its own run (WFI trap path).
 * RUN_PREEMPT: the quantum tick unwinds A via hv_restore, so run() simply
 * returns with A still RUNNING and the loop must do the rest. */
static bool preempt_mode;
static int tick_arm_count;
/* H-179: the io-wait abort path leaves the vCPU BLOCKED_IO and unwinds with
 * no save; the switch-away below must put it (hardware is still its own). */
static bool io_block_mode;
static int put_blocked_io;

void cpu_arch_irq_enable(void) {}
void cpu_arch_irq_disable(void) {}
static int kick_count;
void cpu_arch_kick(u32 cpu) { (void)cpu; kick_count++; }
/* The quantum is an hv_timer: with it the only timer, every re-arm
 * programs (HV-050), so programming counts the re-arms. */
static u64 stub_now;
u64 cpu_arch_now(void) { return stub_now; }
u64 cpu_arch_timer_freq(void) { return 1000; }
void cpu_arch_timer_program(u64 dl) { (void)dl; tick_arm_count++; }
void cpu_arch_idle(void)
{
    TEST_ASSERT(0);  /* A must not be stranded. */
    longjmp(finished, 1);
}

void vcpu_arch_put(struct vcpu *v)
{
    enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);
    TEST_ASSERT(v == resident);  /* Never save B's hardware into A. */
    /* Real switch-away leaves a RUNNABLE vCPU, or a BLOCKED_IO one whose
     * block site deliberately did not save (H-179). BLOCKED is already
     * saved by vcpu_arch_block; OFF is not ours to park on the hardware. */
    TEST_ASSERT(st == VCPU_RUNNABLE || st == VCPU_BLOCKED_IO);
    if (st == VCPU_BLOCKED_IO)
        put_blocked_io++;
}

static void switch_in(struct vcpu *v)
{
    resident = v;
    if (v == &vm[1].vcpu[0]) {
        /* Deterministic remote SYSTEM_OFF after hardware load but before
         * sched_loop's LOAD event. This must invalidate the old prev. */
        TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_OFF) == 0);
    } else {
        resume_a_count++;
    }
}

void vcpu_arch_load(struct vcpu *v) { switch_in(v); }
void vcpu_arch_resume(struct vcpu *v) { switch_in(v); }

void vcpu_arch_run(struct vcpu *v)
{
    TEST_ASSERT(v == resident);
    if (io_block_mode) {
        if (v == &vm[0].vcpu[1])
            longjmp(finished, 1);   /* B got the hardware after A's put */
        TEST_ASSERT(v == &vm[0].vcpu[0]);
        TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_BLOCK_IO) == 0);
        return;   /* the abort path: BLOCKED_IO, unwind, no save here */
    }
    TEST_ASSERT(v == &vm[0].vcpu[0]);
    if (++run_count == 2)
        longjmp(finished, 1);
    TEST_ASSERT(tick_arm_count == run_count);   /* a fresh quantum per entry */
    if (preempt_mode) {
        /* The tick handler: flag request + unwind, no state change here. */
        sched_preempt_request();
        return;
    }
    TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_YIELD) == 0);
    sched_yield_cur();  /* B was already queued, A follows it. */
}

/* Slice D: a preemption request must cost the running vCPU its turn — the
 * loop converts it RUNNING->RUNNABLE, queues it, and B runs before A is
 * picked again. A returning to run() at all (run_count reaches 2 without
 * the idle assert firing) is the no-starvation half. */
static void preempt_case(void)
{
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &config };
        vm[i].vcpu[0].owner = &vm[i];
        vm[i].vcpu[0].state = VCPU_RUNNABLE;
        vm[i].vcpu[0].launched = true;
    }
    resident = NULL;
    run_count = resume_a_count = tick_arm_count = 0;
    percpu[0].cur_vcpu = NULL;
    preempt_mode = true;
    sched_init();
    if (!setjmp(finished))
        sched_loop(0);
    TEST_ASSERT(run_count == 2);
    /* Two resume paths for A means a switch-away (to B) happened between the
     * request and A's re-pick: the fast path would have re-entered A
     * directly, leaving this at 1. */
    TEST_ASSERT(resume_a_count == 2);
}

/* Pause (F2) and resume (F3) as the scheduler sees them. A is the resident,
 * B a second vCPU on the same pCPU: once B's VM is paused its pick is dropped
 * (RUNNABLE, out of the queue, never on the hardware), and only resume puts
 * it back -- the BLOCKED half must stay blocked, since its own event owns
 * its wake. */
static void pause_case(void)
{
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &config };
        vm[i].vcpu[0].owner = &vm[i];
        vm[i].vcpu[0].state = VCPU_RUNNABLE;
        vm[i].vcpu[0].launched = true;
    }
    resident = NULL;
    run_count = resume_a_count = tick_arm_count = kick_count = 0;
    percpu[0].cur_vcpu = NULL;
    preempt_mode = false;
    sched_init();
    TEST_ASSERT(sched_vm_pause(&vm[1]) == 0);
    TEST_ASSERT(vm_is_paused(&vm[1]));
    TEST_ASSERT(sched_vm_pause(&vm[1]) != 0);   /* already paused → the EBUSY source */

    if (!setjmp(finished))
        sched_loop(0);

    /* A ran twice (its yield, then the re-pick after B was dropped); B never
     * reached the hardware and is still RUNNABLE. A sign of the pick having
     * handed B over: resume_a_count would be 2 (the switch-away to B) and B
     * would be OFF (the harness models B's entry as a remote SYSTEM_OFF). */
    TEST_ASSERT(run_count == 2);
    TEST_ASSERT(resume_a_count == 1);
    TEST_ASSERT(resident == &vm[0].vcpu[0]);
    TEST_ASSERT(__atomic_load_n(&vm[1].vcpu[0].state, __ATOMIC_ACQUIRE)
                == VCPU_RUNNABLE);
    TEST_ASSERT(sched_pick(0) == NULL);   /* dropped, not re-queued */

    /* Resume re-queues the RUNNABLE vCPU. */
    TEST_ASSERT(sched_vm_resume(&vm[1]) == 0);
    TEST_ASSERT(!vm_is_paused(&vm[1]));
    TEST_ASSERT(sched_pick(0) == &vm[1].vcpu[0]);

    /* BLOCKED is not a resume's business: it waits for its own event. */
    TEST_ASSERT(sched_vm_pause(&vm[1]) == 0);
    __atomic_store_n(&vm[1].vcpu[0].state, VCPU_BLOCKED, __ATOMIC_RELEASE);
    TEST_ASSERT(sched_vm_resume(&vm[1]) == 0);
    TEST_ASSERT(__atomic_load_n(&vm[1].vcpu[0].state, __ATOMIC_ACQUIRE)
                == VCPU_BLOCKED);
    TEST_ASSERT(sched_pick(0) == NULL);

    /* Pause forces the resident out through a kick: nothing else tells that
     * pCPU to look at the flag. */
    __atomic_store_n(&vm[0].vcpu[0].state, VCPU_RUNNING, __ATOMIC_RELEASE);
    kick_count = 0;
    TEST_ASSERT(sched_vm_pause(&vm[0]) == 0);
    TEST_ASSERT(kick_count == 1);

    /* A CPU_ON that raced the pause leaves ON_PENDING, which pick also drops:
     * resume must put it back or the secondary never starts. */
    TEST_ASSERT(sched_vm_pause(&vm[1]) == 0);
    __atomic_store_n(&vm[1].vcpu[0].state, VCPU_ON_PENDING, __ATOMIC_RELEASE);
    TEST_ASSERT(sched_vm_resume(&vm[1]) == 0);
    TEST_ASSERT(sched_pick(0) == &vm[1].vcpu[0]);
}

/* ADR-0037 run-time start: the boot vCPU is authored RUNNABLE, queued on
 * its pCPU, and that pCPU kicked -- it may be idling on an empty queue. A
 * refused start (not CREATED) queues and kicks nothing. */
static void start_case(void)
{
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &config };
        vm[i].vcpu[0].owner = &vm[i];
    }
    sched_init();
    kick_count = 0;
    TEST_ASSERT(sched_vm_start(&vm[1]) == VM_LC_EINVAL);    /* EMPTY */
    TEST_ASSERT(kick_count == 0 && sched_pick(0) == NULL);
    vm[1].lc = VM_LC_CREATED;
    TEST_ASSERT(sched_vm_start(&vm[1]) == 0);
    TEST_ASSERT(vm[1].lc == VM_LC_STARTED && kick_count == 1);
    TEST_ASSERT(vm[1].vcpu[0].state == VCPU_RUNNABLE);
    TEST_ASSERT(sched_pick(0) == &vm[1].vcpu[0]);
}

/* H-179: a BLOCKED_IO vCPU is saved by the scheduler's switch-away, not by
 * the block site. If it were put there, a pCPU that idles and re-enters it
 * through the self-re-pick branch would skip resume and run the guest with
 * CNTV masked forever. */
static void block_io_case(void)
{
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &config };
        for (u32 j = 0; j < VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
            vm[i].vcpu[j].state = VCPU_RUNNABLE;
            vm[i].vcpu[j].launched = true;
        }
    }
    resident = NULL;
    run_count = resume_a_count = tick_arm_count = kick_count = 0;
    put_blocked_io = 0;
    percpu[0].cur_vcpu = NULL;
    io_block_mode = true;
    sched_init();
    sched_enqueue(&vm[0].vcpu[1]);      /* B waits while A runs */

    if (!setjmp(finished))
        sched_loop(0);

    TEST_ASSERT(put_blocked_io == 1);   /* saved exactly once, on the switch */
    TEST_ASSERT(resident == &vm[0].vcpu[1]);
    TEST_ASSERT(__atomic_load_n(&vm[0].vcpu[0].state, __ATOMIC_ACQUIRE)
                == VCPU_BLOCKED_IO);    /* the put did not invent a wake */
    io_block_mode = false;
}

/* HV-023b: an IO wait is released only by sched_wake_io. */
static void wake_io_case(void)
{
    for (u32 i = 0; i < NR_VMS; i++)
        vm[i] = (struct vm){ .id = i, .config = &config };
    vm[1].vcpu[0].owner = &vm[1];
    vm[1].vcpu[0].vcpu_idx = 0;
    vm[1].vcpu[0].state = VCPU_BLOCKED_IO;
    percpu[0].cur_vcpu = NULL;
    sched_init();
    kick_count = 0;

    sched_wake(&vm[1].vcpu[0]);          /* ordinary IRQ wake: no effect */
    TEST_ASSERT(__atomic_load_n(&vm[1].vcpu[0].state, __ATOMIC_ACQUIRE)
                == VCPU_BLOCKED_IO);

    sched_wake_io(&vm[1].vcpu[0]);       /* completion: RUNNABLE + queued */
    TEST_ASSERT(__atomic_load_n(&vm[1].vcpu[0].state, __ATOMIC_ACQUIRE)
                == VCPU_RUNNABLE);
    TEST_ASSERT(kick_count == 1);
    TEST_ASSERT(sched_pick(0) == &vm[1].vcpu[0]);

    /* Resume must not forge the completion event. */
    vm[1].vcpu[0].state = VCPU_BLOCKED_IO;
    TEST_ASSERT(sched_vm_pause(&vm[1]) == 0);
    TEST_ASSERT(sched_vm_resume(&vm[1]) == 0);
    TEST_ASSERT(__atomic_load_n(&vm[1].vcpu[0].state, __ATOMIC_ACQUIRE)
                == VCPU_BLOCKED_IO);
    TEST_ASSERT(sched_pick(0) == NULL);
}

/* The quantum: an expiry past the slice's deadline flags it once, for
 * this pCPU; sched_slice_take clears it. */
static void slice_case(void)
{
    TEST_ASSERT(!sched_slice_take());
    stub_now = 1000;                      /* every slice armed at 0 + 10 is due */
    hv_timer_expire(0);
    TEST_ASSERT(sched_slice_take());
    TEST_ASSERT(!sched_slice_take());
    stub_now = 0;
}

int main(void)
{
    for (volatile int launched = 0; launched <= 1; launched++) {
        for (u32 i = 0; i < NR_VMS; i++) {
            vm[i] = (struct vm){ .id = i, .config = &config };
            vm[i].vcpu[0].owner = &vm[i];
            vm[i].vcpu[0].state = VCPU_RUNNABLE;
            vm[i].vcpu[0].launched = (i == 0) || launched;
        }
        resident = NULL;
        run_count = resume_a_count = tick_arm_count = 0;
        percpu[0].cur_vcpu = NULL;
        sched_init();
        if (!setjmp(finished))
            sched_loop(0);
        TEST_ASSERT(run_count == 2);
        TEST_ASSERT(resume_a_count == 2);
        TEST_ASSERT(vm[1].vcpu[0].state == VCPU_OFF);
    }
    preempt_case();
    pause_case();
    block_io_case();
    wake_io_case();
    start_case();
    slice_case();
    printf("scheduler %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* XL-004: these binaries drive the scheduler/pause paths, not the INTID
 * table; the board config's initial claims are irrelevant here. */
void board_irq_owners_init(void)
{
}
