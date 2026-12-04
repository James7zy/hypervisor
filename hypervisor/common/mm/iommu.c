/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-028/common: who owns which DMA requester (see iommu.h, ADR-0043). */
#include <iommu.h>
#include <spinlock.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>

/* ponytail: IOMMU_DEV_MAX devices, linear scan: a board passes through a
 * handful. Index by requester id when one passes through many. */
static struct {
    struct vm *vm;      /* NULL: free slot */
    u32 dev;
    bool attached;      /* false: owned, its DMA still blocked */
} table[IOMMU_DEV_MAX];
static struct spinlock iommu_lock = SPINLOCK_INIT;

static u32 held_by(const struct vm *m)
{
    u32 n = 0;

    for (u32 i = 0; i < IOMMU_DEV_MAX; i++)
        n += table[i].vm == m;
    return n;
}

/* The domain is a static VM's configured RAM window, mapped once when its
 * first device arrives. shortcut: a post-launched VM's RAM comes from the
 * Service VM page by page through HC_VM_MEM_REGION (ADR-0038), so its
 * device is owned but never attached: blocked, no DMA at all (its BARs and
 * configuration space still work, HV-037). Mirror MEM_REGION into the
 * domain, using the vm_memmap record, when a DM-launched VM's device must
 * do DMA. */
int iommu_assign(struct vm *m, u32 dev)
{
    const struct vm_config *cfg = m->config;
    int slot = -1, rc = -1;
    bool first, dm;

    if (!iommu_arch_present() || cfg == NULL)
        return -1;
    dm = cfg->load_order == VM_LOAD_POST_LAUNCHED;
    if (!dm && (cfg->mem_size == 0U || cfg->load_order != VM_LOAD_STATIC))
        return -1;
    spin_lock(&iommu_lock);
    for (u32 i = 0; i < IOMMU_DEV_MAX; i++) {
        if (table[i].vm != NULL && table[i].dev == dev)
            goto out;
        if (table[i].vm == NULL && slot < 0)
            slot = (int)i;
    }
    if (slot < 0)
        goto out;
    first = held_by(m) == 0U;
    /* Map before attach: the device never sees a half-built domain. */
    if (!dm && first && iommu_arch_map(m, cfg->mem_base, cfg->ram_pa, cfg->mem_size) != 0) {
        iommu_arch_unmap_all(m);
        goto out;
    }
    if (!dm && iommu_arch_attach(m, dev) != 0) {      /* dev stays blocked */
        if (first)
            iommu_arch_unmap_all(m);
        goto out;
    }
    table[slot].vm = m;
    table[slot].dev = dev;
    table[slot].attached = !dm;
    rc = 0;
out:
    spin_unlock(&iommu_lock);
    return rc;
}

/* Detach before unmap: a device in flight never reaches a freed table. */
static void release_slot(u32 i)
{
    struct vm *m = table[i].vm;

    if (table[i].attached)      /* the arch never checked an unattached id */
        iommu_arch_detach(table[i].dev);
    table[i].vm = NULL;
    if (held_by(m) == 0U)
        iommu_arch_unmap_all(m);
}

int iommu_release(struct vm *m, u32 dev)
{
    int rc = -1;

    spin_lock(&iommu_lock);
    for (u32 i = 0; i < IOMMU_DEV_MAX; i++)
        if (table[i].vm == m && table[i].dev == dev) {
            release_slot(i);
            rc = 0;
            break;
        }
    spin_unlock(&iommu_lock);
    return rc;
}

void iommu_vm_release(struct vm *m)
{
    spin_lock(&iommu_lock);
    for (u32 i = 0; i < IOMMU_DEV_MAX; i++)
        if (table[i].vm == m)
            release_slot(i);
    spin_unlock(&iommu_lock);
}

/* A guest that owns a device can make it fault in a loop: printing every
 * fault would hold the console (and print_lock) against every pCPU. The
 * first IOMMU_FAULT_LOUD are printed, then one in 1024 with the total. */
#define IOMMU_FAULT_LOUD 8U

void iommu_fault(u32 dev, u64 addr, bool write)
{
    static u32 faults;
    int owner = -1;
    u32 n;

    spin_lock(&iommu_lock);
    for (u32 i = 0; i < IOMMU_DEV_MAX; i++)
        if (table[i].vm != NULL && table[i].dev == dev)
            owner = (int)table[i].vm->id;
    n = ++faults;
    spin_unlock(&iommu_lock);
    if (n > IOMMU_FAULT_LOUD && n % 1024U != 0U)
        return;
    if (owner < 0)
        printk("[hv] IOMMU: DMA blocked: dev 0x%x (unassigned) %s 0x%lx (fault %u)\n",
               (unsigned)dev, write ? "write" : "read", (unsigned long)addr, (unsigned)n);
    else
        printk("[hv] IOMMU: DMA blocked: dev 0x%x (VM%d) %s 0x%lx (fault %u)\n",
               (unsigned)dev, owner, write ? "write" : "read", (unsigned long)addr, (unsigned)n);
}
