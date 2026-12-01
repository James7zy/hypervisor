/* SPDX-License-Identifier: BSD-3-Clause */
#include <types.h>
#include <vm.h>
#include <board.h>
#include <printk.h>
#include <vm_config.h>   /* struct vm_config (vmid / ram_pa) */
#include <io_req.h>      /* HV-025b: the shared page registry */
#include "s2_table.h"
#include "el2_mmu.h"     /* MAIR_EL2 slot layout (EL2's own stage 1) */
#include "stage2.h"
#include "stage2_build.h"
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

/* 4 KB table pages (HV-011 G1) and one L1 root per VM. VTTBR_EL2[11:0] are
 * reserved, so both must be 4 KB-aligned. */
static u64 s2_pool_mem[PG_POOL_PAGES * 512] __attribute__((aligned(4096)));
static struct pg_pool s2_pool;
static bool s2_pool_ready;
static u64 s2_root[NR_VMS][512] __attribute__((aligned(4096)));

int stage2_init(struct vm *m)
{
    u64 *root = s2_root[m->id];
    bool flush = false;
    int rc;

    if (!s2_pool_ready) {
        rc = pg_pool_init(&s2_pool, s2_pool_mem, PG_POOL_PAGES);
        if (rc != 0) {
            printk("[hv] stage2: table pool init failed (%d)\n", (int)rc);
            return rc;
        }
        s2_pool_ready = true;
    }

    /*
     * MAIR_EL2 slots 0/1 = Device-nGnRE / Normal WB: the same two attributes
     * the descriptors below encode directly (D8.2.6 — a stage-2 walk never
     * reads MAIR_EL2). Written explicitly instead of trusting reset values,
     * in el2_mmu.c's slot order because EL2's own stage 1 does index it.
     */
    __asm__ volatile("msr mair_el2, %0\nisb" :: "r"((u64)MAIR_EL2_VALUE)
                     : "memory");

    rc = stage2_build(root, &s2_pool, m->config);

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
     * HV-025b: the Service VM's Stage-2 exposes every VM's io_req page in the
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
                        S2_ATTR_NORMAL_WB | S2_PROT_RW | S2_XN, &flush);
            if (rc != 0) {
                printk("[hv] stage2: io_req page %u map failed (%d)\n",
                       (unsigned)i, (int)rc);
                return rc;
            }
        }
        m->io_req_base_ipa = (u64)BOARD_IO_REQ_IPA;
    }

    stage2_flush_vm();

    /* Every vCPU of the VM shares the same Stage-2 table / VMID. */
    u64 vttbr = ((u64)m->config->arch.vmid << 48) | (u64)(uintptr_t)root;
    for (u32 i = 0; i < VCPUS_PER_VM; i++)
        m->vcpu[i].arch.vttbr_el2 = vttbr;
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

void stage2_flush_vm(void)
{
    /*
     * Invalidate stage-1/stage-2 translations for the current VMID, not all
     * VMIDs. Runtime callers must establish the target VTTBR context and
     * synchronization; the startup call does not validate that protocol.
     * The leading dsb publishes table writes before invalidation.
     */
    asm volatile(
        "dsb ish\n"
        "tlbi vmalls12e1is\n"
        "dsb ish\n"
        "isb\n"
        :
        :
        : "memory"
    );
}

/* ── HSM-004: dynamic per-VM Stage-2 maintenance ───────────────────────── */

/* One lock for all VMs: the table pool is shared, so two pCPUs mapping into
 * different VMs still allocate from the same bitmap. */
static struct spinlock s2_op_lock;

/* Invalidate the target VM's translations from THIS PE. vmalls12e1is is
 * VMID-scoped, so VTTBR_EL2 must name it for the duration; the caller's
 * value is restored before returning (EL2 never walks stage 1/2 itself). */
static void stage2_flush_vmid(u64 vttbr)
{
    u64 cur;

    __asm__ volatile("mrs %0, vttbr_el2" : "=r"(cur));
    __asm__ volatile(
        "msr vttbr_el2, %0\n"
        "dsb ish\n"
        "tlbi vmalls12e1is\n"
        "dsb ish\n"
        "isb\n"
        :: "r"(vttbr) : "memory");
    __asm__ volatile("msr vttbr_el2, %0\n\tisb" :: "r"(cur) : "memory");
}

/* Undo a partially applied map: pages from `ipa` up to `end` that this call
 * mapped. Failure here means the tables are inconsistent; report it rather
 * than pretending the operation is atomic. */
static int stage2_rollback(struct vm *m, u64 ipa, u64 end)
{
    bool flush = false;

    if (ipa == end)
        return 0;
    if (s2_unmap(s2_root[m->id], &s2_pool, ipa, end - ipa, &flush) != 0) {
        printk("[hv] stage2: rollback VM%u 0x%lx..0x%lx failed\n",
               (unsigned)m->id, (unsigned long)ipa, (unsigned long)end);
        return S2_ENOMEM;
    }
    return 0;
}

int stage2_region_op(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 attr)
{
    bool flush = false;
    int rc = 0;

    if (m == NULL || !s2_pool_ready)
        return S2_EINVAL;
    if (len == 0U || (ipa & (S2_PAGE_SIZE - 1ULL)) != 0U ||
        (len & (S2_PAGE_SIZE - 1ULL)) != 0U ||
        ipa + len < ipa || ipa + len > (1ULL << 39))
        return S2_EINVAL;
    if (op == STAGE2_OP_MAP &&
        ((pa & (S2_PAGE_SIZE - 1ULL)) != 0U || pa + len < pa))
        return S2_EINVAL;

    spin_lock(&s2_op_lock);
    switch (op) {
    case STAGE2_OP_MAP:
        /* Page granularity: this API must know exactly how far it got for
         * the rollback. Block mappings stay a build-time optimisation.
         * ponytail: a 4 KB-per-page dynamic map; switch to block-granular
         * mapping when a consumer maps regions large enough to care. */
        for (u64 off = 0; off < len; off += S2_PAGE_SIZE) {
            rc = s2_map(s2_root[m->id], &s2_pool, ipa + off, pa + off,
                        S2_PAGE_SIZE, attr, &flush);
            if (rc != 0) {
                (void)stage2_rollback(m, ipa, ipa + off);
                break;
            }
        }
        break;
    case STAGE2_OP_UNMAP:
        rc = s2_unmap(s2_root[m->id], &s2_pool, ipa, len, &flush);
        break;
    case STAGE2_OP_PROTECT:
        rc = s2_protect(s2_root[m->id], &s2_pool, ipa, len, attr, &flush);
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

int stage2_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    if (m == NULL || pa == NULL || !s2_pool_ready)
        return S2_EINVAL;
    return s2_lookup(s2_root[m->id], gpa, pa);
}
