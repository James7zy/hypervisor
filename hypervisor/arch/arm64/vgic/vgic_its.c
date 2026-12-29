/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * virtual ITS for the VMs the device model launches (spec
 * docs/superpowers/specs/2026-12-04-hv021-vits-lpi-design.md). After Xen's
 * vgic-v3-its.c: the guest's Device table (BASER0), Collection table
 * (BASER1) and ITTs are its own memory, read and written here an 8-byte
 * entry at a time:
 *   Device entry (DeviceID):   [63] valid, [51:8] ITT address, [4:0] EventID bits - 1
 *   Collection entry (ICID):   [63] valid, [15:0] vCPU (PTA = 0: RDbase is it)
 *   ITT entry (EventID):       [63] valid, [47:32] ICID, [31:0] LPI INTID
 * Commands MAPD, MAPC, MAPTI, MAPI, MOVI, INT, CLEAR, INV, INVALL, SYNC and
 * DISCARD are done synchronously when CWRITER moves; any other, or one
 * whose tables do not check out, is skipped and counted (cmd_err) -- no
 * stall. The LPI
 * configuration (priority, enable) is cached per VM at INV / INVALL /
 * EnableLPIs, as hardware may; pending LPIs join the vGIC's pending sets.
 */
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <cpu.h>
#include <spinlock.h>
#include <mmio.h>
#include <board.h>
#include <vgic.h>
#include <ptdev.h>
#include <sched.h>
#include "vgic_its.h"
#include "vgic_v3_mmio.h"

#define GITS_CTLR     0x0000U
#define GITS_TYPER    0x0008U
#define GITS_CBASER   0x0080U
#define GITS_CWRITER  0x0088U
#define GITS_CREADR   0x0090U
#define GITS_BASER0   0x0100U
#define GITS_BASER1   0x0108U
#define GITS_PIDR2    0xFFE8U

#define GITS_CTLR_ENABLED   1U
#define GITS_CTLR_QUIESCENT (1ULL << 31)
/* Physical; ITT entry 8 bytes; 16 EventID bits; Devbits as VITS_DEVIDS;
 * PTA = 0, HCC = 0, CIL = 0 (16-bit ICIDs, the Collection table in memory). */
#define GITS_TYPER_VAL (1ULL | (7ULL << 4) | (15ULL << 8) | (7ULL << 13))
#define VITS_EVENT_BITS 16U

#define VALID          (1ULL << 63)
#define ADDR_51_12     0x000FFFFFFFFFF000ULL
#define ADDR_51_8      0x000FFFFFFFFFFF00ULL
#define BASER_TYPE_DEV  (1ULL << 56)
#define BASER_TYPE_COLL (4ULL << 56)
#define BASER_ESZ8      (7ULL << 48)
#define BASER_RO        ((7ULL << 56) | (0x1FULL << 48))
#define BASER_INDIRECT  (1ULL << 62)

#define CMD_MOVI    0x01U
#define CMD_INT     0x03U
#define CMD_CLEAR   0x04U
#define CMD_SYNC    0x05U
#define CMD_MAPD    0x08U
#define CMD_MAPC    0x09U
#define CMD_MAPTI   0x0AU
#define CMD_MAPI    0x0BU
#define CMD_INV     0x0CU
#define CMD_INVALL  0x0DU
#define CMD_DISCARD 0x0FU

/* and a static VM given a PCI function, for its MSIs. */
bool vits_present(const struct vm *m)
{
    return m->config != NULL && (m->config->load_order == VM_LOAD_POST_LAUNCHED ||
                                 m->config->arch.pt_bdf[0] != 0U);
}

/* The one way to guest memory: the 8-byte word at `gpa`, read or written.
 * It must be aligned (so it never crosses a page), inside the VM's RAM
 * window, mapped by its Stage-2 -- and backed, as every post-launched VM's
 * RAM is, by Service VM pages (data_abort.c's guest_insn_fetch, the bound
 * HC_VM_MEM_REGION MAP puts on the pages it accepts), or by a static VM's
 * own RAM. Anything else -- a BAR the DM backs, a device, another VM's
 * RAM -- is refused. */
