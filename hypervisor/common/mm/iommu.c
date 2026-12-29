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

static void fault_owned(u32 dev, u32 vmid);
static void fault_released(u32 dev);

#define IOMMU_PAGE 0x1000ULL

/* Under iommu_lock: the VM was given read-only RAM (iommu_vm_ram_ro).
 * shortcut: kept until the VM is destroyed, even if the page goes or is
 * writable again; ask the second stage when a device model does that and
 * then assigns a device. */
static bool ram_ro[NR_VMS];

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
    if (slot < 0 || ram_ro[m->id])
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
    fault_owned(dev, m->id);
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

bool iommu_vm_owns(const struct vm *m)
{
    bool any = false;

    spin_lock(&iommu_lock);
    for (u32 i = 0; i < IOMMU_DEV_MAX; i++) {
        any = any || (table[i].vm == m);
    }
    spin_unlock(&iommu_lock);
    return any;
}

void iommu_vm_ram_ro(const struct vm *m)
{
    spin_lock(&iommu_lock);
    ram_ro[m->id] = true;
    spin_unlock(&iommu_lock);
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
    fault_released(table[i].dev);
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
    ram_ro[m->id] = false;              /* its second stage is gone too */
    spin_unlock(&iommu_lock);
}

/*
 * A guest that owns a device can make it fault in a loop: printing every
 * fault would hold the console (and print_lock) against every pCPU. So
 * each requester's reports of a kind print the first IOMMU_FAULT_LOUD,
 * then one in 1024 with the total, on counts of its own: one VM's device
 * cannot silence another's. A requester ever assigned has two sets, one
 * while owned, one after its release (DMA that outlives the quiesce); they
 * start over only when a different VM takes it. The same VM taking it
 * again (a reboot, or a re-created DM VM with that id, maybe another
 * guest) goes on counting, so a reboot loop cannot reopen the flood, but
 * the next report of each kind after any assignment or release prints:
 * no guest is silent from its first fault, and a loop adds one line per
 * kind and turn. Requesters never assigned share one count per kind (any
 * RID can fault; one entry per RID would be 64 K). A record still queued
 * when the device changed hands is drained (100 Hz) on the new owner's
 * count: the RID is right, the owner may be the next one.
 * ponytail: IOMMU_FAULT_REQS = 2 * IOMMU_DEV_MAX requesters kept; when
 * full, the one released longest ago is forgotten (its faults then count
 * as never assigned). Grow it when a board hands many more devices around.
 */
#define IOMMU_FAULT_LOUD 8U
#define IOMMU_FAULT_REQS (2U * IOMMU_DEV_MAX)
#define OWNED    0U     /* a count set: while owned */
#define RELEASED 1U     /* after its release */

static struct fault_req {
    bool used;
    bool owned;
    u32 dev;
    u32 vm;             /* the last owner's id */
    u64 gone;           /* the release's order: the smallest is forgotten first */
    u32 n[2][IOMMU_FAULT_KINDS];
    bool again[2][IOMMU_FAULT_KINDS];   /* entered again: the next report prints */
} reqs[IOMMU_FAULT_REQS];
static u32 never[IOMMU_FAULT_KINDS];
static u64 releases;
_Static_assert(IOMMU_FAULT_REQS > IOMMU_DEV_MAX, "an owned requester always finds an entry");

static const char *const vm_names[] = { "VM0", "VM1", "VM2", "VM3", "VM4", "VM5", "VM6", "VM7" };
_Static_assert(NR_VMS <= sizeof(vm_names) / sizeof(vm_names[0]), "a name for each VM");

/* Under iommu_lock. */
static int req_of(u32 dev)
{
    for (u32 i = 0; i < IOMMU_FAULT_REQS; i++) {
        if (reqs[i].used && (reqs[i].dev == dev)) {
            return (int)i;
        }
    }
    return -1;
}

/* Under iommu_lock: `vmid` took `dev`. */
static void fault_owned(u32 dev, u32 vmid)
{
    int r = req_of(dev);

    if (r < 0) {
        /* a free entry, else the unowned one released longest ago */
        for (u32 i = 0; i < IOMMU_FAULT_REQS; i++) {
            if (!reqs[i].used) {
                r = (int)i;
                break;
            }
            if (!reqs[i].owned && ((r < 0) || (reqs[i].gone < reqs[r].gone))) {
                r = (int)i;
            }
        }
    }
    if (r < 0) {
        return;         /* never: more entries than owned devices */
    }
    if (!reqs[r].used || (reqs[r].dev != dev) || (reqs[r].vm != vmid)) {
        reqs[r] = (struct fault_req){ .used = true, .dev = dev, .vm = vmid };
    } else {
        for (u32 k = 0U; k < IOMMU_FAULT_KINDS; k++) {
            reqs[r].again[OWNED][k] = true;
        }
    }
    reqs[r].owned = true;
}

/* Under iommu_lock: `dev` given back. */
static void fault_released(u32 dev)
{
    int r = req_of(dev);

    if (r >= 0) {
        releases++;
        reqs[r].owned = false;
        reqs[r].gone = releases;
        for (u32 k = 0U; k < IOMMU_FAULT_KINDS; k++) {
            reqs[r].again[RELEASED][k] = true;
        }
    }
}

u32 iommu_fault_count(u32 dev, u32 kind, const char **who)
{
    u32 *count = &never[kind];
    bool *again = NULL;
    bool loud;
    u32 n;
    int r;

    *who = "unassigned";
    spin_lock(&iommu_lock);
    r = req_of(dev);
    if (r >= 0) {
        u32 set = reqs[r].owned ? OWNED : RELEASED;

        *who = reqs[r].owned ? vm_names[reqs[r].vm] : "released";
        count = &reqs[r].n[set][kind];
        again = &reqs[r].again[set][kind];
    }
    (*count)++;
    n = *count;
    loud = (n <= IOMMU_FAULT_LOUD) || ((n % 1024U) == 0U) || ((again != NULL) && *again);
    if (again != NULL) {
        *again = false;
    }
    spin_unlock(&iommu_lock);
    return loud ? n : 0U;
}

void iommu_fault(u32 dev, u64 addr, bool write)
{
    const char *who;
    u32 n = iommu_fault_count(dev, IOMMU_FAULT_DMA, &who);

    if (n != 0U) {
        printk("[hv] IOMMU: DMA blocked: dev 0x%x (%s) %s 0x%lx (fault %u)\n",
               (unsigned)dev, who, write ? "write" : "read", (unsigned long)addr, (unsigned)n);
    }
}
