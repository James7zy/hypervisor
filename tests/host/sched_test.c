/* SPDX-License-Identifier: BSD-3-Clause */
/* The real generic loop, with x86's existing host-safe layout/lock hooks. */
#include <setjmp.h>
#include <stdarg.h>
#include <string.h>
#include <sched.h>
#include <hv_timer.h>
#include <cpu.h>
#include <vm_config.h>
#include "fake_arch.h"
#include "host_test.h"

int tests_run;
int tests_failed;
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
static const struct vm_config config = { .vcpu_pcpu = {0, 0}, .nr_vcpus = 2 };
static jmp_buf finished;
static int run_count;
static int resume_a_count;
/* RUN_YIELD: A gives up the pCPU from inside its own run (WFI trap path).
 * RUN_PREEMPT: the quantum tick unwinds A via hv_restore, so run() simply
 * returns with A still RUNNING and the loop must do the rest. */
static bool preempt_mode;
/* the io-wait abort path leaves the vCPU BLOCKED_IO and unwinds with
 * no save; the switch-away below must put it (hardware is still its own). */
static bool io_block_mode;
static int put_blocked_io;
/* VM1 reboots under the loop; no put may save the old hardware. */
static bool restart_mode;
/* a real-time vCPU yields and is picked again, alone. */
static bool rt_mode;
/* A's VM is rebuilt pinned to pCPU1 while this pCPU still holds it. */
static bool moved_mode;
static struct vm_config moved;
/* A is stopped from another pCPU while its guest runs here: S_STOP; with
 * its VM paused too; with it pinned to pCPU1 since. */
static enum { S_NONE, S_STOP, S_PAUSED, S_ELSEWHERE } stop_mode;

/* the loop polls vm_restart; restart_case reboots VM1 through
 * these lifecycle hooks. */
static int n_arch_create, n_arch_destroy;
int vm_arch_create(struct vm *m) { (void)m; n_arch_create++; return 0; }
int vm_arch_destroy(struct vm *m) { (void)m; n_arch_destroy++; return 0; }
void iommu_vm_release(struct vm *m) { (void)m; }
bool iommu_vm_owns(const struct vm *m) { (void)m; return false; }
void iommu_vm_ram_ro(const struct vm *m) { (void)m; }
void iommu_vm_map(struct vm *m, u64 gpa, u64 len) { (void)m; (void)gpa; (void)len; }
void iommu_vm_unmap(struct vm *m, u64 gpa, u64 len) { (void)m; (void)gpa; (void)len; }
void ptdev_release_vm(struct vm *m) { (void)m; }
void vcpu_arch_destroy(struct vcpu *v) { (void)v; }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *c) { (void)v; (void)c; }
void vuart_reset(struct vm *m) { (void)m; }
void vwdt_reset(struct vm *m) { (void)m; }
int virq_release(struct vm *m, u32 virq, u8 src) { (void)m; (void)virq; (void)src; return -1; }
void virq_throttle_reset(struct vm *m) { (void)m; }
/* The reset's lifeline notifies the Service VM (none here). */
int virq_pulse(struct vm *m, u32 virq, u8 src) { (void)m; (void)virq; (void)src; return 0; }
/* what printk wrote since the last reset, for sched_dump's rows */
static char out[1024];
static size_t out_len;
int printk(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(out + out_len, sizeof(out) - out_len, fmt, ap);
    va_end(ap);
    if (n > 0)
        out_len = out_len + (size_t)n < sizeof(out) ? out_len + (size_t)n : sizeof(out) - 1U;
    return n;
}
/* the hooks are the shared fake (fake_arch.c), which logs each
 * call and asserts the contract; these are this test's scenarios on top.
 * The quantum is an hv_timer: with it the only timer, every re-arm
 * programs, so the log's timer programs count the re-arms. */
#define kick_count ((int)fake_count(F_KICK, NULL))
#define tick_arm_count ((int)fake_count(F_TIMER_PROGRAM, NULL))
static bool idle_expected;
static void idle(void)
{
    TEST_ASSERT(idle_expected);  /* A must not be stranded. */
    longjmp(finished, 1);
}

/* The fake already checked: only the resident, only RUNNABLE/BLOCKED_IO. */
static void put(struct vcpu *v)
{
    enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);
    TEST_ASSERT(!restart_mode);  /* the rebooted vCPU0 holds nothing yet */
    if (st == VCPU_BLOCKED_IO)
        put_blocked_io++;
}

