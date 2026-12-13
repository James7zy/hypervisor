/* SPDX-License-Identifier: BSD-3-Clause */
#include <sched.h>
#include <cpu.h>            /* cpu_arch_idle, cpu_arch_now, cpu_arch_timer_freq */
#include <hv_timer.h>
#include <vm_config.h>   /* vcpu_pcpu[] affinity */
#include <sched_q.h>
#include <percpu.h>
#include <spinlock.h>
#include <printk.h>
#include <trace.h>

/* One queue + one lock per pCPU. Static sizing: NR_CPUS queues of
 * SCHED_Q_MAX entries each — trivial next to struct vm. */
static struct sched_q  queues[NR_CPUS];
static struct spinlock q_lock[NR_CPUS];

/* Per-pCPU preemption request (slice D). Written from the timer's IRQ
 * context on this pCPU, consumed at the top of sched_loop. */
static u32 preempt_req[NR_CPUS];

void sched_preempt_request(void)
{
    __atomic_store_n(&preempt_req[current_vcpu_id()], 1u, __ATOMIC_RELEASE);
}

bool sched_preempt_take(void)
{
    return __atomic_exchange_n(&preempt_req[current_vcpu_id()], 0u,
                               __ATOMIC_ACQ_REL) != 0u;
}

/* Per-pCPU quantum (ADR-0041 rule 5): an hv_timer whose callback only
 * flags it; the timer interrupt consumes the flag (sched_slice_take). */
static bool slice_due[NR_CPUS];
static void slice_fire(struct hv_timer *t);
/* Initialized statically, not in sched_init: re-initializing a queued
 * timer would corrupt its queue (host tests re-run sched_init). */
static struct hv_timer slice[NR_CPUS] = {
    [0 ... NR_CPUS - 1] = { .fn = slice_fire, .pcpu = HV_TIMER_IDLE },
};

static void slice_fire(struct hv_timer *t)
{
    slice_due[t - slice] = true;
}

bool sched_slice_take(void)
{
    u32 me = current_vcpu_id();
    bool due = slice_due[me];

    slice_due[me] = false;
    return due;
}

/* Re-arming also takes back a quantum still queued (a vCPU that yielded
 * before it ran out). */
static void slice_arm(u32 me)
{
    u64 freq = cpu_arch_timer_freq();

    if (freq == 0)
        return;   /* no readable timebase: run unpreempted */
    /* freq <= a few GHz: freq * 10 cannot overflow. */
    hv_timer_add(&slice[me], me, cpu_arch_now() + freq * SCHED_QUANTUM_MS / 1000u);
}

void sched_init(void)
{
    for (u32 p = 0; p < (u32)NR_CPUS; p++) {
        sched_q_init(&queues[p]);
        q_lock[p] = (struct spinlock)SPINLOCK_INIT;
    }
    /* Fill from the config: every RUNNABLE boot vCPU starts queued on its
     * affinity pCPU (vm_init authors vcpu[0] RUNNABLE; vcpu[1+] wait for
     * guest CPU_OFF... CPU_ON and enqueue from vpsci). */
    for (u32 vmi = 0; vmi < (u32)NR_VMS; vmi++) {
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
            struct vcpu *v = &vm[vmi].vcpu[i];
            if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) == VCPU_RUNNABLE)
                (void)sched_q_enqueue(&queues[vm[vmi].config->vcpu_pcpu[i]], v);
        }
    }
}

struct vcpu *sched_pick(u32 pcpu)
{
    spin_lock(&q_lock[pcpu]);
    struct vcpu *v = sched_q_dequeue(&queues[pcpu]);
    spin_unlock(&q_lock[pcpu]);
    return v;
}

void sched_yield_cur(void)
{
    /* Queue derived from the CURRENT pCPU while sched_enqueue derives it
     * from the vCPU's affinity — equal under the B1 invariant that
     * cur_vcpu is always this pCPU's affined vCPU (static affinity, no
     * migration). B2 re-audits if that ever loosens. */
    struct vcpu *v = current_vcpu();
    u32 pcpu = current_vcpu_id();

    spin_lock(&q_lock[pcpu]);
    (void)sched_q_enqueue(&queues[pcpu], v);   /* idempotent */
    spin_unlock(&q_lock[pcpu]);
}

void sched_enqueue(struct vcpu *v)
{
    u32 pcpu = v->owner->config->vcpu_pcpu[v->vcpu_idx];

    spin_lock(&q_lock[pcpu]);
    (void)sched_q_enqueue(&queues[pcpu], v);   /* idempotent */
    spin_unlock(&q_lock[pcpu]);
}

int sched_vm_pause(struct vm *v)
{
    int r = vm_pause(v);

    if (r != 0)
        return r;
    for (u32 p = 0; p < NR_CPUS; p++)
        if (vm_has_pcpu(v, p))
            cpu_arch_kick(p);
    return 0;
}

