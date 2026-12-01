/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-042: the generic virq core (see virq.h, ADR-0033). */
#include <virq.h>
#include <vm.h>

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
static int deliver(struct vm *m, u32 virq)
{
    struct vcpu *v = vm_arch_virq_route(m, virq);

    if (v == NULL)
        return -1;
    vcpu_arch_virq_raise(v, virq, 0);
    return 0;
}

int virq_set_level(struct vm *m, u32 virq, u8 src, bool high)
{
    bool rise = false;

    if (virq >= VIRQ_MAX)
        return -1;
    spin_lock(&m->virq.lock);
    struct virq_line *l = &m->virq.line[virq];
    if (!l->level || l->owner != src) {
        spin_unlock(&m->virq.lock);
        return -1;
    }
    rise = high && !l->asserted;
    l->asserted = high ? 1U : 0U;
    spin_unlock(&m->virq.lock);
    return rise ? deliver(m, virq) : 0;
}

int virq_pulse(struct vm *m, u32 virq, u8 src)
{
    if (virq >= VIRQ_MAX)
        return -1;
    spin_lock(&m->virq.lock);
    struct virq_line l = m->virq.line[virq];
    spin_unlock(&m->virq.lock);
    if (l.level || (l.owner != VIRQ_SRC_NONE && l.owner != src))
        return -1;
    return deliver(m, virq);
}

void virq_eoi(struct vm *m, u32 virq)
{
    bool again;

    if (virq >= VIRQ_MAX)
        return;
    spin_lock(&m->virq.lock);
    again = m->virq.line[virq].level && m->virq.line[virq].asserted;
    spin_unlock(&m->virq.lock);
    if (again)
        (void)deliver(m, virq);
}
