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
#include <iommu.h>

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

/* No AMD-Vi yet (HV-028/AMD): nothing is passed through. */
bool iommu_arch_present(void)
{
    return false;
}

int iommu_arch_map(struct vm *m, u64 gpa, u64 pa, u64 len)
{
    (void)m; (void)gpa; (void)pa; (void)len;
    return -1;
}

void iommu_arch_unmap_all(struct vm *m)
{
    (void)m;
}

int iommu_arch_attach(struct vm *m, u32 dev)
{
    (void)m; (void)dev;
    return -1;
}

void iommu_arch_detach(u32 dev)
{
    (void)dev;
}
