/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <vm.h>
#include <board.h>
#include <printk.h>
#include <vm_config.h>   /* struct vm_config (vmid / ram_pa) */
#include <io_req.h>      /* the shared page registry */
#include <cpu.h>       /* cpu_arch_map_ram, cpu_arch_dcache_clean */
#include "s2_table.h"
#include "el2_mmu.h"     /* MAIR_EL2 slot layout (EL2's own stage 1) */
#include "stage2.h"
#include "stage2_build.h"
#include "fw_carveout.h"
#include <arch/sysreg.h>
#ifdef CONFIG_SVM_S2PERM
#include "s2perm_fixture.h"
#endif

/*
 * VTCR_EL2: T0SZ=25 (39-bit IPA), SL0=1 (L1 start), IRGN0/ORGN0=1 (WB RA-WA),
 * SH0=3 (Inner Shareable), TG0=0 (4KB granule), PS=2 (40-bit PA).
 * Bit 31 is RES1 per ARM DDI0487 VTCR_EL2 definition.
 */
#define VTCR_RES1   (1ULL  << 31)
#define VTCR_T0SZ   (25ULL << 0)
#define VTCR_SL0    (1ULL  << 6)
#define VTCR_IRGN0  (1ULL  << 8)
#define VTCR_ORGN0  (1ULL  << 10)
#define VTCR_SH0    (3ULL  << 12)
#define VTCR_TG0    (0ULL  << 14)
#define VTCR_PS     (2ULL  << 16)
#define VTCR_EL2_VALUE \
    (VTCR_RES1 | VTCR_T0SZ | VTCR_SL0 | VTCR_IRGN0 | VTCR_ORGN0 | VTCR_SH0 | VTCR_TG0 | VTCR_PS)

/* 4 KB table pages; each VM's L1 root is one of them too,
 * so destroy returns it. VTTBR_EL2[11:0] are reserved, so
 * pages must be 4 KB-aligned. A board that sets BOARD_S2_POOL_PA keeps
 * them out of the EL2 image, in a 2 MB block el2_mmu_init maps. */
#ifdef BOARD_S2_POOL_PA
_Static_assert((BOARD_S2_POOL_PA & 0x1FFFFFUL) == 0UL &&
               PG_POOL_PAGES * 4096UL <= 0x200000UL,
               "the pool is one 2 MB block");
static u64 *const s2_pool_mem = (u64 *)BOARD_S2_POOL_PA;

/* The block must stay out of every static VM's RAM (a guest writing its
 * own Stage-2 tables owns the machine). A post-launched VM's RAM comes
 * from the Service VM's (HC_VM_MEM_REGION), so this covers it too. */
static bool s2_pool_private(void)
{
    u64 lo = BOARD_S2_POOL_PA, hi = lo + PG_POOL_PAGES * 4096UL;

    for (u32 v = 0; v < (u32)NR_VMS; v++) {
        const struct vm_config *c = &vm_configs[v];

        if (c->mem_size != 0U && c->ram_pa < hi && lo < c->ram_pa + c->mem_size)
            return false;
    }
    return true;
}
#else
static u64 s2_pool_mem[PG_POOL_PAGES * 512] __attribute__((aligned(4096)));
#endif
static struct pg_pool s2_pool;
static bool s2_pool_ready;

/* One lock for all VMs: the table pool is shared, so two pCPUs mapping into
 * different VMs still allocate from the same bitmap. A VM may
 * also be built or torn down at run time, so build and teardown hold it. */
static struct spinlock s2_op_lock;

static int stage2_build_locked(struct vm *m, u64 *root);
static void stage2_flush_vmid(u64 vttbr);

