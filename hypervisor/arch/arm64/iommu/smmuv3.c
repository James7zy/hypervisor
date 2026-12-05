/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-028/ARM (ADR-0043): the SMMUv3 backend of the iommu_arch_* hooks.
 *
 * One SMMU, at the board's BOARD_SMMUV3_BASE, Stage 2 only (no context
 * descriptors). A linear stream table of 2^SMMU_SID_BITS entries, every
 * one aborting until iommu_arch_attach; a StreamID past the table is
 * terminated by the SMMU itself (C_BAD_STREAMID). Each VM with a device has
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
/* Tables and queues: inner and outer write-back, inner shareable. */
#define CR1_VALUE      ((1U << 0) | (1U << 2) | (3U << 4) | (1U << 6) | (1U << 8) | (3U << 10))
#define CR2_VALUE      ((1U << 1) | (1U << 2))     /* RECINVSID, PTM */
#define GBPA_ABORT     (1U << 20)
#define GBPA_UPDATE    (1U << 31)
#define GERROR_CMDQ    (1U << 0)
#define CONS_ERR(c)    (((c) >> 24) & 0x7FU)
#define Q_OVF          (1U << 31)          /* EVENTQ_PROD.OVFLG, _CONS.OVACKFLG */
#define BASE_RA        (1ULL << 62)

#define CMD_CFGI_STE        0x03ULL
#define CMD_CFGI_ALL        0x04ULL
#define CMD_TLBI_S12_VMALL  0x28ULL
#define CMD_TLBI_NSNH_ALL   0x30ULL
#define CMD_SYNC            0x46ULL        /* CS = 0: completion is CONS passing it */

#ifndef CONFIG_IOMMU_POOL_PAGES
#define CONFIG_IOMMU_POOL_PAGES 32
#endif

/* shortcut: a linear table for bus 0 only; a device behind a root port
 * (StreamID >= 256) is terminated by the SMMU (C_BAD_STREAMID), so stays
 * blocked. Switch to a two-level table when such a device is passed through. */
#define NSTE (1U << SMMU_SID_BITS)
static u64 strtab[NSTE][8] __attribute__((aligned(NSTE * 64U)));      /* 16 KB */
static u64 cmdq[(1U << SMMU_CMDQ_LOG2) * 2U] __attribute__((aligned(4096)));
static u64 evtq[(1U << SMMU_EVTQ_LOG2) * 4U] __attribute__((aligned(4096)));
static u64 pool_mem[CONFIG_IOMMU_POOL_PAGES][512] __attribute__((aligned(4096)));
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

static bool cr0_set(u32 v)
{
    wr(R_CR0, v);
    for (u32 spin = 0; spin < 1000000U; spin++)
        if (rd(R_CR0ACK) == v)
            return true;
    return false;
}

/*
 * shortcut: the event queue is polled at 100 Hz on pCPU0, as AMD-Vi's
 * event log. Take the SMMU's eventq interrupt when a board's devices fault
 * often enough to fill 128 entries in 10 ms.
 */
static void evt_drain(struct hv_timer *t)
{
    static bool ovf_told;
    static u32 others;                      /* throttled as iommu_fault is */
    u32 prod = rd(R_EVTQ_PROD);

    __asm__ volatile("dsb ld" ::: "memory");        /* PROD before the records */
    for (; !smmu_q_empty(prod, evt_cons, SMMU_EVTQ_LOG2);
         evt_cons = smmu_q_inc(evt_cons, SMMU_EVTQ_LOG2)) {
        struct smmu_event e;

        smmu_event_decode(&evtq[(evt_cons & ((1U << SMMU_EVTQ_LOG2) - 1U)) * 4U], &e);
        if (smmu_event_is_dma_fault(e.type))
            iommu_fault(e.sid, e.addr, e.write);
        else if (++others <= 8U || others % 1024U == 0U)
            printk("[hv] SMMUv3: event 0x%x StreamID 0x%x addr 0x%lx (event %u)\n",
                   (unsigned)e.type, (unsigned)e.sid, (unsigned long)e.addr, (unsigned)others);
    }
    if ((prod & Q_OVF) != (rd(R_EVTQ_CONS) & Q_OVF) && !ovf_told) {
        printk("[hv] SMMUv3: event queue overflowed; some faults were not reported\n");
        ovf_told = true;
    }
    wr(R_EVTQ_CONS, evt_cons | (prod & Q_OVF));     /* entries consumed, overflow acked */
    hv_timer_add(t, current_vcpu_id(), cpu_arch_now() + cpu_arch_timer_freq() / 100U);
}

void smmuv3_init(void)
{
    const char *why = smmu_idr_unusable(rd(R_IDR0), rd(R_IDR1), rd(R_IDR5));

    if (why == NULL && pg_pool_init(&pool, pool_mem, CONFIG_IOMMU_POOL_PAGES) != 0)
        why = "no table pool";
    if (why != NULL) {
        printk("[hv] SMMUv3 at 0x%lx: %s, no DMA passthrough\n",
               (unsigned long)BOARD_SMMUV3_BASE, why);
        return;
    }
    /* Firmware may have left it on: abort everything while it is off. */
    wr(R_GBPA, GBPA_ABORT | GBPA_UPDATE);
    for (u32 spin = 0; (rd(R_GBPA) & GBPA_UPDATE) != 0U && spin < 1000000U; spin++)
        ;
    if (!cr0_set(0))
        goto stuck;
    for (u32 i = 0; i < NSTE; i++)
        smmu_ste_abort(strtab[i]);
    wr(R_CR1, CR1_VALUE);
    wr(R_CR2, CR2_VALUE);
    wr64(R_STRTAB_BASE, phys(strtab) | BASE_RA);
    wr(R_STRTAB_CFG, SMMU_SID_BITS);        /* FMT linear, LOG2SIZE */
    wr64(R_CMDQ_BASE, phys(cmdq) | BASE_RA | SMMU_CMDQ_LOG2);
    wr(R_CMDQ_PROD, 0);
    wr(R_CMDQ_CONS, 0);
    wr64(R_EVTQ_BASE, phys(evtq) | BASE_RA | SMMU_EVTQ_LOG2);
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
    printk("[hv] SMMUv3 at 0x%lx: CR0 not acknowledged, no DMA passthrough\n",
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
    /* HV-061/ARM: the ITS doorbell is a register, not RAM (Linux maps its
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

int iommu_arch_attach(struct vm *m, u32 dev)
{
    u64 **r = &roots[m->id], e[8];

    if (!on || dev >= NSTE || (*r == NULL && (*r = pg_pool_alloc(&pool)) == NULL))
        return -1;
    smmu_ste_s2(e, *r, vmid(m));
    for (u32 i = 1; i < 8U; i++)            /* ignored while Config is abort */
        strtab[dev][i] = e[i];
    publish();
    strtab[dev][0] = e[0];                  /* translation switches on here */
    cmd(CMD_CFGI_STE | (u64)dev << 32, 1);  /* Leaf */
    sync();
    return 0;
}

void iommu_arch_detach(u32 dev)
{
    u64 e[8];

    smmu_ste_abort(e);
    strtab[dev][0] = e[0];                  /* Config abort: the rest is ignored */
    cmd(CMD_CFGI_STE | (u64)dev << 32, 1);
    sync();
    printk("[hv] SMMUv3: StreamID 0x%x detached, aborted again\n", (unsigned)dev);
}