static void switch_in(struct vcpu *v)
{
    if (restart_mode && v == &vm[1].vcpu[0]) {
        /* VM1 resets itself from this pCPU, and A becomes runnable. */
        vm_guest_stop(&vm[1], VM_LIFELINE_GUEST_RESET);
        vm[0].vcpu[0].state = VCPU_RUNNABLE;
        sched_enqueue(&vm[0].vcpu[0]);
    } else if (restart_mode) {
        TEST_ASSERT(v == &vm[0].vcpu[0]);
    } else if (v == &vm[1].vcpu[0]) {
        /* Deterministic remote SYSTEM_OFF after hardware load but before
         * sched_loop's LOAD event. This must invalidate the old prev. */
        TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_OFF) == 0);
    } else {
        resume_a_count++;
    }
}

static void run(struct vcpu *v)
{
    if (stop_mode != S_NONE) {
        if (++run_count == 1) {
            v->leaving = 1U;                /* the stop's first store */
            return;                         /* an unwind before its OFF */
        }
        TEST_ASSERT(v->leaving == 1U || !"leaving cleared while the vCPU is RUNNING");
        v->state = VCPU_OFF;
        if (stop_mode == S_PAUSED)
            TEST_ASSERT(vm_pause(v->owner) == 0);
        if (stop_mode == S_ELSEWHERE)
            moved.vcpu_pcpu[0] = 1;
        return;
    }
    if (moved_mode) {
        if (v != &vm[0].vcpu[0])
            longjmp(finished, 1);           /* B, the only one queued here */
        moved.vcpu_pcpu[0] = 1;             /* A now runs on pCPU1 */
        vm[0].vcpu[1].state = VCPU_RUNNABLE;    /* B: its sibling, still here */
        sched_enqueue(&vm[0].vcpu[1]);
        sched_preempt_request();            /* a tick unwinds A's old self here */
        return;
    }
    if (rt_mode) {
        if (++run_count == 2)
            longjmp(finished, 1);
        TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_YIELD) == 0);
        sched_yield_cur();
        return;
    }
    if (restart_mode) {
        /* VM_SCRUB_CHUNK is 8 and each step costs 1 of the budget's 2
         * ticks: VM1's 64 bytes come back in four loop passes, and A
         * runs (until a tick) between them. */
        TEST_ASSERT(v == &vm[0].vcpu[0]);
        if (vm[1].scrub_left == 0 || ++run_count > 8)
            longjmp(finished, 1);           /* done, or stuck: fails below */
        sched_preempt_request();
        return;
    }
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
    fake_reset();
    run_count = resume_a_count = 0;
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
    fake_reset();
    run_count = resume_a_count = 0;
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
    TEST_ASSERT(fake_resident == &vm[0].vcpu[0]);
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
    fake_clear_log();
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
    fake_clear_log();
    TEST_ASSERT(sched_vm_start(&vm[1]) == VM_LC_EINVAL);    /* EMPTY */
    TEST_ASSERT(kick_count == 0 && sched_pick(0) == NULL);
    vm[1].lc = VM_LC_CREATED;
    TEST_ASSERT(sched_vm_start(&vm[1]) == 0);
    TEST_ASSERT(vm[1].lc == VM_LC_STARTED && kick_count == 1);
    TEST_ASSERT(vm[1].vcpu[0].state == VCPU_RUNNABLE);
    TEST_ASSERT(sched_pick(0) == &vm[1].vcpu[0]);
    /* a restart waiting on other pCPUs' confirmations keeps the
     * boot vCPU's pCPU polling instead of asleep. */
    TEST_ASSERT(sched_idle_may_sleep(0));
    vm[1].restart = 1;
    TEST_ASSERT(!sched_idle_may_sleep(0));
    vm[1].restart = 0;
}

/* VM1 (vCPU0 on this pCPU, with a kept boot image) resets itself
 * while it is this pCPU's prev. The loop confirms the pause, reboots it
 * (window restored, the rest zeroed), queues its vCPU0 and forgets prev:
 * switching to A next must not put the old hardware into the new vCPU0. */
