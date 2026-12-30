/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * ADR-0043: the SMMUv3 backend of the iommu_arch_* hooks.
 *
 * One SMMU, at the board's BOARD_SMMUV3_BASE, Stage 2 only (no context
 * descriptors). A two-level stream table over 16-bit StreamIDs
 * (= BDF, any bus): every L1 descriptor invalid -- the SMMU terminates the
 * StreamIDs under it -- until iommu_arch_attach gives the first of its 64
 * StreamIDs a device; that L2 page (from the pool, kept from then on)
 * starts with every STE aborting. Each VM with a device has
 * one domain: a Stage-2 table in the CPU's format (s2_table.c) from this
 * file's own pool, S2VMID = VM id + 1 (the SMMU's VMIDs are its own, not
 * VTTBR_EL2's). Commands are issued only from init and the hooks, which
 * iommu.c serializes under its table lock, and each batch ends with a
 * CMD_SYNC that is waited for, so the 256-entry queue never fills.
 */
#include <types.h>
#include <printk.h>
#include <iommu.h>
#include <vm.h>
#include <vm_config.h>
#include <cpu.h>
#include <percpu.h>
#include <pgpool.h>
#include <hv_timer.h>
#include <board.h>
#include "../mmu/s2_table.h"
#include "smmuv3_tbl.h"

#define R_IDR0         0x00000U
#define R_IDR1         0x00004U
#define R_IDR5         0x00014U
#define R_CR0          0x00020U
#define R_CR0ACK       0x00024U
#define R_CR1          0x00028U
#define R_CR2          0x0002CU
#define R_GBPA         0x00044U
#define R_GERROR       0x00060U
#define R_GERRORN      0x00064U
#define R_STRTAB_BASE  0x00080U
#define R_STRTAB_CFG   0x00088U
#define R_CMDQ_BASE    0x00090U
#define R_CMDQ_PROD    0x00098U
#define R_CMDQ_CONS    0x0009CU
#define R_EVTQ_BASE    0x000A0U
#define R_EVTQ_PROD    0x100A8U            /* page 1 */
#define R_EVTQ_CONS    0x100ACU

#define CR0_SMMUEN     (1U << 0)
#define CR0_EVTQEN     (1U << 2)
#define CR0_CMDQEN     (1U << 3)
/* Tables and queues: non-cacheable, outer shareable (their block is
 * non-cacheable at EL2: RK3588's SMMU does not snoop, IDR0.COHACC 0). */
#define CR1_VALUE      ((2U << 4) | (2U << 10))
#define CR2_VALUE      ((1U << 1) | (1U << 2))     /* RECINVSID, PTM */
#define GBPA_ABORT     (1U << 20)
#define GBPA_UPDATE    (1U << 31)
#define GERROR_CMDQ    (1U << 0)
#define CONS_ERR(c)    (((c) >> 24) & 0x7FU)
#define Q_OVF          (1U << 31)          /* EVENTQ_PROD.OVFLG, _CONS.OVACKFLG */

#define CMD_CFGI_STE        0x03ULL
#define STRTAB_2LVL         (1U << 16)     /* STRTAB_BASE_CFG.FMT */
#define CMD_CFGI_ALL        0x04ULL
#define CMD_TLBI_S12_VMALL  0x28ULL
#define CMD_TLBI_NSNH_ALL   0x30ULL
#define CMD_SYNC            0x46ULL        /* CS = 0: completion is CONS passing it */

#ifndef CONFIG_IOMMU_POOL_PAGES
#define CONFIG_IOMMU_POOL_PAGES 32
#endif

#define NL1 (1U << (SMMU_SID_MAX - SMMU_SPLIT))
/* Everything the SMMU walks, in the board's 2 MB block (non-cacheable at
 * EL2, el2_mmu.c), laid out from its base: l1 first, 8 KB-aligned there. */