/* Run-time start (ADR-0037): at boot sched_init queues the authored boot
 * vCPU; later its pCPU may be idle, so queue it and kick. */
int sched_vm_start(struct vm *v)
{
    int r = vm_start(v);

    if (r != 0)
        return r;
    sched_enqueue(&v->vcpu[0]);
    cpu_arch_kick(v->config->vcpu_pcpu[0]);
    return 0;
}

int sched_vm_resume(struct vm *v)
{
    int r = vm_resume(v);

    if (r != 0)
        return r;
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        u32 pcpu = v->config->vcpu_pcpu[i];
        enum vcpu_state st = __atomic_load_n(&v->vcpu[i].state, __ATOMIC_ACQUIRE);

        /* ON_PENDING counts too: a CPU_ON that raced the pause is queued, then
         * dropped by pick (same as RUNNABLE) — skipping it here would lose the
         * secondary forever instead of resuming it. BLOCKED is not ours to
         * wake (F3): it waits for its own event and the pause must not forge
         * one. */
        if (st != VCPU_RUNNABLE && st != VCPU_ON_PENDING)
            continue;
        sched_enqueue(&v->vcpu[i]);
        cpu_arch_kick(pcpu);   /* its pCPU may be idling on an empty queue */
    }
    return 0;
}

/* Only the owner loop excludes a resident and publishes its execution ack.
 * Excluding also saves it (ADR-0037): once a paused VM is quiesced, every
 * one of its vCPUs is in memory and no pCPU touches it again, so reset can
 * rewrite it. Returns true when the hardware no longer holds `v` -- the
 * caller then forgets it as prev, so the next entry restores it. */
static bool sched_pause_exclude(struct vcpu *v)
{
    VM_PAUSE_TEST_POINT(PAUSE_BEFORE_EXCLUDE, v->owner);
    if (vcpu_state_step(&v->state, VCPU_EV_YIELD) != 0)
        return false;
    vcpu_arch_put(v);
    sched_enqueue(v); /* unconditional: RESUME may already have scanned RUNNING */
    return true;
}

/* Returns true when it saved prev off the hardware (see sched_pause_exclude). */
static bool sched_pause_safe_point(u32 pcpu, struct vcpu *prev)
{
    bool saved = false;

    for (u32 i = 0; i < NR_VMS; i++) {
        struct vm *m = &vm[i];
        if (!vm_has_pcpu(m, pcpu))
            continue;
        u64 s = __atomic_load_n(&m->pause_state, __ATOMIC_ACQUIRE);
        if (!(s & 1ULL))
            continue;
        if (prev != NULL && prev->owner == m && !saved) {
            enum vcpu_state ps = __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE);

            if (ps == VCPU_RUNNING) {
                saved = sched_pause_exclude(prev);
            } else if (ps == VCPU_RUNNABLE || ps == VCPU_BLOCKED_IO) {
                /* Still on the hardware: left RUNNABLE by the kick's own
                 * preemption (or a tick/yield) before this point, or
                 * BLOCKED_IO, whose block site does not save.
                 * BLOCKED was saved by vcpu_arch_block, and its live timer
                 * is its wake source, so it stays. */
                vcpu_arch_put(prev);
                saved = true;
            }
        }
        VM_PAUSE_TEST_POINT(PAUSE_BEFORE_ACK, m);
        __atomic_store_n(&m->pause_ack[pcpu], s, __ATOMIC_RELEASE);
        VM_PAUSE_TEST_POINT(PAUSE_AFTER_ACK, m);
    }
    return saved;
}

/* the restarts vm_guest_stop asked of this pCPU, the boot vCPU's. */
static bool restart_pending(u32 pcpu)
{
    for (u32 i = 0; i < NR_VMS; i++)
        if ((__atomic_load_n(&vm[i].restart, __ATOMIC_ACQUIRE) ||
             __atomic_load_n(&vm[i].scrub_left, __ATOMIC_ACQUIRE)) &&
            vm[i].config->vcpu_pcpu[0] == pcpu)
            return true;
    return false;
}

/* True when prev was a vCPU of a VM it rebooted: that vCPU is new now, so
 * the hardware holds nothing of it to save. */