static void restart_case(void)
{
    static u8 ram[64], image[16];
    static struct vm_config rcfg;
    static struct vm_config elsewhere;

    rcfg = config;
    rcfg.ram_pa = (uintptr_t)ram;
    rcfg.mem_size = sizeof(ram);
    rcfg.boot_off = 8;
    rcfg.boot_len = sizeof(image);
    rcfg.boot_copy_pa = (uintptr_t)image;
    for (u32 i = 0; i < sizeof(image); i++)
        image[i] = 0xB0;
    for (u32 i = 0; i < sizeof(ram); i++)
        ram[i] = 0x5A;
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = i == 1 ? &rcfg : &config,
                             .lc = VM_LC_STARTED };
        for (u32 j = 0; j < VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
        }
    }
    vm[1].vcpu[0].state = VCPU_RUNNABLE;
    vm[1].vcpu[0].launched = true;
    fake_reset();
    percpu[0].cur_vcpu = NULL;
    n_arch_create = n_arch_destroy = 0;
    run_count = 0;
    fake_map_ticks = 1;
    restart_mode = true;
    sched_init();
    if (!setjmp(finished))
        sched_loop(0);
    restart_mode = false;
    fake_map_ticks = 0;
    TEST_ASSERT(run_count == 3);                       /* A ran between chunks */
    TEST_ASSERT(n_arch_destroy == 1 && n_arch_create == 1);
    TEST_ASSERT(vm[1].lc == VM_LC_STARTED && !vm[1].restart && !vm_is_paused(&vm[1]));
    TEST_ASSERT(vm[1].vcpu[0].state == VCPU_RUNNABLE && !vm[1].vcpu[0].launched);
    TEST_ASSERT(sched_pick(0) == &vm[1].vcpu[0]);      /* queued behind A */
    /* nothing queued, but a reboot's RAM still coming back: poll, no WFI */
    vm[1].scrub_left = 1;
    TEST_ASSERT(!vm[1].restart && !sched_idle_may_sleep(0));
    vm[1].scrub_left = 0;
    TEST_ASSERT(sched_idle_may_sleep(0));               /* that was the only reason */
    bool fresh = true;
    for (u32 i = 0; i < sizeof(ram); i++)
        fresh &= ram[i] == (i >= 8 && i < 8 + sizeof(image) ? 0xB0 : 0);
    TEST_ASSERT(fresh);
    /* A VM whose boot vCPU is another pCPU's is not this one's to reboot:
     * this pCPU neither rebuilds it nor stays awake for it. */
    elsewhere = rcfg;
    elsewhere.vcpu_pcpu[0] = elsewhere.vcpu_pcpu[1] = 1;
    vm[1].config = &elsewhere;
    vm[1].vcpu[0].state = VCPU_OFF;
    vm[0].vcpu[0].state = VCPU_OFF;
    TEST_ASSERT(vm_pause(&vm[1]) == 0);
    vm[1].restart = vm[1].pause_state;
    n_arch_destroy = 0;
    sched_init();
    TEST_ASSERT(sched_idle_may_sleep(0));
    idle_expected = true;
    if (!setjmp(finished))
        sched_loop(0);
    idle_expected = false;
    TEST_ASSERT(n_arch_destroy == 0 && vm[1].restart != 0);
    vm[1].restart = 0;
}

/* a BLOCKED_IO vCPU is saved by the scheduler's switch-away, not by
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
    fake_reset();
    run_count = resume_a_count = 0;
    put_blocked_io = 0;
    percpu[0].cur_vcpu = NULL;
    io_block_mode = true;
    sched_init();
    sched_enqueue(&vm[0].vcpu[1]);      /* B waits while A runs */

    if (!setjmp(finished))
        sched_loop(0);

    TEST_ASSERT(put_blocked_io == 1);   /* saved exactly once, on the switch */
    TEST_ASSERT(fake_resident == &vm[0].vcpu[1]);
    TEST_ASSERT(__atomic_load_n(&vm[0].vcpu[0].state, __ATOMIC_ACQUIRE)
                == VCPU_BLOCKED_IO);    /* the put did not invent a wake */
    io_block_mode = false;
}

/* an IO wait is released only by sched_wake_io. */
static void wake_io_case(void)
{
    for (u32 i = 0; i < NR_VMS; i++)
        vm[i] = (struct vm){ .id = i, .config = &config };
    vm[1].vcpu[0].owner = &vm[1];
    vm[1].vcpu[0].vcpu_idx = 0;
    vm[1].vcpu[0].state = VCPU_BLOCKED_IO;
    percpu[0].cur_vcpu = NULL;
    sched_init();
    fake_clear_log();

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

/* a real-time VM's vCPU owns its pCPU and gets no quantum: its
 * entries arm no EL2 timer, where an ordinary vCPU's arm one each (run). */
static void rt_case(void)
{
    static const struct vm_config rt = { .vcpu_pcpu = {0, 0}, .nr_vcpus = 2, .rt = true };

    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &rt };
        vm[i].vcpu[0].owner = &vm[i];
    }
    vm[0].vcpu[0].state = VCPU_RUNNABLE;
    vm[0].vcpu[0].launched = true;
    fake_reset();
    run_count = 0;
    percpu[0].cur_vcpu = NULL;
    rt_mode = true;
    sched_init();
    if (!setjmp(finished))
        sched_loop(0);
    TEST_ASSERT(run_count == 2 && tick_arm_count == 0);
    rt_mode = false;
}