static bool its_mem(struct vm *m, u64 gpa, u64 *val, bool write)
{
    const struct vm_config *c = m->config;
    const struct vm_config *src = c->load_order == VM_LOAD_POST_LAUNCHED ? &vm_configs[0] : c;
    u64 pa;
    u64 *p;

    if ((gpa & 7ULL) != 0ULL || gpa < c->mem_base || gpa - c->mem_base >= c->mem_size ||
        vm_arch_gpa2hpa(m, gpa, &pa) != 0 ||
        pa < src->ram_pa || pa - src->ram_pa >= src->mem_size ||
        (p = cpu_arch_map_ram((uintptr_t)pa, 8U)) == NULL)
        return false;
    if (write)
        __atomic_store_n(p, *val, __ATOMIC_RELAXED);
    else
        *val = __atomic_load_n(p, __ATOMIC_RELAXED);
    cpu_arch_unmap_ram(p, 8U);
    return true;
}

/* Page size and guest address of a GITS_BASER<n> table. */
static u64 baser_psz(u64 b)
{
    u64 f = (b >> 8) & 3ULL;

    return f == 0ULL ? 0x1000ULL : f == 1ULL ? 0x4000ULL : 0x10000ULL;
}

/* Entry `idx` (8 bytes) of a valid flat table, inside its Size pages. */
static bool table_entry(u64 b, u64 idx, u64 *gpa)
{
    u64 psz = baser_psz(b);
    u64 base = b & 0x0000FFFFFFFFF000ULL & ~(psz - 1ULL);

    if (psz == 0x10000ULL)
        base |= ((b >> 12) & 0xFULL) << 48;          /* PA[51:48] */
    if ((b & VALID) == 0ULL || idx >= ((b & 0xFFULL) + 1ULL) * psz / 8ULL)
        return false;
    *gpa = base + idx * 8ULL;
    return true;
}

static bool lpi_ok(u64 intid)
{
    return intid >= VGIC_LPI_BASE && intid < VGIC_LPI_BASE + VGIC_LPI_NR;
}

/* The ITT entry of (devid, event): its address, and whether the device is
 * mapped and the EventID inside its ITT. */
static bool ite_addr(struct vm *m, u32 devid, u32 event, u64 *gpa)
{
    u64 a, dte;

    if (devid >= VITS_DEVIDS || !table_entry(m->arch.its.baser[0], devid, &a) ||
        !its_mem(m, a, &dte, false) || (dte & VALID) == 0ULL ||
        (u64)event >= (2ULL << (dte & 0x1FULL)))
        return false;
    *gpa = (dte & ADDR_51_8) + (u64)event * 8ULL;
    return true;
}

static bool ite_read(struct vm *m, u32 devid, u32 event, u64 *ite, u64 *gpa)
{
    return ite_addr(m, devid, event, gpa) && its_mem(m, *gpa, ite, false) &&
           (*ite & VALID) != 0ULL;
}

/* The vCPU collection `icid` is mapped to, if it is mapped to one. */
static bool coll_vcpu(struct vm *m, u64 icid, u32 *vcpu)
{
    u64 a, e = 0;

    if (!table_entry(m->arch.its.baser[1], icid, &a) || !its_mem(m, a, &e, false) ||
        (e & VALID) == 0ULL || (e & ~VALID) >= (u64)m->config->nr_vcpus)
        return false;
    *vcpu = (u32)(e & ~VALID);
    return true;
}

/* The LPI and vCPU a mapped (devid, event) translates to. */
static bool ite_vcpu(struct vm *m, u32 devid, u32 event, u64 *ite, u64 *gpa, u32 *vcpu)
{
    return ite_read(m, devid, event, ite, gpa) && lpi_ok((u32)*ite) &&
           coll_vcpu(m, (*ite >> 32) & 0xFFFFULL, vcpu);
}

/* Read the configuration bytes of the LPIs [first, first + n) (8-aligned
 * group) from the PROPBASER table into the cache; outside its IDbits or
 * unreadable they read as disabled. */