int stage2_init(struct vm *m)
{
    u64 *root;
    int rc;

    if (!s2_pool_ready) {
#ifdef BOARD_S2_POOL_PA
        if (!s2_pool_private()) {
            printk("[hv] stage2: table pool overlaps a VM's RAM\n");
            return -1;
        }
#endif
        rc = pg_pool_init(&s2_pool, s2_pool_mem, PG_POOL_PAGES);
        if (rc != 0) {
            printk("[hv] stage2: table pool init failed (%d)\n", (int)rc);
            return rc;
        }
        s2_pool_ready = true;
        /* ponytail: FWB makes a guest's Non-cacheable mappings of its RAM
         * write-back, so a passed-through DMA master that issues
         * non-cacheable reads must be cache-coherent (KVM's VFIO asks the
         * same). Turn FWB off for a VM given a non-coherent device, once
         * an FWB core runs one. */
        if (cpu_has_s2fwb()) {
            stage2_fwb_attr = S2_FWB;
            printk("[hv] stage2: FEAT_S2FWB, guest RAM forced write-back\n");
        }
    }

    /*
     * MAIR_EL2 slots 0/1 = Device-nGnRE / Normal WB: the same two attributes
     * the descriptors below encode directly (D8.2.6 — a stage-2 walk never
     * reads MAIR_EL2). Written explicitly instead of trusting reset values,
     * in el2_mmu.c's slot order because EL2's own stage 1 does index it.
     */
    __asm__ volatile("msr mair_el2, %0\nisb" :: "r"((u64)MAIR_EL2_VALUE)
                     : "memory");

    spin_lock(&s2_op_lock);
    root = pg_pool_alloc(&s2_pool);
    if (root == NULL) {
        rc = S2_ENOMEM;
    } else {
        rc = stage2_build_locked(m, root);
        if (rc != 0) {
            /* Nothing of a failed build stays behind (it used to leak the
             * pages it had taken). */
            s2_teardown(root, &s2_pool);
            pg_pool_free(&s2_pool, root);
        } else {
            m->arch.s2_root = root;     /* its walkers read it under this lock */
        }
    }
    spin_unlock(&s2_op_lock);
    if (root == NULL)
        printk("[hv] stage2: VM%u has no root page\n", (unsigned)m->id);
    if (rc != 0)
        return rc;

    /* Every vCPU of the VM shares the same Stage-2 table / VMID. */
    u64 vttbr = ((u64)m->config->arch.vmid << 48) | (u64)(uintptr_t)root;
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        m->vcpu[i].arch.vttbr_el2 = vttbr;
    /* This VM's VMID, not the caller's: at run time create
     * runs on the Service VM's PE, and the slot's VMID may still be cached
     * from a destroyed incarnation. */
    stage2_flush_vmid(vttbr);
    return 0;
}

/* The tables of `m` under `root`, with s2_op_lock held. */
static int stage2_build_locked(struct vm *m, u64 *root)
{
    bool flush = false;
    int rc = stage2_build(root, &s2_pool, m->config);

    if (rc != 0) {
        /* Pool exhausted / a mapping changed shape: this VM cannot run.
         * Report it; the caller keeps the VM's vCPUs OFF (no pCPU halt). */
        printk("[hv] stage2: VM%u table build failed (%d)\n",
               (unsigned)m->id, (int)rc);
        return rc;
    }

#ifdef CONFIG_SVM_S2PERM
    rc = svm_s2perm_fixture(root, &s2_pool, m);
    if (rc != 0) {
        printk("[hv] s2perm fixture: VM%u rejected (%d)\n", (unsigned)m->id, rc);
        return rc;
    }
#endif

    /*
     * the Service VM's Stage-2 exposes every VM's io_req page in the
     * PL011 2 MB hole. Map after the fixture's check_table/check_leaves so the
     * existing device-layout equivalence check still sees the original shape.
     */
    if (m->id == 0) {
        for (u32 i = 0; i < (u32)NR_VMS; i++) {
            struct io_req_page *page = io_req_page_get(i);

            if (page == NULL) {
                printk("[hv] stage2: io_req page %u not registered\n",
                       (unsigned)i);
                return S2_EINVAL;
            }
            rc = s2_map(root, &s2_pool,
                        (u64)BOARD_IO_REQ_IPA + (u64)i * IO_REQ_PAGE_SIZE,
                        (u64)(uintptr_t)page, IO_REQ_PAGE_SIZE,
                        S2_ATTR_NORMAL_WB | S2_PROT_RW | S2_XN | stage2_fwb_attr,
                        &flush);
            if (rc != 0) {
                printk("[hv] stage2: io_req page %u map failed (%d)\n",
                       (unsigned)i, (int)rc);
                return rc;
            }
        }
        m->io_req_base_ipa = (u64)BOARD_IO_REQ_IPA;
    }
    return 0;
}

