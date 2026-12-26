/* SPDX-License-Identifier: BSD-3-Clause */
/* the generic virq core (see virq.h, ADR-0033). */
#include <virq.h>
#include <vm.h>
#include <ptdev.h>
#include <cpu.h>
#include <percpu.h>

static void throttle_end(struct hv_timer *tm);

void virq_init(struct vm *m)
{
    m->virq.lock = (struct spinlock)SPINLOCK_INIT;
    for (u32 i = 0; i < VIRQ_MAX; i++)
        m->virq.line[i] = (struct virq_line){ 0, 0, 0 };
    m->virq.thr_period = 0;
    m->virq.thr_open = false;
    for (u32 w = 0; w < VIRQ_MAX / 32U; w++)
        m->virq.thr_pend[w] = 0;
    m->virq.thr_timer = HV_TIMER_INIT(throttle_end);
}

/* Under virq.lock: may a delivery on `virq` (owned by `owner`) go
 * now? No: it is held in thr_pend for the window's end. The Service VM's
 * device model and passthrough sources are throttled; the vuart and the
 * io_req upcall are the hypervisor's own and never are. */
static bool held(struct vm *m, u32 virq, u8 owner)
{
    struct virq_table *t = &m->virq;

    if (t->thr_period == 0U ||
        (owner != VIRQ_SRC_DM && owner != VIRQ_SRC_PTDEV))
        return false;
    if (t->thr_open) {
        t->thr_pend[virq / 32U] |= 1U << (virq % 32U);
        return true;
    }
    /* The first delivery goes now and opens the window. */
    t->thr_open = true;
    hv_timer_add(&t->thr_timer, current_vcpu_id(),
                 cpu_arch_now() + t->thr_period);
    return false;
}

int virq_claim(struct vm *m, u32 virq, u8 src, bool level)
{
    int rc = -1;

    /* Only a line the arch can deliver: otherwise a level line would sit
     * asserted with no delivery and every later rise would be swallowed. */
    if (virq >= VIRQ_MAX || src == VIRQ_SRC_NONE ||
        vm_arch_virq_route(m, virq) == NULL)
        return -1;
    spin_lock(&m->virq.lock);
    if (m->virq.line[virq].owner == VIRQ_SRC_NONE) {
        m->virq.line[virq] = (struct virq_line){ src, level ? 1U : 0U, 0 };
        rc = 0;
    }
    spin_unlock(&m->virq.lock);
    return rc;
}

/* Raise outside virq.lock: the arch takes its own per-vCPU locks and may
 * call virq_eoi back, so the lock order is never virq -> arch -> virq. */
static int deliver(struct vm *m, u32 virq, u32 flags)
{
    struct vcpu *v = vm_arch_virq_route(m, virq);

    if (v == NULL)
        return -1;
    vcpu_arch_virq_raise(v, virq, flags);
    return 0;
}

int virq_set_level(struct vm *m, u32 virq, u8 src, bool high)
{
    bool rise = false, pt;

    /* Routable first: an unroutable line must not be claimed below. */
    if (virq >= VIRQ_MAX || src == VIRQ_SRC_NONE ||
        vm_arch_virq_route(m, virq) == NULL)
        return -1;
    spin_lock(&m->virq.lock);
    struct virq_line *l = &m->virq.line[virq];
    /* the first level driver claims an unclaimed line as a level
     * line, as the first pulser claims an edge one (never PTDEV), and keeps
     * it for the VM's life (the ponytail note at virq_pulse). */
    if (l->owner == VIRQ_SRC_NONE && src != VIRQ_SRC_PTDEV)
        *l = (struct virq_line){ src, 1, 0 };
    if (!l->level || l->owner != src) {
        spin_unlock(&m->virq.lock);
        return -1;
    }
    rise = high && !l->asserted;
    l->asserted = high ? 1U : 0U;
    pt = l->owner == VIRQ_SRC_PTDEV;
    if (rise && held(m, virq, src))
        rise = false;                   /* the window's end delivers it */
    spin_unlock(&m->virq.lock);
    return rise ? deliver(m, virq, pt ? 0U : VIRQ_RAISE_RESAMPLE) : 0;
}

int virq_release(struct vm *m, u32 virq, u8 src)
{
    int rc = -1;

    if (virq >= VIRQ_MAX || src == VIRQ_SRC_NONE)
        return -1;
    spin_lock(&m->virq.lock);
    if (m->virq.line[virq].owner == src) {
        m->virq.line[virq] = (struct virq_line){ 0, 0, 0 };
        rc = 0;
    }
    spin_unlock(&m->virq.lock);
    return rc;
}