/* a static real-time VM's pCPUs are its own (vm_init halts otherwise) */
static void rt_static_case(void)
{
    struct vm_config c[NR_VMS] = {
        { .vcpu_pcpu = {0, 1}, .nr_vcpus = 2 },
        { .vcpu_pcpu = {2, 3}, .nr_vcpus = 2, .rt = true },
    };

    TEST_ASSERT(!vm_rt_pcpu_shared(c, 0) && !vm_rt_pcpu_shared(c, 1));
    c[1].vcpu_pcpu[1] = 1;                       /* with VM0's vCPU1 */
    TEST_ASSERT(vm_rt_pcpu_shared(c, 1));
    c[1].vcpu_pcpu[1] = 2;                       /* its own two vCPUs */
    TEST_ASSERT(vm_rt_pcpu_shared(c, 1));
    c[1].nr_vcpus = 1;                           /* the unused slot is no one's */
    TEST_ASSERT(!vm_rt_pcpu_shared(c, 1));
    c[1].nr_vcpus = 2;
    c[1].load_order = VM_LOAD_POST_LAUNCHED;     /* vm_set_affinity's */
    TEST_ASSERT(!vm_rt_pcpu_shared(c, 1));
}

/* once A is pinned elsewhere, this pCPU forgets it: A, RUNNING
 * on pCPU1, is neither yielded and queued here, nor saved, nor re-entered;
 * B runs next. */
static void moved_case(void)
{
    moved = config;
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = i == 0 ? &moved : &config };
        vm[i].vcpu[0].owner = &vm[i];
    }
    vm[0].vcpu[1] = (struct vcpu){ .owner = &vm[0], .vcpu_idx = 1 };
    vm[0].vcpu[0].state = VCPU_RUNNABLE;
    vm[0].vcpu[0].launched = true;
    fake_reset();
    percpu[0].cur_vcpu = NULL;
    moved_mode = true;
    sched_init();
    if (!setjmp(finished))
        sched_loop(0);
    moved_mode = false;
    TEST_ASSERT(vm[0].vcpu[0].state == VCPU_RUNNING);
    TEST_ASSERT(fake_count(F_PUT, &vm[0].vcpu[0]) == 0 && fake_count(F_RUN, &vm[0].vcpu[0]) == 1);
    TEST_ASSERT(fake_count(F_RUN, &vm[0].vcpu[1]) == 1 && sched_pick(0) == NULL);
}

/* The run loop finds its vCPU OFF: its guest runs no more, `leaving` goes,
 * and not a pass earlier nor later: VM1's vCPU is picked next. The mark of
 * a vCPU pinned to another pCPU by now is that one's to clear. */
static void leaving_case(void)
{
    for (volatile u32 mode = S_STOP; mode <= S_ELSEWHERE; mode++) {
        moved = config;
        for (u32 i = 0; i < NR_VMS; i++) {
            vm[i] = (struct vm){ .id = i, .config = i == 0 ? &moved : &config };
            vm[i].vcpu[0].owner = &vm[i];
            vm[i].vcpu[0].state = VCPU_RUNNABLE;
            vm[i].vcpu[0].launched = true;
        }
        fake_reset();
        run_count = 0;
        percpu[0].cur_vcpu = NULL;
        stop_mode = mode;
        idle_expected = true;
        sched_init();
        if (!setjmp(finished))
            sched_loop(0);
        idle_expected = false;
        stop_mode = S_NONE;
        TEST_ASSERT(run_count == 2);
        TEST_ASSERT(vm[0].vcpu[0].leaving == (mode == S_ELSEWHERE ? 1U : 0U) ||
                    !"leaving after the loop saw OFF: 0, or kept for the pCPU it is pinned to now");
    }
}

/* The quantum: an expiry past the slice's deadline flags it once, for
 * this pCPU; sched_slice_take clears it. */