static void cfg_load(struct vm *m, u32 first, u32 n)
{
    struct vits *its = &m->arch.its;
    u64 pb = __atomic_load_n(&its->propbaser, __ATOMIC_RELAXED);
    u64 ids = 1ULL << ((pb & 0x1FULL) + 1ULL);

    for (u32 i = first & ~7U; i < first + n; i += 8U) {
        u64 w = 0;

        if ((u64)VGIC_LPI_BASE + i >= ids ||
            !its_mem(m, (pb & ADDR_51_12) + i, &w, false))
            w = 0;
        for (u32 b = 0; b < 8U && i + b < VGIC_LPI_NR; b++)
            __atomic_store_n(&its->lpi_cfg[i + b], (u8)(w >> (8U * b)), __ATOMIC_RELAXED);
    }
}

/* Drop LPI `intid`'s pending state on every vCPU (DISCARD, CLEAR). A copy in
 * a list register may still be delivered, as one already delivered, but does
 * not come back from there to the pending set (lpi_drop). */
static void lpi_unpend(struct vm *m, u32 intid)
{
    u32 n = intid - VGIC_LPI_BASE;

    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        spin_lock(&m->vcpu[i].arch.spi_lock);
        __atomic_store_n(&m->arch.its.lpi_pend[i][n / 64U],
                         m->arch.its.lpi_pend[i][n / 64U] & ~(1ULL << (n % 64U)),
                         __ATOMIC_RELAXED);
        m->arch.its.lpi_drop[i][n / 64U] |= 1ULL << (n % 64U);
        spin_unlock(&m->vcpu[i].arch.spi_lock);
    }
}

/* LPI `intid` pending on vCPU `to`, under the vITS lock (INT, an MSI):
 * a DISCARD, CLEAR or MOVI after it sees it. lpi_woken then. */
static void lpi_pend(struct vm *m, u32 intid, u32 to)
{
    u32 n = intid - VGIC_LPI_BASE;

    spin_lock(&m->vcpu[to].arch.spi_lock);
    __atomic_store_n(&m->arch.its.lpi_pend[to][n / 64U],
                     m->arch.its.lpi_pend[to][n / 64U] | 1ULL << (n % 64U), __ATOMIC_RELAXED);
    spin_unlock(&m->vcpu[to].arch.spi_lock);
}

/* After the vITS lock: list, kick or wake the vCPUs (bit = idx) an LPI
 * was made pending on, as vgic_inject_spi does. */
static void lpi_woken(struct vm *m, u32 woken)
{
    vgic_vm_reprio(m, woken);
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        if ((woken & (1U << i)) != 0U)
            sched_wake(&m->vcpu[i]);
}

/* MOVI: LPI `intid` pending on vCPU `from` is pending on `to` instead
 * (IHI0069 5.3.17); one already in a list register stays there, as one
 * already delivered. */
static bool lpi_move(struct vm *m, u32 intid, u32 from, u32 to)
{
    u32 n = intid - VGIC_LPI_BASE;
    u64 bit = 1ULL << (n % 64U);
    bool was;

    spin_lock(&m->vcpu[from].arch.spi_lock);
    was = (m->arch.its.lpi_pend[from][n / 64U] & bit) != 0ULL;
    __atomic_store_n(&m->arch.its.lpi_pend[from][n / 64U],
                     m->arch.its.lpi_pend[from][n / 64U] & ~bit, __ATOMIC_RELAXED);
    spin_unlock(&m->vcpu[from].arch.spi_lock);
    if (was) {
        spin_lock(&m->vcpu[to].arch.spi_lock);
        __atomic_store_n(&m->arch.its.lpi_pend[to][n / 64U],
                         m->arch.its.lpi_pend[to][n / 64U] | bit, __ATOMIC_RELAXED);
        spin_unlock(&m->vcpu[to].arch.spi_lock);
    }
    return was;
}

