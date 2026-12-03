/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-042: the generic virq core (see virq.h, ADR-0033). */
#include <virq.h>
#include <vm.h>
#include <ptdev.h>

void virq_init(struct vm *m)
{
    m->virq.lock = (struct spinlock)SPINLOCK_INIT;
    for (u32 i = 0; i < VIRQ_MAX; i++)
        m->virq.line[i] = (struct virq_line){ 0, 0, 0 };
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
    /* XL-010: the first level driver claims an unclaimed line as a level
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
    bool ok;

    /* Routable first: an unroutable line must not be claimed below. */
    if (virq >= VIRQ_MAX || src == VIRQ_SRC_NONE ||
        vm_arch_virq_route(m, virq) == NULL)
        return -1;
    spin_lock(&m->virq.lock);
    struct virq_line *l = &m->virq.line[virq];
    /* PTDEV lines are claimed only by ptdev_assign: a pulse racing a
     * release must not take the freed line back with no binding behind it.
     * ponytail: a pulser keeps its line for the VM's life (no un-claim for
     * the DM); add one with a VM reset path (HV-027) or DM line release. */
    if (l->owner == VIRQ_SRC_NONE && src != VIRQ_SRC_PTDEV)
        *l = (struct virq_line){ src, 0, 0 };
    ok = !l->level && l->owner == src;
    spin_unlock(&m->virq.lock);
    return ok ? deliver(m, virq, 0U) : -1;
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
    spin_unlock(&m->virq.lock);
    if (pt)
        ptdev_eoi(m, virq);
    else if (again)
        (void)deliver(m, virq, VIRQ_RAISE_RESAMPLE);
}
