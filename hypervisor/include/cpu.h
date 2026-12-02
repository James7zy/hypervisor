/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_CPU_H
#define HV_CPU_H

#include <types.h>

/*
 * Physical-CPU hooks every arch implements (ADR-0015). No weak defaults: a
 * missing implementation fails the link.
 */

/* One-time arch bring-up on the boot pCPU, after the console is up
 * (privilege-level check, interrupt controller, timer). */
void cpu_arch_init(void);

/* Stop this pCPU for good (e.g. halt in a low-power wait loop). */
void cpu_arch_halt(void) __attribute__((noreturn));

/* Power on physical CPU `pcpu` at the hypervisor's secondary entry, which
 * then runs secondary_main(pcpu). Returns 0 on success, else an
 * arch-specific firmware status. */
s64 cpu_arch_power_on(u32 pcpu);

/* One idle wait with local IRQ masked, after the scheduler's final check.
 * ARM uses DSB/WFI: an enabled, correctly routed IRQ must wake despite the PE
 * mask. This is NOT a masked-HLT contract: x86 uses STI; HLT; CLI, taking
 * the IRQ inside the wait (STI's shadow keeps it from landing before HLT). */
void cpu_arch_idle(void);
/* Open and synchronize pending IRQ recognition, then close the idle window.
 * Callers must hold NO locks and retain idle_window until IRQ is masked again. */
void cpu_arch_irq_enable(void);
void cpu_arch_irq_disable(void);

/* Ask pCPU `pcpu` to re-check its runnable work (asynchronous; the target
 * observes it as an interrupt and re-runs its pick loop). Request stores must
 * be visible before the notification (ARM: DSB ISH before SGI). Portability:
 * x86 = fixed-vector LAPIC IPI. */
void cpu_arch_kick(u32 pcpu);

/* Arm this pCPU's next SCHED_QUANTUM_MS preemption tick and reprogram the
 * physical timer (sched_loop calls it before every guest entry). ARM: a
 * per-pCPU hv_timer (HV-050); x86: the host LAPIC one-shot timer directly
 * until HV-042/AMD, when the slice timer moves into sched.c and this hook
 * goes (ADR-0041; docs/reference/arch-hook-contract.md).
 * The deadline itself belongs to the arch timer module; the generic layer
 * knows only that a quantum has to be re-armed. */
void cpu_arch_timer_tick_arm(void);

/* hv_timer's clock and this pCPU's physical timer (ADR-0041 rule 1):
 * a monotonic count, its frequency in Hz, and the one-shot programming of
 * a deadline in those counts (one already past fires at once; ~0 stops
 * it). Only common/timer/hv_timer.c calls program (on ARM, CNTHP also
 * takes the background-vtimer scan until ADR-0041 slice 2).
 * ARM: CNTPCT / CNTFRQ / CNTHP. x86 until HV-042/AMD: now and program
 * stubbed, freq absent -- it has no generic caller until the slice timer
 * moves into sched.c. */
u64 cpu_arch_now(void);
u64 cpu_arch_timer_freq(void);
void cpu_arch_timer_program(u64 deadline);

#endif /* HV_CPU_H */