static bool restart_poll(u32 pcpu, const struct vcpu *prev)
{
    bool forget = false;

    for (u32 i = 0; i < NR_VMS; i++) {
        struct vm *m = &vm[i];
        int rc;

        if ((!__atomic_load_n(&m->restart, __ATOMIC_ACQUIRE) &&
             !__atomic_load_n(&m->scrub_left, __ATOMIC_ACQUIRE)) ||
            m->config->vcpu_pcpu[0] != pcpu || (rc = vm_restart(m)) == VM_LC_EBUSY)
            continue;
        if (rc == VM_LC_OK) {
            sched_enqueue(&m->vcpu[0]);
            forget |= prev != NULL && prev->owner == m;
        }
        printk("[hv] VM%u %s (%d)\n", (unsigned)i,
               rc == VM_LC_OK ? "rebooted from its boot image" : "reboot dropped", rc);
    }
    return forget;
}

bool sched_pause_pending(u32 pcpu)
{
    for (u32 i = 0; i < NR_VMS; i++) {
        struct vm *m = &vm[i];
        if (!vm_has_pcpu(m, pcpu))
            continue;
        u64 s = __atomic_load_n(&m->pause_state, __ATOMIC_ACQUIRE);
        if ((s & 1ULL) &&
            __atomic_load_n(&m->pause_ack[pcpu], __ATOMIC_ACQUIRE) != s)
            return true;
    }
    return false;
}

/* The one scheduler loop (M11 B2, gate-2 bill 1 hoist): both pCPUs run this.
 * Shape per the B1 rulings: RUNNING fast path (no-yield unwinds re-enter
 * prev directly), pick with idle-continue and swept-skip, put(prev) only
 * on real switch-away, cur_vcpu re-bound every pick, launched fork
 * (fresh load vs resume) in BOTH the switch-in and self-repick branches.
 * Callers seed cur_vcpu and run their own bring-up before dropping in. */
void sched_loop(u32 pcpu) __attribute__((noreturn));
void sched_loop(u32 pcpu)
{
    struct vcpu *prev = NULL;

    for (;;) {
        struct vcpu *v;
        bool preempted = false;
        /* a VM rebuilt with another affinity -- this pCPU's last
         * vCPU may now be pinned, and running, elsewhere. What this
         * hardware holds is its destroyed incarnation: never save, resume
         * or yield it from here. */
        if (prev != NULL && prev->owner->config->vcpu_pcpu[prev->vcpu_idx] != pcpu)
            prev = NULL;
        /* Quantum expired (slice D): the tick's handler only set the flag
         * and unwound via hv_restore, leaving prev RUNNING. Convert it here
         * — the same VCPU_EV_YIELD path a WFI yield takes, so every state
         * transition keeps going through vcpu_state_step — and queue it.
         * The pick below then rotates it behind whoever else is waiting. */
        if (sched_preempt_take() && prev != NULL &&
            __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE) == VCPU_RUNNING) {
            if (vcpu_state_step(&prev->state, VCPU_EV_YIELD) == 0) {
                sched_yield_cur();
                preempted = true;
            }
        }
        if (sched_pause_safe_point(pcpu, prev))
            prev = NULL;
        VM_PAUSE_TEST_POINT(PAUSE_SAFE_POINT_DONE, NULL);
        if (restart_poll(pcpu, prev))
            prev = NULL;
        if (prev != NULL &&
            __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE) == VCPU_RUNNING) {
            /* Unwind without a state change (HC_GUEST_DONE park; a timer
             * exit erets straight back to the guest and never reaches this
             * loop): the vCPU is RUNNING and therefore OUT of the queue
             * (RR dequeues at pick; only yield re-enqueues) — re-enter it
             * directly. Picking here would see an empty queue and idle
             * forever. */
            if (vm_is_paused(prev->owner)) {
                if (sched_pause_exclude(prev))
                    prev = NULL;
                continue;
            }
            vcpu_arch_run(prev);
            continue;
        }
        v = sched_pick(pcpu);
        VM_PAUSE_TEST_POINT(PAUSE_AFTER_PICK, v ? v->owner : NULL);
        if (v == NULL) {
            /* Keep IRQ masked through the last check and sleep: a unique
             * kick must remain pending until WFI has completed or is skipped. */
            percpu[pcpu].idle_window = 1;
            VM_PAUSE_TEST_POINT(PAUSE_IDLE_CHECK, NULL);
            if (sched_idle_may_sleep(pcpu)) {
                VM_PAUSE_TEST_POINT(PAUSE_IDLE_SLEEP, NULL);
                cpu_arch_idle();
            }
            cpu_arch_irq_enable(); /* includes interrupt-recognition synchronization */
            cpu_arch_irq_disable();
            percpu[pcpu].idle_window = 0;
            continue;
        }
        if (vm_is_paused(v->owner))
            continue;                       /* paused VM: drop it, pick again */
        enum vcpu_state state = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);
        if (state != VCPU_RUNNABLE && state != VCPU_ON_PENDING)
            continue;                       /* swept: drop it, pick again */
        if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) == VCPU_ON_PENDING)
            (void)vcpu_state_step(&v->state, VCPU_EV_PICK);
        if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_RUNNABLE)
            continue;                       /* lost the race above */

        if (v != prev) {
            /* Save on the real switch-away. BLOCKED_IO is included: its
             * block site no longer puts — a put there masked CNTV
             * while the vCPU could still be re-entered by the self-re-pick
             * branch without a resume, leaving the guest's timer masked
             * forever. Here the hardware is still prev's, and every update
             * is followed by resume(v) below. BLOCKED is already saved. */
            enum vcpu_state ps = prev != NULL
                ? __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE) : VCPU_OFF;
            if (ps == VCPU_RUNNABLE || ps == VCPU_BLOCKED_IO)
                vcpu_arch_put(prev);
            percpu[pcpu].cur_vcpu = v;      /* every pick re-binds */
            if (v->launched) {
                vcpu_arch_resume(v);
            } else {
                vcpu_arch_load(v);
                v->launched = true;
            }
            /* Hardware already belongs to v even if a remote sweep makes
             * LOAD fail. Never self-repick the old prev with v's context. */
            prev = v;
            if (vcpu_state_step(&v->state, VCPU_EV_LOAD) != 0)
                continue;                   /* swept mid-load: drop */
        } else {
            /* Self re-pick (prev == v): yield (RUNNABLE, launched) or this
             * pCPU's previous vCPU re-ON'd after CPU_OFF — fork on
             * launched, exactly like the switch-in branch (manual-gate
             * Day-4 crash). */
            percpu[pcpu].cur_vcpu = v;
            if (v->launched) {
                if (vcpu_state_step(&v->state, VCPU_EV_LOAD) != 0)
                    continue;
            } else {
                /* Re-ON of prev: the same pointer returns after CPU_OFF —
                 * completely different entry: the fresh-boot warm reset
                 * (SCTLR=0 + tlbi in vcpu_arch_load) is MANDATORY or the
                 * parked context's MMU-on state survives into Linux's
                 * secondary entry (manual-gate Day-4 crash). */
                vcpu_arch_load(v);
                v->launched = true;
                if (vcpu_state_step(&v->state, VCPU_EV_LOAD) != 0)
                    continue;
            }
        }
        /* Arm the next quantum right before the guest entry: this covers
         * switch-in and a self re-pick; the RUNNING fast path above inherits
         * the deadline it already has (re-arming it would restart the
         * quantum on every trap-free unwind). */
        if (vm_is_paused(v->owner)) {
            if (sched_pause_exclude(v))
                prev = NULL;
            continue;
        }
        /* a real-time vCPU owns its pCPU, so nothing waits for
         * it to yield: no quantum. A quantum a previous resident left
         * armed preempts it once at most. */
        if (!v->owner->config->rt)
            slice_arm(pcpu);
        trace_2l(TRACE_SCHED_NEXT, v->owner->id,
                 v->vcpu_idx | (preempted ? TRACE_SCHED_PREEMPTED : 0U));
        vcpu_arch_run(v);
    }
}