static void slice_case(void)
{
    TEST_ASSERT(!sched_slice_take());
    fake_now = 1000;                      /* every slice armed at 0 + 10 is due */
    hv_timer_expire(0);
    TEST_ASSERT(sched_slice_take());
    TEST_ASSERT(!sched_slice_take());
    fake_now = 0;
}

/* only a VM's own vCPUs place it: slot 1 of a 1-vCPU VM names pCPU0 by
 * default and must not count */
static void nr_vcpus_case(void)
{
    static const struct vm_config one = { .vcpu_pcpu = {1, 0}, .nr_vcpus = 1 };

    for (u32 i = 0; i < NR_VMS; i++)
        vm[i] = (struct vm){ .id = i, .config = i == 0 ? &one : &config };
    TEST_ASSERT(vm_has_pcpu(&vm[0], 1) && !vm_has_pcpu(&vm[0], 0));
    TEST_ASSERT(vcpu_for_pcpu(1) == &vm[0].vcpu[0]);
    TEST_ASSERT(vcpu_for_pcpu(0) == &vm[1].vcpu[0]);
}

/* the hv shell's `sched`: a pCPU row with its queue in pick order, then a
 * row per vCPU with its state and whether it waits in that queue */
static void dump_case(void)
{
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &config };
        for (u32 j = 0; j < 2U; j++)
            vm[i].vcpu[j] = (struct vcpu){ .owner = &vm[i], .vcpu_idx = j, .state = VCPU_BLOCKED };
    }
    sched_init();
    vm[0].vcpu[0].state = VCPU_RUNNING;
    percpu[0].cur_vcpu = &vm[0].vcpu[0];
    percpu[0].idle_window = 0U;         /* an earlier case left the loop idle */
    vm[0].vcpu[1].state = VCPU_RUNNABLE;
    vm[1].vcpu[0].state = VCPU_RUNNABLE;
    sched_enqueue(&vm[0].vcpu[1]);
    sched_enqueue(&vm[1].vcpu[0]);
    out_len = 0;
    out[0] = '\0';
    sched_dump();
    TEST_ASSERT(strncmp(out, "pCPU 0 cur 0.0 idle 0 queue 0.1 1.0 slice ", 42) == 0);
    TEST_ASSERT(strstr(out, "\nvCPU 0.0 pCPU 0 RUNNING queued 0") != NULL);
    TEST_ASSERT(strstr(out, "\nvCPU 0.1 pCPU 0 RUNNABLE queued 1") != NULL);
    TEST_ASSERT(strstr(out, "\nvCPU 1.0 pCPU 0 RUNNABLE queued 1") != NULL);
    TEST_ASSERT(strstr(out, "\nvCPU 1.1 pCPU 0 BLOCKED queued 0 pending -1\n") != NULL);
    TEST_ASSERT(out[out_len - 1U] == '\n');

    /* past the quantum an earlier case armed, not yet expired: late */
    fake_now = 1000;
    out_len = 0;
    sched_dump();
    TEST_ASSERT(strstr(out, " slice late ") != NULL);
    TEST_ASSERT(strstr(out, " due 0 preempt 0 next late ") != NULL);
    /* expired: no quantum, no timer, and the flag says it fired */
    hv_timer_expire(0);
    out_len = 0;
    sched_dump();
    TEST_ASSERT(strstr(out, " slice - due 1 preempt 0 next -\n") != NULL);
    (void)sched_slice_take();
    fake_now = 0;
    /* fields past the row's end are cut, never written past it (ASan) */
    for (u32 i = 0; i < 64U; i++)
        sched_dump_field("overflow", 1);
}

int main(void)
{
    nr_vcpus_case();
    fake_ops = (struct fake_arch_ops){ .load = switch_in, .put = put,
                                       .run = run, .idle = idle };
    for (volatile int launched = 0; launched <= 1; launched++) {
        for (u32 i = 0; i < NR_VMS; i++) {
            vm[i] = (struct vm){ .id = i, .config = &config };
            vm[i].vcpu[0].owner = &vm[i];
            vm[i].vcpu[0].state = VCPU_RUNNABLE;
            vm[i].vcpu[0].launched = (i == 0) || launched;
        }
        fake_reset();
        run_count = resume_a_count = 0;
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
    rt_case();
    rt_static_case();
    moved_case();
    leaving_case();
    restart_case();
    dump_case();
    printf("scheduler %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}

/* these binaries drive the scheduler/pause paths, not the INTID
 * table; the board config's initial claims are irrelevant here. */
void board_irq_owners_init(void)
{
}
