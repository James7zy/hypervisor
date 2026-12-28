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
#include <io_req.h>      /* sched_dump: a vCPU's io_req slot */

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
 * rewrite it. Returns true when the hardware no longer holds `v`, which is
 * then nobody's cur_vcpu -- the caller forgets it as prev, so the next
 * entry restores it. */
static bool sched_pause_exclude(struct vcpu *v)
{
    VM_PAUSE_TEST_POINT(PAUSE_BEFORE_EXCLUDE, v->owner);
    if (vcpu_state_step(&v->state, VCPU_EV_YIELD) != 0)
        return false;
    vcpu_arch_put(v);
    __atomic_store_n(&percpu[current_vcpu_id()].cur_vcpu, NULL, __ATOMIC_RELEASE);
    sched_enqueue(v); /* unconditional: RESUME may already have scanned RUNNING */
    return true;
}

/* Before it confirms a pause, this pCPU lets go of the VM whole: after the
 * ack a reset, or another pCPU, may own prev, so neither a later switch nor
 * an interrupt here may touch it. Returns true when prev is let go: the
 * caller forgets it. */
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
        if (prev != NULL && prev->owner == m) {
            enum vcpu_state ps = __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE);

            if (ps == VCPU_RUNNING) {
                (void)sched_pause_exclude(prev);
            } else if (ps == VCPU_RUNNABLE || ps == VCPU_BLOCKED_IO) {
                /* Still on the hardware: left RUNNABLE by the kick's own
                 * preemption (or a tick/yield) before this point, or
                 * BLOCKED_IO, whose block site does not save.
                 * BLOCKED was saved by vcpu_arch_block, whose hv_timer
                 * wakes it; OFF has nothing to save. */
                vcpu_arch_put(prev);
            }
            /* after the save: ptdev.c's drained reads it */
            __atomic_store_n(&percpu[pcpu].cur_vcpu, NULL, __ATOMIC_RELEASE);
            saved = true;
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
 * Callers run their own bring-up before dropping in. */