void stage2_activate(const struct vcpu *vcpu)
{
    /* dsb register 
     * Part D → Chapter D8 → D8.2 Translation process → D8.2.6 Translation table walk properties → 
     * “Ordering of memory accesses from translation table walks”
     * */
    asm volatile(
        "dsb ish\n"
        "msr vtcr_el2,  %0\n"
        "msr vttbr_el2, %1\n"
        "isb\n"
        :
        : "r"((u64)VTCR_EL2_VALUE), "r"(vcpu->arch.vttbr_el2)
        : "memory"
    );
}


/* ── dynamic per-VM Stage-2 maintenance ───────────────────────── */

/* Invalidate the target VM's translations from THIS PE. vmalls12e1is is
 * VMID-scoped, so VTTBR_EL2 must name it for the duration; the caller's
 * value is restored before returning. A speculative AT in the window may
 * leave entries made with the resident's stage 1 under the target's VMID:
 * unless the two are the same VM, the flush of the target's next load or
 * resume on this PE drops them before it runs here.
 * A55 2441007 / A76 4193800: a store on another PE through an entry this
 * drops may complete after the dsb, so a second broadcast TLBI and dsb
 * follow, as in KVM. Every caller today has the target's vCPUs parked or
 * never run before a page changes hands, so no store is in flight: the
 * pause ack's release, which stopped() reads, comes first. On RK3588 every
 * core is affected, and the issuing core's MIDR would not tell. */
static void stage2_flush_vmid(u64 vttbr)
{
    u64 cur;

    __asm__ volatile("mrs %0, vttbr_el2" : "=r"(cur));
    /* The isb makes the TLBI use the VMID just written: a dsb is not a
     * context synchronization event (Linux __tlb_switch_to_guest). */
    __asm__ volatile(
        "msr vttbr_el2, %0\n"
        "isb\n"
        "dsb ish\n"
        "tlbi vmalls12e1is\n"
        "dsb ish\n"
        "tlbi vale2is, xzr\n"
        "dsb ish\n"
        "isb\n"
        :: "r"(vttbr) : "memory");
    __asm__ volatile("msr vttbr_el2, %0\n\tisb" :: "r"(cur) : "memory");
}

int stage2_region_op(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 attr)
{
    bool flush = false;
    int rc = 0;

    /* s2_root read unlocked: only create and destroy change it, under the
     * target's lifecycle lock, which every caller holds or runs in the
     * VM's own live context. */
    if (m == NULL || !s2_pool_ready || m->arch.s2_root == NULL)
        return S2_EINVAL;
    if (len == 0U || (ipa & (S2_PAGE_SIZE - 1ULL)) != 0U ||
        (len & (S2_PAGE_SIZE - 1ULL)) != 0U ||
        ipa + len < ipa || ipa + len > (1ULL << 39))
        return S2_EINVAL;
    if (op == STAGE2_OP_MAP &&
        ((pa & (S2_PAGE_SIZE - 1ULL)) != 0U || pa + len < pa))
        return S2_EINVAL;
    /* The map callers' PAs are already some VM's checked RAM or a board
     * device; this refuses a new path or a board list that slips one. */
    if (op == STAGE2_OP_MAP && fw_carveout_hit(pa, len)) {
        printk("[hv] stage2: VM%u map of firmware memory 0x%lx refused\n",
               (unsigned)m->id, (unsigned long)pa);
        return S2_EINVAL;
    }

    if ((attr & S2_ATTR_MASK) == S2_ATTR_NORMAL_WB)
        attr |= stage2_fwb_attr;            /* MAP and PROTECT alike */
    spin_lock(&s2_op_lock);
    switch (op) {
    case STAGE2_OP_MAP:
        /* All or nothing (s2_map undoes its own leaves), and a run whose
         * IPA and PA share 2 MB alignment gets 2 MB blocks: fewer table
         * pages and TLB entries. A later UNMAP or PROTECT inside a block
         * splits it, which may need table pages (S2_ENOMEM). */
        rc = s2_map(m->arch.s2_root, &s2_pool, ipa, pa, len, attr, &flush);
        break;
    case STAGE2_OP_UNMAP:
        rc = s2_unmap(m->arch.s2_root, &s2_pool, ipa, len, &flush);
        break;
    case STAGE2_OP_PROTECT:
        rc = s2_protect(m->arch.s2_root, &s2_pool, ipa, len, attr, &flush);
        break;
    default:
        rc = S2_EINVAL;
        break;
    }
    /* Also on failure: a split that ran out of pages, or a map rolled
     * back, changed descriptors even though no translation changed. */
    if (flush)
        stage2_flush_vmid(m->vcpu[0].arch.vttbr_el2);
    spin_unlock(&s2_op_lock);
    return rc;
}

