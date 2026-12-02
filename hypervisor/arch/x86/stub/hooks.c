/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 hooks not implemented yet (ADR-0015): one do-nothing implementation
 * of every *_arch_* hook the generic code calls and no AMD ticket has taken
 * over. Hooks have no weak defaults, so a hook added to a generic header
 * without a line here fails `make test-x86-stub` at link time. Each AMD
 * ticket moves the hooks it implements out of here; delete the file when it
 * is empty.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <vm.h>

void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    (void)v; (void)virq; (void)flags;
}

void vm_arch_ptdev_eoi(struct vm *m, u32 phys)
{
    (void)m; (void)phys;
}

int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)m; (void)phys; (void)virt; (void)level;
    return -1;
}

void vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)phys; (void)virt;
}

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    (void)m; (void)virq;
    return NULL;
}

/* hv_timer's primitives (ADR-0041): nothing on x86 adds a timer until
 * HV-042/AMD supplies rdtsc and the LAPIC programming. */
u64 cpu_arch_now(void)
{
    return 0;
}

void cpu_arch_timer_program(u64 deadline)
{
    (void)deadline;
}
