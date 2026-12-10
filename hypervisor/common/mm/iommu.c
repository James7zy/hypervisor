/* SPDX-License-Identifier: BSD-3-Clause */
/* who owns which DMA requester (see iommu.h, ADR-0043). */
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
    bool attached;      /* false: owned, its DMA blocked (block_all) */
} table[IOMMU_DEV_MAX];
static struct spinlock iommu_lock = SPINLOCK_INIT;

#define IOMMU_PAGE 0x1000ULL

/* A device of `m` is attached: its domain exists and is kept in step. */
static bool attached(const struct vm *m)
{
    bool any = false;

    for (u32 i = 0; i < IOMMU_DEV_MAX; i++) {
        any = any || (table[i].vm == m && table[i].attached);
    }
    return any;
}

/* The next run of `m`'s second stage at or after *gpa, below end: its start
 * in *gpa, its physical start in *pa, its length (0: none). A run is
 * contiguous in both address spaces. */
static u64 next_run(struct vm *m, u64 *gpa, u64 end, u64 *pa)
{
    u64 n = 0;
    u64 p = 0;

    while (*gpa < end && vm_arch_gpa2hpa(m, *gpa, pa) != 0) {
        *gpa += IOMMU_PAGE;
    }
    while (*gpa + n < end && vm_arch_gpa2hpa(m, *gpa + n, &p) == 0 && p == *pa + n) {
        n += IOMMU_PAGE;
    }
    return n;
}

/* What `m`'s second stage maps of [gpa, end) into its domain, run by run.
 * On failure part of it may be mapped: the caller empties the domain. */
static int mirror(struct vm *m, u64 gpa, u64 end)
{
    u64 pa = 0;
    u64 n = next_run(m, &gpa, end, &pa);
    int rc = 0;

    while (rc == 0 && n != 0U) {
        rc = iommu_arch_map(m, gpa, pa, n);
        gpa += n;
        n = next_run(m, &gpa, end, &pa);
    }
    return rc;
}

/* `m`'s domain could not follow its second stage: every device of `m`
 * blocked again (detached first: none reaches a page while it is still
 * mapped), still `m`'s, the domain emptied. Released as usual later. */
static void block_all(struct vm *m)
{
    for (u32 i = 0; i < IOMMU_DEV_MAX; i++) {
        if (table[i].vm == m && table[i].attached) {
            iommu_arch_detach(table[i].dev);
            table[i].attached = false;
        }
    }
    iommu_arch_unmap_all(m);
    printk("[hv] IOMMU: VM%u: domain cannot follow its RAM, its devices are blocked\n",
           (unsigned)m->id);
}

/* The domain is the VM's RAM, mapped when its first device arrives (and
 * again after block_all): a static VM's configured window (mem_base ->
 * ram_pa), a post-launched VM's pages as its second stage maps them inside
 * its RAM window -- the Service VM gave them page by page through
 * HC_VM_MEM_REGION (ADR-0038), which iommu_vm_map / iommu_vm_unmap mirror
 * from then on. */
int iommu_assign(struct vm *m, u32 dev)
{
    return iommu_assign_group(m, dev, dev, dev);
}

int iommu_assign_group(struct vm *m, u32 dev, u32 lo, u32 hi)
{
    const struct vm_config *cfg = m->config;
    int slot = -1, rc = -1;
    bool fresh, dm;
    u64 iova, pa;

    if (!iommu_arch_present() || cfg == NULL)
        return -1;
    dm = cfg->load_order == VM_LOAD_POST_LAUNCHED;
    if (!dm && (cfg->mem_size == 0U || cfg->load_order != VM_LOAD_STATIC))
        return -1;
    spin_lock(&iommu_lock);
    for (u32 i = 0; i < IOMMU_DEV_MAX; i++) {
        if (table[i].vm != NULL && (table[i].dev == dev ||
                                    (table[i].vm != m && table[i].dev >= lo && table[i].dev <= hi)))
            goto out;
        if (table[i].vm == NULL && slot < 0)
            slot = (int)i;
    }
    if (slot < 0)
        goto out;
    fresh = !attached(m);
    /* Map before attach: the device never sees a half-built domain. */
    if (fresh && ((dm ? mirror(m, cfg->mem_base, cfg->mem_base + cfg->mem_size) :
                        iommu_arch_map(m, cfg->mem_base, cfg->ram_pa, cfg->mem_size)) != 0 ||
                  (iommu_arch_msi_window(&iova, &pa) && iommu_arch_map(m, iova, pa, 0x1000U) != 0))) {
        iommu_arch_unmap_all(m);
        goto out;
    }
    if (iommu_arch_attach(m, dev) != 0) {      /* dev stays blocked */
        if (fresh)
            iommu_arch_unmap_all(m);
        goto out;
    }
    table[slot].vm = m;
    table[slot].dev = dev;
    table[slot].attached = true;
    rc = 0;
out:
    spin_unlock(&iommu_lock);
    return rc;
}

/* [gpa, gpa + len) clipped to a post-launched `m`'s RAM window: false if
 * nothing of it is there, or `m` is static (its domain is its configured
 * RAM, not its second stage). */
static bool in_ram(const struct vm *m, u64 *gpa, u64 *end, u64 len)
{
    const struct vm_config *cfg = m->config;
    u64 lo = cfg->mem_base, hi = cfg->mem_base + cfg->mem_size;

    *end = *gpa + len;
    if (*gpa < lo)
        *gpa = lo;
    if (*end > hi)
        *end = hi;
    return cfg->load_order == VM_LOAD_POST_LAUNCHED && *gpa < *end;
}

void iommu_vm_map(struct vm *m, u64 gpa, u64 len)
{
    u64 end;

    if (!in_ram(m, &gpa, &end, len))
        return;
    spin_lock(&iommu_lock);
    if (attached(m) && mirror(m, gpa, end) != 0)
        block_all(m);
    spin_unlock(&iommu_lock);
}

void iommu_vm_unmap(struct vm *m, u64 gpa, u64 len)
{
    u64 end;

    if (!in_ram(m, &gpa, &end, len))
        return;
    spin_lock(&iommu_lock);
    if (attached(m) && iommu_arch_unmap(m, gpa, end - gpa) != 0)
        block_all(m);
    spin_unlock(&iommu_lock);
}

/* Detach before unmap: a device in flight never reaches a freed table. */
static void release_slot(u32 i)
{
    struct vm *m = table[i].vm;

    table[i].vm = NULL;
    /* A blocked one was detached, and its domain emptied, by block_all. */
    if (table[i].attached) {
        iommu_arch_detach(table[i].dev);
        if (!attached(m))       /* the domain's last user is gone */
            iommu_arch_unmap_all(m);
    }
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
