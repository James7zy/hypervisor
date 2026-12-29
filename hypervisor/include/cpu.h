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

/* power the platform off, every VM being off (arm64: firmware PSCI
 * SYSTEM_OFF). Halts this pCPU if the platform cannot be powered off. */
void cpu_arch_system_off(void) __attribute__((noreturn));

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
 * One interrupt at most is taken in between, on arm64 one more behind a kick
 * (its el2_irq_entry and x86's x86_exception return masked); another pending
 * one ends the next cpu_arch_idle at once.
 * Callers must hold NO locks and retain idle_window until IRQ is masked again. */
void cpu_arch_irq_enable(void);
void cpu_arch_irq_disable(void);

/* Ask pCPU `pcpu` to re-check its runnable work (asynchronous; the target
 * observes it as an interrupt and re-runs its pick loop). Request stores must
 * be visible before the notification (ARM: DSB ISH before SGI). Portability:
 * x86 = fixed-vector LAPIC IPI. */
void cpu_arch_kick(u32 pcpu);

/* hv_timer's clock and this pCPU's physical timer (ADR-0041 rule 1):
 * a monotonic count, its frequency in Hz, and the one-shot programming of
 * a deadline in those counts (one already past fires at once; ~0 stops
 * it). Only common/timer/hv_timer.c calls program; on ARM the queue also
 * carries blocked vCPUs' wake-ups (ADR-0041 rule 5).
 * ARM: CNTPCT / CNTFRQ / CNTHP. x86: TSC / its PIT-calibrated frequency
 * / the LAPIC one-shot timer. The timer interrupt
 * calls hv_timer_expire, then sched_slice_take. */
u64 cpu_arch_now(void);
u64 cpu_arch_timer_freq(void);
void cpu_arch_timer_program(u64 deadline);
/* The hv shell's `sched` (sched_dump): append pCPU `pcpu`'s arch fields to
 * its row with sched_dump_field. Any pCPU, lock-free reads only. */
void cpu_arch_sched_dump(u32 pcpu);

/* Make [p, p + len) as this pCPU wrote it visible to a reader with its
 * caches off -- a guest booting with its MMU off -- and drop the cached
 * copies (ARM: DC CIVAC to the point of coherency, then DSB; x86: coherent,
 * nothing to do). */
void cpu_arch_dcache_clean(const void *p, size_t len);

/* Reach RAM outside the hypervisor's own image -- a guest's -- for one
 * access: map [pa, pa + len), use the returned pointer, unmap it with the
 * same len before the next map on this pCPU. NULL: not mappable now.
 * EL2 / ring 0 maps no guest RAM by default; this is the pCPU's
 * private window, at most 1 GB, read-write, never executable. */
void *cpu_arch_map_ram(uintptr_t pa, size_t len);
void cpu_arch_unmap_ram(void *va, size_t len);

/* a long-lived mapping of guest RAM the hypervisor writes on hot
 * paths (the Service VM's trace and log buffers): [pa, pa + len) at `slot`,
 * 4 KB pages, read-write, never executable, at one address every pCPU
 * sees until unmapped. NULL unless pa is page-aligned, 0 < len <=
 * CPU_RAM_SLOT_SIZE, slot < CPU_RAM_SLOTS and the slot is free. The caller
 * makes sure no pCPU still uses a slot it unmaps.
 * ARM: an L3 table of its own, behind the per-pCPU windows. x86: at
 * 512 GB + pa (mmu.c), and also NULL if a page is another slot's. */
#define CPU_RAM_SLOTS     16U
#define CPU_RAM_SLOT_SIZE 0x20000U    /* 128 KB */
void *cpu_arch_map_ram_slot(u32 slot, uintptr_t pa, size_t len);
void cpu_arch_unmap_ram_slot(u32 slot);

#endif /* HV_CPU_H */
