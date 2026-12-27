/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * ADR-0044: the physical GICv3 ITS at BOARD_GIC_ITS_BASE, as
 * the remapping table of passed-through functions' MSIs. It knows slots,
 * DeviceIDs, EventIDs and pCPUs, not VMs: guest/vm.c's vm_arch_msi_bind /
 * unbind decide what to map (current-architecture: physical GIC apart from
 * the vGIC).
 *
 * Its tables are hypervisor memory outside the image (BOARD_GIC_ITS_MEM_PA,
 * identity-mapped by el2_mmu.c): flat Device and Collection tables, an ITT
 * per bus-0 DeviceID, the LPI configuration table -- LPIs 8192 + k, k < the
 * MSI slots, enabled at priority 0xA0, nothing else -- and a pending table
 * per pCPU. The block is non-cacheable at EL2 and every table is
 * described non-cacheable, non-shareable (RK3588's ITS reads back
 * shareable but does not snoop: Linux's erratum RK3588001), so no cache
 * maintenance is due. Every table register must read back as written: an
 * ITS that wants indirect tables is left alone and MSIs stay refused, as
 * for an unusable SMMU. Commands come from bind / unbind / retarget (under
 * ptdev_lock, never in an interrupt handler) and each pCPU's bring-up,
 * under its_lock; each batch ends with a SYNC that is waited for, so the
 * 128-entry queue never fills.
 */
#include <types.h>
#include <board.h>
#include <printk.h>
#include <spinlock.h>
#include <cpu.h>
#include <percpu.h>
#include <vm_config.h>
#include <ptdev.h>
#include <pci.h>
#include "gic_v3.h"
#include "gic_its.h"

#define GICD_TYPER      0x0004U
#define GITS_CTLR       0x0000U
#define GITS_TYPER      0x0008U
#define GITS_CBASER     0x0080U
#define GITS_CWRITER    0x0088U
#define GITS_CREADR     0x0090U
#define GITS_BASER0     0x0100U
#define GITS_CTLR_ENABLED   1U
#define GITS_CTLR_QUIESCENT (1U << 31)
#define GITS_CREADR_STALLED 1ULL
#define GICR_STRIDE     0x20000UL
#define GICR_TYPER      0x0008U
#define GICR_PROPBASER  0x0070U
#define GICR_PENDBASER  0x0078U
#define GICR_CTLR_LPIS  1U
#define GICR_TYPER_PLPIS 1ULL
/* PROPBASER / PENDBASER / CBASER: inner non-cacheable, non-shareable. */
#define RD_ATTR         (1ULL << 7)
#define CBASER_VAL(pa)  ((1ULL << 63) | (1ULL << 59) | (pa))
#define LPI_CFG         (0xA0U | 1U)            /* priority 0xA0, enabled */
#define CMDQ_SIZE       0x1000U                 /* one page: 128 commands */

_Static_assert((1U << ITS_EVENT_BITS) > PCI_MSI_IDX, "an EventID per MSI-X vector and MSI");
_Static_assert(PTDEV_MSI_MAX <= ITS_PROP_SIZE, "every slot an LPI below 16384");

/* Laid out from the 2 MB block's base, 64 KB-aligned members first. */
struct its_mem {
    u8  pend[NR_CPUS][0x10000];     /* PENDBASER: 64 KB aligned, ITS_PEND_SIZE used */
    u8  dev[ITS_DEV_TABLE_MAX];
    u8  coll[ITS_TABLE_MAX];
    u8  prop[ITS_PROP_SIZE];
    struct its_cmd cmdq[CMDQ_SIZE / sizeof(struct its_cmd)];
    u8  itt[ITS_ITT_MAX][ITS_ITT_SIZE];
};
_Static_assert(sizeof(struct its_mem) <= 0x200000U, "the ITS tables fit their 2 MB block");
_Static_assert((BOARD_GIC_ITS_MEM_PA & 0x1FFFFFUL) == 0UL, "the block is 2 MB aligned");

static struct its_mem *const t = (struct its_mem *)BOARD_GIC_ITS_MEM_PA;
static volatile u8 *const its = (volatile u8 *)BOARD_GIC_ITS_BASE;
static struct spinlock its_lock = SPINLOCK_INIT;
static bool on;
static u64 typer;
static u32 cwriter;
static u64 rdbase[NR_CPUS];
static bool cpu_ready[NR_CPUS];

/* Under ptdev_lock (bind / unbind): what each slot maps, and each ITT's
 * DeviceID and how many of its events are mapped (in use while > 0). */
struct its_slot {
    bool used;
    u8   ev;
    u8   cpu;
    u8   itt;
    u16  dev;
};
static struct its_slot slot[PTDEV_MSI_MAX];
static struct its_itt itts[ITS_ITT_MAX];
static u32 dev_ids;     /* DeviceIDs the Device table covers */

static u64  pa_of(const void *p)        { return (u64)(uintptr_t)p; }
static u32  rd32(unsigned long a)       { return *(volatile u32 *)a; }
static u64  rd64(unsigned long a)       { return *(volatile u64 *)a; }
static void wr32(unsigned long a, u32 v) { *(volatile u32 *)a = v; }
static void wr64(unsigned long a, u64 v) { *(volatile u64 *)a = v; }
static unsigned long its_reg(u32 off)   { return (unsigned long)(uintptr_t)(its + off); }

/* Write a table register; whether it kept every bit. */
static bool took(unsigned long reg, u64 v)
{
    wr64(reg, v);
    return rd64(reg) == v;
}

/* Send c[0..n) and wait until the ITS has read them all (the batch ends
 * with a SYNC). A stalled or endless queue halts the host: returning would
 * let the caller reuse a slot whose mapping the ITS may still hold (as the
 * SMMU's sync). */
static void its_send(const struct its_cmd *c, u32 n)
{
    spin_lock(&its_lock);
    for (u32 i = 0; i < n; i++) {
        t->cmdq[cwriter / sizeof(struct its_cmd)] = c[i];
        cwriter = (cwriter + (u32)sizeof(struct its_cmd)) % CMDQ_SIZE;
    }
    __asm__ volatile("dsb st" ::: "memory");        /* commands before CWRITER: full system */
    wr64(its_reg(GITS_CWRITER), cwriter);
    for (u32 spin = 0; ; spin++) {
        u64 r = rd64(its_reg(GITS_CREADR));

        if ((r & ~GITS_CREADR_STALLED) == cwriter)
            break;
        if (spin == 100000000U || (r & GITS_CREADR_STALLED) != 0ULL) {
            printk("[hv] BUG: GIC ITS: command queue stuck (CREADR 0x%lx, CWRITER 0x%x), halting\n",
                   (unsigned long)r, (unsigned)cwriter);
            cpu_arch_halt();
        }
    }
    spin_unlock(&its_lock);
}

/* The tables must stay out of every VM's RAM (a guest writing an ITT
 * would route MSIs anywhere). */
static bool tables_private(void)
{
    u64 lo = BOARD_GIC_ITS_MEM_PA, hi = lo + sizeof(struct its_mem);

    for (u32 v = 0; v < (u32)NR_VMS; v++) {
        const struct vm_config *c = &vm_configs[v];

        if (c->mem_size != 0U && c->ram_pa < hi && lo < c->ram_pa + c->mem_size)
            return false;
    }
    return true;
}

/* GITS_BASER<n> for one of our tables: the first page size it keeps. */
static bool baser_set(u32 n, u64 pa, u32 entries, u32 max)
{
    unsigned long reg = its_reg(GITS_BASER0 + 8U * n);
    u64 cur = rd64(reg);

    for (u32 psz = 0; psz <= 2U; psz++) {
        u64 v = its_baser(cur, psz, pa, entries, max);

        if (v != 0ULL && took(reg, v))
            return true;
    }
    return false;
}

static const char *its_setup(void)
{
    const char *why = its_unusable(rd32(BOARD_GIC_DIST_BASE + GICD_TYPER),
                                   rd64(its_reg(GITS_TYPER)), NR_CPUS);

    if (why != NULL)
        return why;
    if (!tables_private())
        return "its tables overlap a VM's RAM";
    typer = rd64(its_reg(GITS_TYPER));
    /* Firmware may have left it on: off, and quiescent, before the tables. */
    wr32(its_reg(GITS_CTLR), 0U);
    for (u32 spin = 0; (rd32(its_reg(GITS_CTLR)) & GITS_CTLR_QUIESCENT) == 0U; spin++)
        if (spin == 1000000U)
            return "not quiescent";
    __builtin_memset(t, 0, sizeof(*t));
    for (u32 k = 0; k < PTDEV_MSI_MAX; k++)
        t->prop[k] = LPI_CFG;
    if (!took(its_reg(GITS_CBASER), CBASER_VAL(pa_of(t->cmdq))))
        return "command queue not coherent";
    wr64(its_reg(GITS_CWRITER), 0ULL);
    for (u32 n = 0; n < 8U; n++) {
        u64 type = GITS_BASER_TYPE(rd64(its_reg(GITS_BASER0 + 8U * n)));
        u32 bits = its_dev_bits(typer);

        /* as many DeviceIDs as the slot holds at the ITS's
         * entry size, from 16 bits down to the root bus's. */
        while (type == GITS_BASER_DEVICE && bits >= ITS_DEV_MIN_BITS &&
               !baser_set(n, pa_of(t->dev), 1U << bits, ITS_DEV_TABLE_MAX))
            bits--;
        if ((type == GITS_BASER_DEVICE && bits < ITS_DEV_MIN_BITS) ||
            (type == GITS_BASER_COLL && !baser_set(n, pa_of(t->coll), NR_CPUS, ITS_TABLE_MAX)))
            return "a table that is not flat";
        if (type == GITS_BASER_DEVICE)
            dev_ids = 1U << bits;
    }
    if (dev_ids == 0U)
        return "no Device table";
    __asm__ volatile("dsb sy" ::: "memory");        /* tables before the enable */
    wr32(its_reg(GITS_CTLR), GITS_CTLR_ENABLED);
    return NULL;
}

void gic_its_init(void)
{
    const char *why = its_setup();

    if (why != NULL) {
        printk("[hv] GIC ITS at 0x%lx: %s, no MSI passthrough\n",
               (unsigned long)BOARD_GIC_ITS_BASE, why);
        return;
    }
    on = true;
    printk("arm64: GIC ITS at 0x%lx: on, LPIs %u-%u for passthrough MSIs\n",
           (unsigned long)BOARD_GIC_ITS_BASE, ITS_LPI_BASE, ITS_LPI_BASE + PTDEV_MSI_MAX - 1U);
    printk("arm64: GIC ITS: DeviceIDs 0-0x%x\n", (unsigned)(dev_ids - 1U));
    gic_its_cpu_init(0U);
}

/* This pCPU's redistributor takes LPIs from our tables, and collection
 * `cpu` targets it. Its own pCPU calls it, after waking it (gic_init,
 * secondary_main); a failure leaves MSIs aimed at this pCPU refused. */
void gic_its_cpu_init(u32 cpu)
{
    const unsigned long rd = BOARD_GIC_RDIST_BASE + (unsigned long)cpu * GICR_STRIDE;
    struct its_cmd c[2];
    u64 gt;

    if (!on || cpu >= (u32)NR_CPUS)
        return;
    gt = rd64(rd + GICR_TYPER);
    if ((gt & GICR_TYPER_PLPIS) == 0ULL || (rd32(rd + GICR_CTLR) & GICR_CTLR_LPIS) != 0U ||
        !took(rd + GICR_PROPBASER, pa_of(t->prop) | RD_ATTR | (ITS_ID_BITS - 1U)) ||
        !took(rd + GICR_PENDBASER, pa_of(t->pend[cpu]) | RD_ATTR)) {
        printk("[hv] GIC ITS: pCPU%u's redistributor takes no LPIs, no MSI to it\n",
               (unsigned)cpu);
        return;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(rd + GICR_CTLR, rd32(rd + GICR_CTLR) | GICR_CTLR_LPIS);
    __asm__ volatile("dsb sy" ::: "memory");
    rdbase[cpu] = its_rdbase(typer, gt, rd);
    its_mapc(&c[0], cpu, rdbase[cpu]);
    its_sync(&c[1], rdbase[cpu]);
    its_send(c, 2U);
    __atomic_store_n(&cpu_ready[cpu], true, __ATOMIC_RELEASE);
}

/* Under ptdev_lock (ptdev_msi_set / clear / retarget, never in an
 * interrupt handler). A slot in use follows `cpu` with a
 * MOVI -- the guest moved the interrupt; to a pCPU whose redistributor
 * takes no LPIs it stays where it is (the vITS still kicks the vCPU). */
int gic_its_map(u16 dev, u32 ev, u32 k, u32 cpu)
{
    struct its_cmd c[ITS_BATCH];
    bool ready = cpu < (u32)NR_CPUS && __atomic_load_n(&cpu_ready[cpu], __ATOMIC_ACQUIRE);
    struct its_slot *s = &slot[k % PTDEV_MSI_MAX];

    u32 i;

    if (!on || k >= PTDEV_MSI_MAX || dev >= dev_ids || ev >= (1U << ITS_EVENT_BITS))
        return -1;
    if (s->used) {
        if (ready && cpu != s->cpu) {
            its_send(c, its_move_cmds(c, s->dev, s->ev, cpu, rdbase[s->cpu]));
            s->cpu = (u8)cpu;
        }
        return 0;
    }
    if (!ready)
        return -1;
    /* The device's ITT, else a free one (one per bound slot: never short). */
    i = its_itt_pick(itts, ITS_ITT_MAX, dev);
    if (i == ITS_ITT_MAX)
        return -1;
    if (itts[i].n_ev == 0U)     /* another device's before: none of its entries (its_send orders it) */
        __builtin_memset(t->itt[i], 0, ITS_ITT_SIZE);
    itts[i].dev = dev;
    its_send(c, its_bind_cmds(c, &itts[i].n_ev, dev, ev, ITS_LPI_BASE + k, cpu,
                              pa_of(t->itt[i]), rdbase[cpu]));
    *s = (struct its_slot){ true, (u8)ev, (u8)cpu, (u8)i, dev };
    return 0;
}

void gic_its_unmap(u32 k)
{
    struct its_cmd c[ITS_BATCH];
    struct its_slot *s = &slot[k % PTDEV_MSI_MAX];

    if (k >= PTDEV_MSI_MAX || !s->used)
        return;
    its_send(c, its_unbind_cmds(c, &itts[s->itt].n_ev, s->dev, s->ev, rdbase[s->cpu]));
    *s = (struct its_slot){ 0 };
}

bool gic_its_on(void)
{
    return on;
}