/* every table page of `m`, root included, back to the pool,
 * then its VMID's translations invalidated -- before the pages can be
 * handed out again (the lock is held throughout), and before the VMID runs
 * again, since it stays bound to the slot. */
void stage2_destroy(struct vm *m)
{
    spin_lock(&s2_op_lock);
    if (m->arch.s2_root != NULL) {
        s2_teardown(m->arch.s2_root, &s2_pool);
        pg_pool_free(&s2_pool, m->arch.s2_root);
        m->arch.s2_root = NULL;
        stage2_flush_vmid(m->vcpu[0].arch.vttbr_el2);
    }
    spin_unlock(&s2_op_lock);
}

u32 stage2_pool_pages(u32 *total)
{
    /* Lockless sampling: the shell calls this from the console IRQ, and
     * other pCPUs update the pool under their table lock. */
    bool ready = __atomic_load_n(&s2_pool_ready, __ATOMIC_RELAXED);

    *total = ready ? s2_pool.npages : 0U;
    return ready ? __atomic_load_n(&s2_pool.used, __ATOMIC_RELAXED) : 0U;
}

/* Under the table lock: destroy (and an unmap reclaiming a table) frees
 * pages this walk would otherwise follow after they are reused. */
int stage2_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    int rc = S2_EINVAL;

    if (m == NULL || pa == NULL || !s2_pool_ready)
        return S2_EINVAL;
    spin_lock(&s2_op_lock);
    if (m->arch.s2_root != NULL)
        rc = s2_lookup(m->arch.s2_root, gpa, pa);
    spin_unlock(&s2_op_lock);
    return rc;
}

u64 *stage2_page_take(void)
{
    u64 *pg;

    if (!s2_pool_ready)
        return NULL;
    spin_lock(&s2_op_lock);
    pg = pg_pool_alloc(&s2_pool);
    spin_unlock(&s2_op_lock);
    return pg;
}

int stage2_ram_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    int rc = S2_EINVAL;

    if (m == NULL || pa == NULL || !s2_pool_ready)
        return S2_EINVAL;
    spin_lock(&s2_op_lock);
    if (m->arch.s2_root != NULL)
        rc = s2_lookup_ram(m->arch.s2_root, gpa, pa);
    spin_unlock(&s2_op_lock);
    return rc;
}

/* One Normal-WB run (at most 2 MB, see stage2_clean_ram), cleaned +
 * invalidated to PoC through this pCPU's RAM window. */
static void flush_run(u64 pa, u64 len, void *arg)
{
    u64 *done = arg;
    void *va = cpu_arch_map_ram((uintptr_t)pa, (size_t)len);

    if (va == NULL) {
        printk("[hv] stage2: clean 0x%lx +0x%lx: no RAM window\n",
               (unsigned long)pa, (unsigned long)len);
        return;
    }
    cpu_arch_dcache_clean(va, (size_t)len);
    cpu_arch_unmap_ram(va, (size_t)len);
    *done += len;
}

u64 stage2_clean_ram(struct vm *m, u64 ipa, u64 *done)
{
    u64 start = *done;

    /* FWB: every RAM leaf is forced write-back, so a guest with its
     * caches off still sees what EL2 and the caches hold (KVM's stage2
     * flush is a no-op there too). */
    if (stage2_fwb_attr != 0U)
        return 0;

    /* The table lock is shared by every VM (MSI injection and DM memory
     * ops take it too), so it is held for one 2 MB of IPA at a time. One
     * call cleans at most that much RAM: the trap returns to the guest
     * between calls, so EL2's interrupts (the tick, kicks, pauses) get in. */
    while (ipa < S2_IPA_LIMIT && *done == start) {
        spin_lock(&s2_op_lock);
        ipa = m->arch.s2_root == NULL ? S2_IPA_LIMIT :
              s2_walk_wb(m->arch.s2_root, ipa, S2_L2_BLOCK, flush_run, done);
        spin_unlock(&s2_op_lock);
    }
    return ipa < S2_IPA_LIMIT ? ipa : 0;
}