/* LPI `intid` was last sent to vCPU `to` (VCPUS_PER_VM: to none). */
static void lpi_sent(struct vits *its, u32 intid, u32 to)
{
    u32 n = intid - VGIC_LPI_BASE;

    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        if (i == to)
            its->lpi_to[i][n / 64U] |= 1ULL << (n % 64U);
        else
            its->lpi_to[i][n / 64U] &= ~(1ULL << (n % 64U));
    }
}

/* One command (four doublewords); false if skipped. *refill: an LPI may
 * have become deliverable; *moved: an event may now go to another vCPU;
 * *woken: the vCPUs INT or MOVI made an LPI pending on, to flush and wake
 * once the vITS lock is free. */
static bool its_cmd(struct vm *m, const u64 c[4], bool *refill, bool *moved, u32 *woken)
{
    struct vits *its = &m->arch.its;
    u32 op = (u32)(c[0] & 0xFFULL), devid = (u32)(c[0] >> 32), event = (u32)c[1];
    u32 icid = (u32)(c[2] & 0xFFFFULL);
    u32 from, to;
    u64 a, e;

    switch (op) {
    case CMD_MAPD:
        if (devid >= VITS_DEVIDS || !table_entry(its->baser[0], devid, &a) ||
            (c[1] & 0x1FULL) >= VITS_EVENT_BITS)
            return false;
        e = (c[2] & VALID) != 0ULL ? VALID | (c[2] & ADDR_51_8) | (c[1] & 0x1FULL) : 0ULL;
        return its_mem(m, a, &e, true);
    case CMD_MAPC: {
        u64 rd = (c[2] >> 16) & 0xFFFFFFFFFULL;      /* RDbase [51:16] */

        if (!table_entry(its->baser[1], icid, &a) ||
            ((c[2] & VALID) != 0ULL && rd >= (u64)m->config->nr_vcpus))
            return false;
        e = (c[2] & VALID) != 0ULL ? VALID | rd : 0ULL;
        *moved = true;
        return its_mem(m, a, &e, true);
    }
    case CMD_MAPTI:
    case CMD_MAPI: {
        u64 lpi = op == CMD_MAPI ? event : c[1] >> 32;

        if (!lpi_ok(lpi) || !table_entry(its->baser[1], icid, &e) ||
            !ite_addr(m, devid, event, &a))
            return false;
        e = VALID | ((u64)icid << 32) | lpi;
        *moved = true;
        if (!its_mem(m, a, &e, true))
            return false;
        lpi_sent(its, (u32)lpi, coll_vcpu(m, icid, &to) ? to : VCPUS_PER_VM);
        return true;
    }
    case CMD_MOVI:
        /* As KVM: the event and both collections must be mapped. */
        if (!ite_vcpu(m, devid, event, &e, &a, &from) || !coll_vcpu(m, icid, &to))
            return false;
        e = (e & ~(0xFFFFULL << 32)) | ((u64)icid << 32);
        if (!its_mem(m, a, &e, true))
            return false;
        if (lpi_move(m, (u32)e, from, to))
            *woken |= 1U << to;
        lpi_sent(its, (u32)e, to);
        *moved = true;
        return true;
    case CMD_INT: {
        /* What an MSI of (devid, event) does (vits_inject_msi; KVM:
         * vgic_its_trigger_msi); Linux's its_irq_retrigger sends it.
         * Pending at once, so a CLEAR later in the queue sees it. */
        if (!ite_vcpu(m, devid, event, &e, &a, &to) ||
            (__atomic_load_n(&m->arch.vgicr[to].ctlr, __ATOMIC_RELAXED) & 1U) == 0U)
            return false;
        lpi_pend(m, (u32)e, to);
        *woken |= 1U << to;
        return true;
    }
    case CMD_CLEAR:
        /* its pending state goes; one already in a list register stays,
         * as one already delivered */
        if (!ite_read(m, devid, event, &e, &a) || !lpi_ok((u32)e))
            return false;
        lpi_unpend(m, (u32)e);
        return true;
    case CMD_INV:
        if (!ite_read(m, devid, event, &e, &a) || !lpi_ok((u32)e))
            return false;
        cfg_load(m, (u32)e - VGIC_LPI_BASE, 1U);
        *refill = true;
        return true;
    case CMD_INVALL:
        if (!table_entry(its->baser[1], icid, &a))
            return false;
        cfg_load(m, 0U, VGIC_LPI_NR);
        *refill = true;
        return true;
    case CMD_SYNC:
        return ((c[2] >> 16) & 0xFFFFFFFFFULL) < (u64)m->config->nr_vcpus;
    case CMD_DISCARD:
        if (!ite_read(m, devid, event, &e, &a))
            return false;
        if (lpi_ok((u32)e)) {
            lpi_unpend(m, (u32)e);
            lpi_sent(its, (u32)e, VCPUS_PER_VM);
        }
        e = 0ULL;
        return its_mem(m, a, &e, true);
    default:
        return false;
    }
}

