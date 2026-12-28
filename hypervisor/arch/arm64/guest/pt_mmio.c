/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * platform devices given to a VM at run time (vm.h
 * vm_arch_dev_*). A device is named by its MMIO base and must be one the
 * board lists (BOARD_PT_MMIO_DEVS, no DMA: a DMA master needs its
 * StreamID in the SMMU, which only a PCI function has -- pt_pci.c). Its owner
 * is either a VM's static configuration (dev_win) -- then it is
 * never assigned at run time -- or the record below. Its page goes into
 * the owner's Stage-2 GPA = HPA, Device-nGnRE, XN, as a dev_win does.
 */
#include <board.h>
#include <spinlock.h>
#include <vm.h>
#include <vm_config.h>
#include <vm_mem.h>
#include <hypercall.h>
#include "pt_mmio.h"
#include "pt_pci.h"

static const struct vm_dev_window devs[] = BOARD_PT_MMIO_DEVS;
static const struct vm_dev_window hyp[] = BOARD_HYP_MMIO;
#define N_DEVS (sizeof(devs) / sizeof(devs[0]))

/* shortcut: a linear table as big as the board's list; index it once a
 * board lists many devices. */
static struct vm *owner[N_DEVS];
static struct spinlock pt_lock = SPINLOCK_INIT;

static bool overlaps(u64 a, u64 alen, u64 b, u64 blen)
{
    return alen != 0U && blen != 0U && a < b + blen && b < a + alen;
}

/* The board entry whose base is `dev`, or -1 (*err: what to answer). */
static int find(u64 dev, int *err)
{
    for (u32 i = 0; i < N_DEVS; i++)
        if (devs[i].base == dev)
            return (int)i;
    *err = VM_DEV_ENODEV;
    for (u32 i = 0; i < sizeof(hyp) / sizeof(hyp[0]); i++)
        if (overlaps(dev, 1, hyp[i].base, hyp[i].size))
            *err = VM_DEV_EPERM;
    return -1;
}

/* Some VM's configuration has (part of) device i as a device window. */
static bool configured(u32 i)
{
    for (u32 v = 0; v < NR_VMS; v++)
        for (u32 w = 0; w < VM_MAX_DEV_WIN; w++)
            if (overlaps(devs[i].base, devs[i].size, vm_configs[v].dev_win[w].base,
                         vm_configs[v].dev_win[w].size))
                return true;
    return false;
}

/* an id up to 0xFFFF is a PCI function's BDF (segment 0,
 * pt_pci.c); every platform device the board lists sits above 64 KB. */
int vm_arch_dev_assign(struct vm *m, u64 dev)
{
    int err, i;

    if (dev <= 0xFFFFU)
        return pt_pci_dev_assign(m, (u32)dev);
    i = find(dev, &err);
    if (i < 0)
        return err;
    if (configured((u32)i))
        return VM_DEV_EBUSY;
    spin_lock(&pt_lock);
    err = owner[i] != NULL ? VM_DEV_EBUSY :
          vm_arch_mem_region(m, (u32)HC_MEM_OP_MAP, devs[i].base, devs[i].base, devs[i].size,
                             VM_MEM_R | VM_MEM_W | VM_MEM_DEVICE) != 0 ? VM_DEV_EBUSY : 0;
    if (err == 0)
        owner[i] = m;
    spin_unlock(&pt_lock);
    return err;
}

/* a platform device's lines are the caller's to name (HC_PTDEV_ASSIGN). */
int vm_arch_dev_intx(struct vm *m, u64 dev)
{
    return dev <= 0xFFFFU ? pt_pci_dev_intx(m, (u32)dev) : VM_DEV_EINVAL;
}

/* Only pages still GPA = HPA are the device's: the Service VM may have
 * taken out or replaced others (HC_VM_MEM_REGION). */
/* shortcut: splitting a 2 MB block takes a free table page, else EBUSY; if listed, go by block */
int vm_arch_dev_deassign(struct vm *m, u64 dev)
{
    int err = VM_DEV_ENODEV;

    if (dev <= 0xFFFFU)
        return pt_pci_dev_deassign(m, (u32)dev);
    spin_lock(&pt_lock);
    for (u32 i = 0; i < N_DEVS; i++)
        if (owner[i] == m && devs[i].base == dev) {
            err = 0;
            for (u64 p = dev; p < dev + devs[i].size && err == 0; p += HC_MEM_PAGE) {
                u64 pa;

                if (vm_arch_gpa2hpa(m, p, &pa) == 0 && pa == p &&
                    vm_arch_mem_region(m, (u32)HC_MEM_OP_UNMAP, p, 0, HC_MEM_PAGE, 0) != 0)
                    err = VM_DEV_EBUSY;
            }
            if (err == 0)
                owner[i] = NULL;
        }
    spin_unlock(&pt_lock);
    return err;
}

/* A platform device has no reset the hypervisor knows of: what the last
 * guest left in its registers stays (the next owner's driver sets it up).
 * A PCI function's command register is turned off. */
void vm_arch_dev_quiesce(struct vm *m)
{
    pt_pci_vm_quiesce(m);
}

void pt_mmio_vm_release(struct vm *m)
{
    spin_lock(&pt_lock);
    for (u32 i = 0; i < N_DEVS; i++)
        if (owner[i] == m)
            owner[i] = NULL;
    spin_unlock(&pt_lock);
}
