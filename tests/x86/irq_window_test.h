/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_IRQ_WINDOW_TEST_H
#define X86_IRQ_WINDOW_TEST_H

/*
 * Interrupt window self-test, svm_x86_wx profile only, at the end of
 * cpu_arch_init. The timer's vector, the posted-interrupt notification, a
 * device's MSI slot (nobody binds it) and the kick are pending at once, sent
 * by this pCPU to itself with IF clear; then the hypervisor opens its window
 * four times:
 *   each window takes one interrupt, so that its length is not up to who
 *   sends them. The timer's comes first, as a guest can keep the others
 *   pending, and the kick last, or a guest's kicks would hold back another
 *   VM's device. Then the idle wait takes one, its irq_enable one more.
 * The boot's LAPIC timer self-test, run again behind a pending kick, must
 * still see its timer: one window is not enough for it.
 * What a window took is read twice: from the handlers' counters (the device's
 * has none) and from the LAPIC's IRR. Prints both, then "PASS" or "FAIL".
 */
#define IRQW_N 4U
static const u32 irqw_vec[IRQW_N] = { X86_VEC_KICK, X86_VEC_MSI, X86_VEC_PI, X86_VEC_TIMER };

static u32 irqw_irr(void)               /* pending: 8 timer, 4 posted, 2 device, 1 kick */
{
    u32 m = 0;

    for (u32 i = 0; i < IRQW_N; i++)
        m |= (*(volatile u32 *)(uintptr_t)(0xFEE00200U + irqw_vec[i] / 32U * 0x10U) >>
              (irqw_vec[i] % 32U) & 1U) << i;
    return m;
}

/* All four pending, and none taken: IF is clear. */
static bool irqw_send(void)
{
    for (u32 i = 0; i < IRQW_N; i++)
        lapic_ipi(x86_apic_id[0], irqw_vec[i]);
    for (u32 i = 0; i < 1000U && irqw_irr() != 15U; i++)
        x86_udelay(10);
    return irqw_irr() == 15U;
}

/* Taken since the last call, as 100 * timer + 10 * posted + kick */
static u32 irqw_taken(void)
{
    static u32 last;
    u32 all = (u32)x86_ticks[0] * 100U + x86_pi_host[0] * 10U + x86_kicks[0], n = all - last;

    last = all;
    return n;
}

static void x86_irq_window_test(void)
{
    static const u32 want[6] = { 100, 10, 0, 1, 100, 10 }, left[6] = { 7, 3, 1, 0, 7, 3 };
    u32 got[6], irr[6];
    struct percpu *pc = cpu_arch_this_percpu();

    pc->idle_window = 1;                /* the kick's handler looks at no VM: none exists yet */
    (void)irqw_taken();
    bool sent = irqw_send(), ok = true;

    for (u32 i = 0; i < 6U; i++) {
        if (i == 4U) {
            sent = irqw_send() && sent;
            cpu_arch_idle();
        } else {
            cpu_arch_irq_enable();
            cpu_arch_irq_disable();
        }
        got[i] = irqw_taken();
        irr[i] = irqw_irr();
        ok = ok && got[i] == want[i] && irr[i] == left[i];
    }
    for (u32 i = 0; i < 2U; i++) {      /* the device and the kick the idle wait left */
        cpu_arch_irq_enable();
        cpu_arch_irq_disable();
    }
    lapic_ipi(x86_apic_id[0], X86_VEC_KICK);
    lapic_timer_selftest();
    pc->idle_window = 0;
    printk("[hv] irq window: %s, taken (timer 100, posted 10, kick 1) %u %u %u %u, idle %u %u, left %u %u %u %u, idle %u %u\n",
           sent ? "four pending" : "NOT all pending", (unsigned)got[0], (unsigned)got[1], (unsigned)got[2],
           (unsigned)got[3], (unsigned)got[4], (unsigned)got[5], (unsigned)irr[0], (unsigned)irr[1],
           (unsigned)irr[2], (unsigned)irr[3], (unsigned)irr[4], (unsigned)irr[5]);
    printk(ok && sent ? "[hv] irq window: one interrupt each: timer, posted, device, kick: PASS\n" :
                        "[hv] irq window: one interrupt each: timer, posted, device, kick: FAIL\n");
}

#endif