/* Run the queue from CREADR to CWRITER (ITS enabled, CBASER valid). */
static void its_process(struct vm *m, bool *refill, bool *moved, u32 *woken)
{
    struct vits *its = &m->arch.its;
    u64 q = its->cbaser, size = ((q & 0xFFULL) + 1ULL) * 0x1000ULL;

    if ((its->ctlr & GITS_CTLR_ENABLED) == 0U || (q & VALID) == 0ULL)
        return;
    if (its->cwriter >= size || its->creadr >= size) {   /* past the queue */
        its->cmd_err++;
        its->creadr = its->cwriter;
        return;
    }
    while (its->creadr != its->cwriter) {
        u64 c[4];
        bool ok = true;

        for (u32 i = 0; i < 4U && ok; i++)
            ok = its_mem(m, (q & ADDR_51_12) + its->creadr + 8ULL * i, &c[i], false);
        if (!ok || !its_cmd(m, c, refill, moved, woken))
            its->cmd_err++;
        its->creadr = (its->creadr + 32ULL) % size;
    }
}

static u64 its_read(struct vits *its, u64 off)
{
    switch (off) {
    case GITS_CTLR:    return (its->ctlr & GITS_CTLR_ENABLED) | GITS_CTLR_QUIESCENT |
                              (0x43BULL << 32);  /* IIDR is ARM's; RK3588's sends Linux non-shareable */
    case GITS_TYPER:   return GITS_TYPER_VAL;
    case GITS_CBASER:  return its->cbaser;
    case GITS_CWRITER: return its->cwriter;
    case GITS_CREADR:  return its->creadr;
    case GITS_BASER0:  return its->baser[0];
    case GITS_BASER1:  return its->baser[1];
    case GITS_PIDR2:   return 0x30ULL;                   /* ArchRev 3 */
    default:           return 0ULL;
    }
}

/* Every register is handled as the 64-bit word at its 8-aligned offset:
 * a 32-bit access is one half of it (CTLR | IIDR << 32 share one). */
