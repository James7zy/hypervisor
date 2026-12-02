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

int vm_arch_destroy(struct vm *m)
{
    (void)m;
    return VM_LC_ENOSYS;
}

void vm_arch_devices_init(void)
{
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

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    (void)m; (void)virq;
    return NULL;
}