struct smmu_mem {
    u64 l1[NL1];                                    /* 8 KB */
    u64 cmdq[(1U << SMMU_CMDQ_LOG2) * 2U];          /* 4 KB */
    u64 evtq[(1U << SMMU_EVTQ_LOG2) * 4U];          /* 4 KB */
    u64 pool[CONFIG_IOMMU_POOL_PAGES][512];
};
_Static_assert(sizeof(struct smmu_mem) <= 0x200000U, "the SMMU tables fit their 2 MB block");
_Static_assert(CONFIG_IOMMU_POOL_PAGES <= PG_POOL_PAGES, "pg_pool_init takes the pool");
_Static_assert((BOARD_SMMU_MEM_PA & 0x1FFFFFUL) == 0UL, "the block is 2 MB aligned");
static struct smmu_mem *const mem = (struct smmu_mem *)BOARD_SMMU_MEM_PA;
static u64 *const l1 = mem->l1;
static u64 *const cmdq = mem->cmdq;
static u64 *const evtq = mem->evtq;
static u32 sid_bits;
static struct pg_pool pool;
static u64 *roots[NR_VMS];
static volatile u8 *const mmio = (volatile u8 *)BOARD_SMMUV3_BASE;
static bool on;
static u32 cmd_prod, evt_cons;
static struct hv_timer evt_poll;

static u64  phys(const void *p)    { return (u64)(uintptr_t)p; }
static u32  rd(u32 r)              { return *(volatile u32 *)(mmio + r); }
static void wr(u32 r, u32 v)       { *(volatile u32 *)(mmio + r) = v; }
static void wr64(u32 r, u64 v)     { *(volatile u64 *)(mmio + r) = v; }
static u16  vmid(const struct vm *m) { return (u16)(m->id + 1U); }
/* Table and queue writes reach the SMMU before the register write after. */
static void publish(void)          { __asm__ volatile("dsb st" ::: "memory"); }

static void cmd(u64 a, u64 b)
{
    u32 i = (cmd_prod & ((1U << SMMU_CMDQ_LOG2) - 1U)) * 2U;

    cmdq[i] = a;
    cmdq[i + 1U] = b;
    cmd_prod = smmu_q_inc(cmd_prod, SMMU_CMDQ_LOG2);
    publish();
    wr(R_CMDQ_PROD, cmd_prod);
}

/* Every command before this one has taken effect. A failed or endless wait
 * halts the host: returning would let a caller free a domain's tables
 * while the SMMU may still walk them (as amd_iommu.c's sync). */
static void sync(void)
{
    cmd(CMD_SYNC, 0);
    for (u32 spin = 0; ; spin++) {
        u32 cons = rd(R_CMDQ_CONS);

        if (smmu_q_empty(cmd_prod, cons, SMMU_CMDQ_LOG2))
            return;
        if (spin == 100000000U || CONS_ERR(cons) != 0U ||
            ((rd(R_GERROR) ^ rd(R_GERRORN)) & GERROR_CMDQ) != 0U) {
            printk("[hv] BUG: SMMUv3: CMD_SYNC never completed (CMDQ_CONS 0x%x, GERROR 0x%x), halting\n",
                   (unsigned)cons, (unsigned)rd(R_GERROR));
            cpu_arch_halt();
        }
    }
}

/* Register `r` reads `v` under `mask` within a million reads. */
static bool settles(u32 r, u32 mask, u32 v)
{
    for (u32 spin = 0; spin < 1000000U; spin++)
        if ((rd(r) & mask) == v)
            return true;
    return false;
}

static bool cr0_set(u32 v)
{
    wr(R_CR0, v);
    return settles(R_CR0ACK, ~0U, v);
}

/* DMA is aborted while SMMUEN is 0. GBPA takes no write during an update. */
static bool gbpa_abort(void)
{
    if (!settles(R_GBPA, GBPA_UPDATE, 0))
        return false;
    wr(R_GBPA, GBPA_ABORT | GBPA_UPDATE);
    return settles(R_GBPA, GBPA_UPDATE, 0);
}

/*
 * shortcut: the event queue is polled at 100 Hz on pCPU0, as AMD-Vi's
 * event log. Take the SMMU's eventq interrupt when a board's devices fault
 * often enough to fill 128 entries in 10 ms.
 */