static int vits_mmio(struct mmio_access *acc, void *ctx)
{
    struct vm *m = ctx;                 /* the bus is the VM's own */
    struct vits *its = &m->arch.its;
    u64 off = acc->offset & ~7ULL, sh = (acc->offset & 4ULL) * 8ULL;
    bool refill = false, moved = false;
    u32 woken = 0U;

    spin_lock(&its->lock);
    u64 old = its_read(its, off);
    if (!acc->is_write) {
        acc->data = acc->size == 8U ? old : (u32)(old >> sh);
    } else {
        u64 v = acc->size == 8U ? acc->data :
                (old & ~(0xFFFFFFFFULL << sh)) | ((acc->data & 0xFFFFFFFFULL) << sh);
        bool off_now = (its->ctlr & GITS_CTLR_ENABLED) == 0U;

        if (off == GITS_CTLR) {
            its->ctlr = (u32)(v & GITS_CTLR_ENABLED);
            its_process(m, &refill, &moved, &woken);
        } else if (off == GITS_CBASER && off_now) {
            its->cbaser = vits_table_attrs(v, VITS_GITS_INNER, VITS_GITS_OUTER);
            its->creadr = 0;                   /* IHI0069: CBASER resets CREADR */
        } else if (off == GITS_CWRITER) {
            its->cwriter = v & 0xFFFE0ULL;     /* Offset [19:5] */
            its_process(m, &refill, &moved, &woken);
        } else if ((off == GITS_BASER0 || off == GITS_BASER1) && off_now) {
            its->baser[off == GITS_BASER1] =
                vits_table_attrs((v & ~(BASER_RO | BASER_INDIRECT)) | (old & BASER_RO),
                                 VITS_GITS_INNER, VITS_GITS_OUTER);
        }
        /* Else WI: read-only, GITS_TRANSLATER (a CPU write carries no
         * DeviceID), or a table moved under an enabled ITS. */
    }
    spin_unlock(&its->lock);
    /* passed-through MSIs follow, physically. Outside its
     * lock: the bind under ptdev_lock reads these tables (vits_msi_vcpu),
     * so the order is ptdev_lock, then this lock, never the reverse. */
    if (moved)
        ptdev_msi_retarget(m);
    /* INV and INVALL may also change the priority of an LPI already
     * listed, which no pending set shows: flush every vCPU, not only
     * those with something pending (vgic_vm_refill). */
    if (refill)
        vgic_vm_reprio(m, (1U << VCPUS_PER_VM) - 1U);
    if (woken != 0U)
        lpi_woken(m, woken);
    return 0;
}

void vits_mmio_init(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++)
        if (vits_present(&vm[i]))
            (void)mmio_bus_register(&vm[i], BOARD_GIC_ITS_BASE, VITS_SIZE, vits_mmio, &vm[i]);
}

void vits_vm_init(struct vm *m)
{
    struct vits *its = &m->arch.its;

    its->ctlr = 0;
    its->cwriter = its->creadr = 0;
    its->cbaser = vits_table_attrs(0ULL, VITS_GITS_INNER, VITS_GITS_OUTER);
    its->baser[0] = vits_table_attrs(BASER_TYPE_DEV | BASER_ESZ8,
                                     VITS_GITS_INNER, VITS_GITS_OUTER);
    its->baser[1] = vits_table_attrs(BASER_TYPE_COLL | BASER_ESZ8,
                                     VITS_GITS_INNER, VITS_GITS_OUTER);
    its->propbaser = vits_table_attrs(0ULL, VITS_GICR_INNER, VITS_GICR_OUTER);
    __builtin_memset(its->lpi_cfg, 0, sizeof(its->lpi_cfg));
    __builtin_memset(its->lpi_pend, 0, sizeof(its->lpi_pend));
    __builtin_memset(its->lpi_drop, 0, sizeof(its->lpi_drop));
    __builtin_memset(its->lpi_to, 0, sizeof(its->lpi_to));
    its->dropped = its->cmd_err = 0;
}

u64 vits_propbaser(struct vm *m)
{
    return __atomic_load_n(&m->arch.its.propbaser, __ATOMIC_RELAXED);
}

void vits_set_propbaser(struct vm *m, u64 val)
{
    __atomic_store_n(&m->arch.its.propbaser, val, __ATOMIC_RELAXED);
}

void vits_lpis_enabled(struct vm *m)
{
    spin_lock(&m->arch.its.lock);
    cfg_load(m, 0U, VGIC_LPI_NR);
    spin_unlock(&m->arch.its.lock);
    vgic_vm_refill(m);
}

u8 vits_lpi_prio(struct vm *m, u32 intid)
{
    return __atomic_load_n(&m->arch.its.lpi_cfg[intid - VGIC_LPI_BASE], __ATOMIC_RELAXED) &
           0xFCU;
}

bool vits_lpi_enabled(struct vm *m, u32 intid)
{
    return (__atomic_load_n(&m->arch.its.lpi_cfg[intid - VGIC_LPI_BASE],
                            __ATOMIC_RELAXED) & 1U) != 0U;
}