/* Wake a BLOCKED vCPU (gate-1 R5 invariants: wake enqueues ONLY from
 * BLOCKED — RUNNING is never queued, RUNNABLE already is). Any other
 * state: idempotent no-op. */
void sched_wake(struct vcpu *v)
{
    if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_BLOCKED)
        return;
    if (vcpu_state_step(&v->state, VCPU_EV_WAKE) != 0)
        return;
    sched_enqueue(v);
    cpu_arch_kick(v->owner->config->vcpu_pcpu[v->vcpu_idx]);
}

/* release an IO wait. Only BLOCKED_IO; an ordinary interrupt wake
 * must not move it (and this must not move a suspend block). */
void sched_wake_io(struct vcpu *v)
{
    if (__atomic_load_n(&v->state, __ATOMIC_ACQUIRE) != VCPU_BLOCKED_IO)
        return;
    if (vcpu_state_step(&v->state, VCPU_EV_WAKE_IO) != 0)
        return;
    sched_enqueue(v);
    cpu_arch_kick(v->owner->config->vcpu_pcpu[v->vcpu_idx]);
}

/* Locked emptiness probe — the WFI three-way's "alone?" leg (masked ctx). */
bool sched_queue_empty(u32 pcpu)
{
    spin_lock(&q_lock[pcpu]);
    bool e = sched_q_empty(&queues[pcpu]);
    spin_unlock(&q_lock[pcpu]);
    return e;
}

/* IRQ masked, no lock held across the subsequent sleep/IRQ window. */
bool sched_idle_may_sleep(u32 pcpu)
{
    /* A pending restart waits for other pCPUs' confirmations, which
     * nobody signals: poll instead of sleeping. */
    return sched_queue_empty(pcpu) && !sched_pause_pending(pcpu) &&
           !restart_pending(pcpu);
}