static void evt_drain(struct hv_timer *t)
{
    static bool ovf_told;
    u32 prod = rd(R_EVTQ_PROD);

    __asm__ volatile("dsb ld" ::: "memory");        /* PROD before the records */
    for (; !smmu_q_empty(prod, evt_cons, SMMU_EVTQ_LOG2);
         evt_cons = smmu_q_inc(evt_cons, SMMU_EVTQ_LOG2)) {
        struct smmu_event e;

        smmu_event_decode(&evtq[(evt_cons & ((1U << SMMU_EVTQ_LOG2) - 1U)) * 4U], &e);
        if (smmu_event_is_dma_fault(e.type)) {
            iommu_fault(e.sid, e.addr, e.write);
        } else {
            const char *who;
            u32 n = iommu_fault_count(e.sid, IOMMU_FAULT_OTHER, &who);

            if (n != 0U)
                printk("[hv] SMMUv3: event 0x%x StreamID 0x%x addr 0x%lx (%s, event %u)\n",
                       (unsigned)e.type, (unsigned)e.sid, (unsigned long)e.addr, who, (unsigned)n);
        }
    }
    if ((prod & Q_OVF) != (rd(R_EVTQ_CONS) & Q_OVF) && !ovf_told) {
        printk("[hv] SMMUv3: event queue overflowed; some faults were not reported\n");
        ovf_told = true;
    }
    __asm__ volatile("dsb ld" ::: "memory");        /* the records before CONS frees them */
    wr(R_EVTQ_CONS, evt_cons | (prod & Q_OVF));     /* entries consumed, overflow acked */
    hv_timer_add(t, current_vcpu_id(), cpu_arch_now() + cpu_arch_timer_freq() / 100U);
}

/* The block must stay out of every static VM's RAM: a guest writing the
 * SMMU's tables owns DMA (as gic_its.c's tables_private). */
static bool tables_private(void)
{
    u64 lo = BOARD_SMMU_MEM_PA, hi = lo + sizeof(struct smmu_mem);

    for (u32 v = 0; v < (u32)NR_VMS; v++) {
        const struct vm_config *c = &vm_configs[v];

        if (c->mem_size != 0U && c->ram_pa < hi && lo < c->ram_pa + c->mem_size)
            return false;
    }
    return true;
}

void smmuv3_init(void)
{
    const char *why = smmu_idr_unusable(rd(R_IDR0), rd(R_IDR1), rd(R_IDR5));

    if (why == NULL && !tables_private())
        why = "tables overlap a VM's RAM";
    if (why == NULL && pg_pool_init(&pool, mem->pool[0], CONFIG_IOMMU_POOL_PAGES) != 0)
        why = "no table pool";
    if (why != NULL) {
        printk("[hv] SMMUv3 at 0x%lx: %s, no DMA passthrough\n",
               (unsigned long)BOARD_SMMUV3_BASE, why);
        return;
    }
    /* Firmware may have left it on: abort everything while it is off. */
    if (!gbpa_abort() || !cr0_set(0))
        goto stuck;
    sid_bits = smmu_sid_bits(rd(R_IDR1));
    for (u32 i = 0; i < NL1; i++)
        l1[i] = 0;
    wr(R_CR1, CR1_VALUE);
    wr(R_CR2, CR2_VALUE);
    wr64(R_STRTAB_BASE, phys(l1));
    wr(R_STRTAB_CFG, STRTAB_2LVL | SMMU_SPLIT << 6 | sid_bits);  /* SPLIT, LOG2SIZE */
    wr64(R_CMDQ_BASE, phys(cmdq) | SMMU_CMDQ_LOG2);
    wr(R_CMDQ_PROD, 0);
    wr(R_CMDQ_CONS, 0);
    wr64(R_EVTQ_BASE, phys(evtq) | SMMU_EVTQ_LOG2);
    wr(R_EVTQ_PROD, 0);
    wr(R_EVTQ_CONS, 0);
    publish();
    if (!cr0_set(CR0_CMDQEN))
        goto stuck;
    /* Firmware may have left configuration and translations cached. */
    cmd(CMD_CFGI_ALL, 31);
    cmd(CMD_TLBI_NSNH_ALL, 0);
    sync();
    if (!cr0_set(CR0_CMDQEN | CR0_EVTQEN) || !cr0_set(CR0_CMDQEN | CR0_EVTQEN | CR0_SMMUEN))
        goto stuck;
    on = true;
    evt_poll = HV_TIMER_INIT(evt_drain);
    hv_timer_add(&evt_poll, current_vcpu_id(), cpu_arch_now() + cpu_arch_timer_freq() / 100U);
    printk("arm64: SMMUv3 at 0x%lx: on, Stage 2, every StreamID aborted\n",
           (unsigned long)BOARD_SMMUV3_BASE);
    return;
stuck:
    printk("[hv] SMMUv3 at 0x%lx: GBPA or CR0 not acknowledged, no DMA passthrough, "
           "unassigned devices not restricted\n",
           (unsigned long)BOARD_SMMUV3_BASE);
}

bool iommu_arch_present(void)
{
    return on;
}