/* ADR-0044 condition 2: also called from el2_irq_handler for
 * a passed-through function's LPI. Safe there: its->lock and s2_op_lock
 * (vm_arch_gpa2hpa) are only ever held with EL2 interrupts masked -- trap
 * handlers; the scheduler's idle window, the one place EL2 takes an
 * interrupt, holds no lock (spinlock.h, cpu.h) -- so the handler never
 * spins on a lock its own pCPU holds; and the pCPU's RAM window
 * (cpu_arch_map_ram) is mapped and unmapped inside one masked access, so
 * it is free here (were it not, its_mem refuses: dropped, counted). A VM
 * destroyed meanwhile is safe as for the device model's MSIs: the walk is
 * under s2_op_lock, which sees its tables gone. */
int vits_inject_msi(struct vm *m, u64 addr, u32 data, u32 devid)
{
    struct vits *its = &m->arch.its;
    u64 ite = 0, a;
    u32 v = 0;
    bool ok;

    if (!vits_present(m) || addr != BOARD_GIC_ITS_BASE + GITS_TRANSLATER)
        return VITS_EINVAL;
    spin_lock(&its->lock);
    ok = (its->ctlr & GITS_CTLR_ENABLED) != 0U && ite_vcpu(m, devid, data, &ite, &a, &v) &&
         (__atomic_load_n(&m->arch.vgicr[v].ctlr, __ATOMIC_RELAXED) & 1U) != 0U;
    if (!ok)
        its->dropped++;
    else
        lpi_pend(m, (u32)ite, v);       /* as INT: a DISCARD, CLEAR or MOVI after sees it */
    spin_unlock(&its->lock);
    if (!ok)
        return VITS_ENODEV;
    lpi_woken(m, 1U << v);
    return 0;
}

/* under ptdev_lock (vm_arch_msi_bind), never in an interrupt
 * handler; not counted as a drop. */
u32 vits_msi_vcpu(struct vm *m, u32 devid, u32 event)
{
    u64 ite = 0, a;
    u32 v = 0;

    spin_lock(&m->arch.its.lock);
    if (!ite_vcpu(m, devid, event, &ite, &a, &v))
        v = 0;
    spin_unlock(&m->arch.its.lock);
    return v;
}

/* The vCPU the last MAPTI, MAPI or MOVI of LPI `intid` sent it to, if
 * its redistributor takes LPIs (EnableLPIs, as an MSI needs).
 * shortcut: not followed through a MAPC that remaps or unmaps its
 * collection, a MAPD V=0 without DISCARD, a MAPTI overwriting the ITE
 * that held it, or ITT entries the guest rewrites in memory (Linux does
 * none of these to a live LPI: it moves events with MOVI and DISCARDs
 * before MAPD V=0); the LPI then goes to the vCPU it was last sent to.
 * Keep a per-LPI ICID and event instead if a guest needs that. */
static u32 lpi_last(const struct vits *its, u32 intid)
{
    u32 n = intid - VGIC_LPI_BASE, i;

    for (i = 0; i < (u32)VCPUS_PER_VM; i++)
        if ((its->lpi_to[i][n / 64U] & (1ULL << (n % 64U))) != 0ULL)
            break;
    return i;
}

bool vits_lpi_vcpu(struct vm *m, u32 intid, u32 *vcpu)
{
    struct vits *its = &m->arch.its;

    spin_lock(&its->lock);
    u32 i = lpi_last(its, intid);
    spin_unlock(&its->lock);
    if (i == (u32)VCPUS_PER_VM ||
        (__atomic_load_n(&m->arch.vgicr[i].ctlr, __ATOMIC_RELAXED) & 1U) == 0U)
        return false;
    *vcpu = i;
    return true;
}

bool vits_lpi_off(struct vm *m, u32 intid, u32 from, u32 *to)
{
    struct vits *its = &m->arch.its;
    bool moved = false;

    spin_lock(&its->lock);
    u32 i = lpi_last(its, intid);
    if (i < (u32)VCPUS_PER_VM && i != from &&
        (__atomic_load_n(&m->arch.vgicr[i].ctlr, __ATOMIC_RELAXED) & 1U) != 0U)
        moved = lpi_move(m, intid, from, i);
    spin_unlock(&its->lock);
    *to = i;
    return moved;
}