void sched_loop(u32 pcpu) __attribute__((noreturn));
void sched_loop(u32 pcpu)
{
    struct vcpu *prev = NULL;

    percpu[pcpu].cur_vcpu = NULL;   /* nothing is loaded yet */
    for (;;) {
        struct vcpu *v;
        bool preempted = false;
        /* a VM rebuilt with another affinity -- this pCPU's last
         * vCPU may now be pinned, and running, elsewhere. What this
         * hardware holds is its destroyed incarnation: never save, resume
         * or yield it from here. */
        if (prev != NULL && prev->owner->config->vcpu_pcpu[prev->vcpu_idx] != pcpu)
            prev = NULL;
        /* Back from prev's guest and it is OFF: it runs no more (ptdev.c,
         * drained). Not before the check above: the mark of a vCPU pinned
         * elsewhere by now is that pCPU's, which may still run its guest. */
        if (prev != NULL && __atomic_load_n(&prev->state, __ATOMIC_ACQUIRE) == VCPU_OFF)
            __atomic_store_n(&prev->leaving, 0U, __ATOMIC_RELEASE);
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
        /* A stale entry: its VM was destroyed and started again with another
         * affinity, which queued it there. Read after the state, whose
         * RUNNABLE is published after the affinity. */
        if (__atomic_load_n(&v->owner->config->vcpu_pcpu[v->vcpu_idx], __ATOMIC_RELAXED) != pcpu)
            continue;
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

/*
 * sched_dump's row, written by one printk: a whole line, never split by
 * another pCPU's output. Only the hv shell dumps (one pCPU, masked), so
 * one static row serves; a field past its end is cut, not overrun.
 */
static char row[256];
static u32 row_len;

static void row_put(const char *s)
{
    while (*s != '\0' && row_len < sizeof(row) - 1U)
        row[row_len++] = *s++;
    row[row_len] = '\0';
}

static void row_num(u64 v)
{
    char d[20];
    u32 n = 0U;

    do {
        d[n++] = (char)('0' + v % 10U);
        v /= 10U;
    } while (v != 0U);
    while (n > 0U && row_len < sizeof(row) - 1U)
        row[row_len++] = d[--n];
    row[row_len] = '\0';
}

void sched_dump_field(const char *name, s64 value)
{
    row_put(" ");
    row_put(name);
    row_put(value < 0 ? " -" : " ");
    row_num(value < 0 ? 0U - (u64)value : (u64)value);
}

static void row_vcpu(const struct vcpu *v)
{
    if (v == NULL) {
        row_put("-");
        return;
    }
    row_num(v->owner->id);
    row_put(".");
    row_num(v->vcpu_idx);
}

/* " name <us>" until dl, " name late <us>" once past, " name -" for none. */
static void row_until(const char *name, u64 dl, u64 now, u64 freq)
{
    row_put(" ");
    row_put(name);
    if (dl == ~0ULL || freq == 0U) {
        row_put(" -");
        return;
    }
    u64 d = dl >= now ? dl - now : now - dl;

    row_put(dl >= now ? " " : " late ");
    row_num(d / freq * 1000000U + d % freq * 1000000U / freq);   /* no overflow */
}

/* p's queue in pick order, without q_lock: head and count read once, at
 * most SCHED_Q_MAX slots, so a walk racing an enqueue or dequeue ends. A
 * slot holds NULL (never used) or a vCPU of vm[], which is never freed,
 * and a pointer load is single-copy atomic: the race costs a stale or a
 * missing entry, never a bad pointer. */
static u32 queue_sample(u32 p, const struct vcpu *out[SCHED_Q_MAX])
{
    const struct sched_q *q = &queues[p];
    u8 head = __atomic_load_n(&q->head, __ATOMIC_RELAXED);
    u8 n = __atomic_load_n(&q->count, __ATOMIC_RELAXED);
    u32 k = 0U;

    for (u32 i = 0U; i < (u32)n && i < SCHED_Q_MAX; i++) {
        const struct vcpu *v = __atomic_load_n(&q->slots[(head + i) % SCHED_Q_MAX],
                                               __ATOMIC_RELAXED);
        if (v != NULL)
            out[k++] = v;
    }
    return k;
}

static const char *const state_name[] = {
    [VCPU_OFF] = "OFF", [VCPU_ON_PENDING] = "ON_PENDING", [VCPU_RUNNABLE] = "RUNNABLE",
    [VCPU_RUNNING] = "RUNNING", [VCPU_BLOCKED] = "BLOCKED", [VCPU_BLOCKED_IO] = "BLOCKED_IO",
};

void sched_dump(void)
{
    u64 now = cpu_arch_now(), freq = cpu_arch_timer_freq();
    const struct vcpu *q[SCHED_Q_MAX];

    for (u32 p = 0U; p < (u32)NR_CPUS; p++) {
        u32 n = queue_sample(p, q);
        const struct hv_timer *t = &slice[p];

        row_len = 0U;
        row_put("pCPU ");
        row_num(p);
        row_put(" cur ");
        row_vcpu(__atomic_load_n(&percpu[p].cur_vcpu, __ATOMIC_RELAXED));
        sched_dump_field("idle", percpu[p].idle_window);
        row_put(" queue");
        for (u32 i = 0U; i < n; i++) {
            row_put(" ");
            row_vcpu(q[i]);
        }
        if (n == 0U)
            row_put(" -");
        row_until("slice", __atomic_load_n(&t->pcpu, __ATOMIC_RELAXED) == p
                  ? __atomic_load_n(&t->deadline, __ATOMIC_RELAXED) : ~0ULL, now, freq);
        /* a fired slice reads "-" too: due/preempt tell it from one never armed */
        sched_dump_field("due", __atomic_load_n(&slice_due[p], __ATOMIC_RELAXED));
        sched_dump_field("preempt", __atomic_load_n(&preempt_req[p], __ATOMIC_RELAXED));
        row_until("next", hv_timer_next(p), now, freq);
        cpu_arch_sched_dump(p);
        printk("%s\n", row);
    }
    for (u32 i = 0U; i < (u32)NR_VMS; i++) {
        const struct io_req_page *pg = io_req_page_get(i);

        for (u32 j = 0U; j < (u32)vm[i].config->nr_vcpus; j++) {
            const struct vcpu *v = &vm[i].vcpu[j];
            u32 p = vm[i].config->vcpu_pcpu[j];
            u32 st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);
            u32 n = queue_sample(p, q);
            bool queued = false;

            for (u32 k = 0U; k < n; k++)
                queued = queued || q[k] == v;
            row_len = 0U;
            row_put("vCPU ");
            row_vcpu(v);
            sched_dump_field("pCPU", p);
            row_put(" ");
            row_put(st < sizeof(state_name) / sizeof(state_name[0]) ? state_name[st] : "?");
            sched_dump_field("queued", queued);
            if (pg != NULL)
                sched_dump_field("io", io_req_state(&pg->slot[j]));
            vcpu_arch_sched_dump(v);
            printk("%s\n", row);
        }
    }
}