/* Invalidate what the SMMU cached of `m`'s domain once its table changed. */
static void tlbi(const struct vm *m, bool flush)
{
    if (flush) {
        cmd(CMD_TLBI_S12_VMALL | (u64)vmid(m) << 32, 0);
        sync();
    }
}

int iommu_arch_map(struct vm *m, u64 gpa, u64 pa, u64 len)
{
    u64 **r = &roots[m->id];
    bool flush = false;
    u64 wi, wp;
    /* the ITS doorbell is a register, not RAM (Linux maps its
     * MSI page IOMMU_MMIO too). */
    u32 attr = iommu_arch_msi_window(&wi, &wp) && pa == wp ? S2_ATTR_DEVICE_nGnRE
                                                           : S2_ATTR_NORMAL_WB;
    int rc;

    if (!on || (*r == NULL && (*r = pg_pool_alloc(&pool)) == NULL))
        return -1;
    rc = s2_map(*r, &pool, gpa, pa, len, attr | S2_PROT_RW | S2_XN, &flush);
    tlbi(m, flush);             /* a device may be attached (MEM_REGION) */
    return rc == 0 ? 0 : -1;
}

int iommu_arch_unmap(struct vm *m, u64 gpa, u64 len)
{
    u64 *r = roots[m->id];
    bool flush = false;
    int rc = r != NULL ? s2_unmap(r, &pool, gpa, len, &flush) : -1;

    tlbi(m, flush);             /* a split may have changed it, even on failure */
    return rc == 0 ? 0 : -1;
}

void iommu_arch_unmap_all(struct vm *m)
{
    u64 *r = roots[m->id];

    if (r == NULL)
        return;
    cmd(CMD_TLBI_S12_VMALL | (u64)vmid(m) << 32, 0);
    sync();
    s2_teardown(r, &pool);
    pg_pool_free(&pool, r);
    roots[m->id] = NULL;
}

/* `dev`'s STE, NULL if its L1 descriptor is invalid. The L2 page's PA is
 * its EL2 address (identity map), as the Stage-2 roots'. */
static u64 *ste_of(u32 dev)
{
    u64 d = l1[dev >> SMMU_SPLIT] & 0x000FFFFFFFFFFFC0ULL;

    return d == 0U ? NULL : (u64 *)(uintptr_t)d + (dev & ((1U << SMMU_SPLIT) - 1U)) * 8U;
}

/* Give `dev`'s L1 descriptor an L2 page, every STE aborting; -1 if the
 * pool is empty. */
static int l2_add(u32 dev)
{
    u64 *t = pg_pool_alloc(&pool);

    if (t == NULL)
        return -1;
    for (u32 i = 0; i < (1U << SMMU_SPLIT); i++)
        smmu_ste_abort(t + i * 8U);
    publish();
    l1[dev >> SMMU_SPLIT] = smmu_l1_desc(t);
    cmd(CMD_CFGI_ALL, 31);                  /* the invalid descriptor may be cached */
    sync();
    return 0;
}

/* The SMMU has dropped what it cached of `dev`'s STE. */
static void ste_sync(u32 dev)
{
    cmd(CMD_CFGI_STE | (u64)dev << 32, 1);  /* Leaf */
    sync();
}

int iommu_arch_attach(struct vm *m, u32 dev)
{
    u64 **r = &roots[m->id], e[8], *ste;

    if (!on || dev >= (1U << sid_bits) || (*r == NULL && (*r = pg_pool_alloc(&pool)) == NULL) ||
        (ste_of(dev) == NULL && l2_add(dev) != 0))
        return -1;
    ste = ste_of(dev);
    smmu_ste_s2(e, *r, vmid(m));
    for (u32 i = 1; i < 8U; i++)            /* ignored while Config is abort */
        ste[i] = e[i];
    ste_sync(dev);                          /* no old word is left to meet the new word 0 */
    ste[0] = e[0];                          /* translation switches on here */
    ste_sync(dev);
    return 0;
}

void iommu_arch_detach(u32 dev)
{
    u64 e[8], *ste = ste_of(dev);

    if (ste == NULL)
        return;                             /* never attached */
    smmu_ste_abort(e);
    ste[0] = e[0];                          /* Config abort: the rest is ignored */
    ste_sync(dev);
    printk("[hv] SMMUv3: StreamID 0x%x detached, aborted again\n", (unsigned)dev);
}
