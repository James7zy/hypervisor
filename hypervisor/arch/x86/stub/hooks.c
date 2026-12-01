/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 link-check stub (ADR-0015): one do-nothing implementation of every
 * *_arch_* hook the generic code calls. Hooks have no weak defaults, so a
 * hook added to a generic header without a line here fails `make
 * test-x86-stub` at link time -- that failure is the point of this file.
 * Nothing here is ever executed.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <vm.h>

struct percpu *x86_this_percpu;

void cpu_arch_init(void)
{
}

void cpu_arch_halt(void)
{
    for (;;)
        __asm__ volatile("cli; hlt");
}

s64 cpu_arch_power_on(u32 pcpu)
{
    (void)pcpu;
    return -1;
}

void cpu_arch_idle(void)
{
}

void cpu_arch_irq_enable(void)
{
}

void cpu_arch_irq_disable(void)
{
}

void cpu_arch_kick(u32 pcpu)
{
    (void)pcpu;
}

void cpu_arch_timer_tick_arm(void)
{
}

int vm_arch_create(struct vm *m)
{
    (void)m;
    return 0;
}

int vm_arch_destroy(struct vm *m)
{
    (void)m;
    return VM_LC_ENOSYS;
}

void vcpu_arch_destroy(struct vcpu *v)
{
    (void)v;
}

void vm_arch_devices_init(void)
{
}

void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    (void)v;
    (void)cfg;
}

void vcpu_arch_load(struct vcpu *v)
{
    (void)v;
}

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

void vcpu_arch_io_complete(struct vcpu *v, u64 value)
{
    (void)v;
    (void)value;
}

int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len,
                       u32 prot)
{
    (void)m; (void)op; (void)ipa; (void)pa; (void)len; (void)prot;
    return VM_MEM_EINVAL;
}

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    (void)m; (void)gpa; (void)pa;
    return VM_MEM_EINVAL;
}

void vcpu_arch_run(struct vcpu *v)
{
    (void)v;
}

void vcpu_arch_put(struct vcpu *v)
{
    (void)v;
}

void vcpu_arch_resume(struct vcpu *v)
{
    (void)v;
}

void vcpu_arch_block(struct vcpu *v)
{
    (void)v;
}

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    (void)m; (void)virq;
    return NULL;
}