int virq_pulse(struct vm *m, u32 virq, u8 src)
{
    bool ok, hold;

    /* Routable first: an unroutable line must not be claimed below. */
    if (virq >= VIRQ_MAX || src == VIRQ_SRC_NONE ||
        vm_arch_virq_route(m, virq) == NULL)
        return -1;
    spin_lock(&m->virq.lock);
    struct virq_line *l = &m->virq.line[virq];
    /* PTDEV lines are claimed only by ptdev_assign: a pulse racing a
     * release must not take the freed line back with no binding behind it.
     * A pulser keeps its line until the VM's slot is created, reset or
     * destroyed again: dm_lines_off then releases the DM's (vm_lifecycle.c);
     * the vUART's and the hypervisor's are fixed per VM. */
    if (l->owner == VIRQ_SRC_NONE && src != VIRQ_SRC_PTDEV)
        *l = (struct virq_line){ src, 0, 0 };
    ok = !l->level && l->owner == src;
    hold = ok && held(m, virq, src);
    spin_unlock(&m->virq.lock);
    if (!ok)
        return -1;
    return hold ? 0 : deliver(m, virq, 0U);
}

void virq_eoi(struct vm *m, u32 virq)
{
    bool again, pt;

    if (virq >= VIRQ_MAX)
        return;
    spin_lock(&m->virq.lock);
    struct virq_line *l = &m->virq.line[virq];
    pt = l->level && l->owner == VIRQ_SRC_PTDEV;
    if (pt)
        l->asserted = 0;
    again = !pt && l->level && l->asserted;
    if (again && held(m, virq, l->owner))
        again = false;
    spin_unlock(&m->virq.lock);
    if (pt)
        ptdev_eoi(m, virq);
    else if (again)
        (void)deliver(m, virq, VIRQ_RAISE_RESAMPLE);
}

void virq_throttle(struct vm *m, u64 period)
{
    spin_lock(&m->virq.lock);
    m->virq.thr_period = period;
    spin_unlock(&m->virq.lock);
}

void virq_throttle_reset(struct vm *m)
{
    struct virq_table *t = &m->virq;

    spin_lock(&t->lock);
    t->thr_period = 0;
    t->thr_open = false;
    for (u32 w = 0; w < VIRQ_MAX / 32U; w++)
        t->thr_pend[w] = 0;
    spin_unlock(&t->lock);
    /* After the unlock: an expiry already past its lock re-armed the timer
     * before we took it; one not yet there finds the period 0 and stays. */
    hv_timer_del(&t->thr_timer);
}

/* the window closes. Deliver what it held -- an edge once however
 * many arrived, a level line only if still asserted, a released line not at
 * all -- and, if it held anything, open the next window: that delivery is
 * its first. Outside virq.lock, as every delivery (lock order above); under
 * irq_lock, and nothing while the VM is torn down (vm.h), whose
 * virq_throttle_reset then clears the window. */
static void throttle_end(struct hv_timer *tm)
{
    struct vm *m = (struct vm *)((char *)tm -
                                 __builtin_offsetof(struct vm, virq.thr_timer));
    struct virq_table *t = &m->virq;
    u32 due[VIRQ_MAX / 32U], rs[VIRQ_MAX / 32U];
    bool any = false;

    spin_lock(&m->irq_lock);
    if (m->irq_shut) {
        spin_unlock(&m->irq_lock);
        return;
    }
    spin_lock(&t->lock);
    for (u32 w = 0; w < VIRQ_MAX / 32U; w++) {
        u32 bits = t->thr_pend[w];

        t->thr_pend[w] = 0;
        due[w] = 0;
        rs[w] = 0;
        while (bits != 0U) {
            u32 b = (u32)__builtin_ctz(bits);
            const struct virq_line *l = &t->line[w * 32U + b];

            bits &= bits - 1U;
            if ((l->owner != VIRQ_SRC_DM && l->owner != VIRQ_SRC_PTDEV) ||
                (l->level && !l->asserted))
                continue;
            due[w] |= 1U << b;
            if (l->level && l->owner != VIRQ_SRC_PTDEV)
                rs[w] |= 1U << b;
        }
        any = any || due[w] != 0U;
    }
    t->thr_open = any && t->thr_period != 0U;
    if (t->thr_open)
        hv_timer_add(tm, current_vcpu_id(), cpu_arch_now() + t->thr_period);
    spin_unlock(&t->lock);

    for (u32 w = 0; w < VIRQ_MAX / 32U; w++)
        while (due[w] != 0U) {
            u32 b = (u32)__builtin_ctz(due[w]);

            due[w] &= due[w] - 1U;
            (void)deliver(m, w * 32U + b,
                          (rs[w] >> b) & 1U ? VIRQ_RAISE_RESAMPLE : 0U);
        }
    spin_unlock(&m->irq_lock);
}
