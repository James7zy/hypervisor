/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-028/AMD (ADR-0043): the AMD-Vi backend of the iommu_arch_* hooks.
 *
 * One IOMMU (the IVRS's), PCI segment 0. Its device table has an entry for
 * every 16-bit requester id, each blocked until iommu_arch_attach: an id
 * the table did not cover would be read from whatever memory follows, and
 * an entry with V = 0 is not translated at all. Each VM with a device has
 * one domain: a v1 I/O page table from this file's own pool, domain id =
 * VM id + 1 (0 is the blocked entries'). Commands are issued only from the
 * hooks, which iommu.c serializes under its table lock, and each batch ends
 * with a COMPLETION_WAIT, so the 256-entry ring never fills (at most 255
 * entries outstanding: a full ring would read as empty).
 */
#include <types.h>
#include <printk.h>
#include <iommu.h>
#include <vm.h>
#include <cpu.h>
#include <percpu.h>
#include <pgpool.h>
#include <hv_timer.h>
#include "../common/acpi.h"
#include "../common/vendor.h"
#include "amdvi_tbl.h"

#define R_DEVTAB   0x0000U
#define R_CMDBASE  0x0008U
#define R_EVTBASE  0x0010U
#define R_CONTROL  0x0018U
#define R_EXTFEAT  0x0030U
#define R_CMDHEAD  0x2000U
#define R_CMDTAIL  0x2008U
#define R_EVTHEAD  0x2010U
#define R_EVTTAIL  0x2018U
#define R_STATUS   0x2020U

#define CTL_IOMMU_EN   (1ULL << 0)
#define CTL_EVTLOG_EN  (1ULL << 2)
#define CTL_CMDBUF_EN  (1ULL << 12)
#define ST_EVT_OVF     (1ULL << 0)

#define RING        4096U               /* 256 entries of 16 bytes */
#define RING_LEN    (8ULL << 56)        /* ComLen / EventLen: 2^8 entries */
#define DEVTAB_SIZE 0x1FFULL            /* 512 pages - 1: 65536 entries */

#define CMD_COMPLETION_WAIT  (1ULL << 60)
#define CMD_INV_DEVTAB_ENTRY (2ULL << 60)
#define CMD_INV_IOMMU_PAGES  (3ULL << 60)
#define CMD_INV_IOMMU_ALL    (8ULL << 60)
#define EFR_IA               (1ULL << 6)   /* INVALIDATE_IOMMU_ALL supported */
#define INV_ALL_PAGES        (0x7FFFFFFFFFFFF000ULL | 3U)   /* S, PDE: every page */

/* A post-launched VM's 128 MB in scattered 4 KB pages takes one leaf table
 * per 2 MB: 64, plus the levels above and a static VM's domain. */
#ifndef CONFIG_IOMMU_POOL_PAGES
#define CONFIG_IOMMU_POOL_PAGES 96
#endif

static u64 devtab[65536][4] __attribute__((aligned(4096)));     /* 2 MB */
static u64 cmdbuf[RING / 8U] __attribute__((aligned(4096)));
static u64 evtlog[RING / 8U] __attribute__((aligned(4096)));
static volatile u64 cw_sem;
static u64 pool_mem[CONFIG_IOMMU_POOL_PAGES][512] __attribute__((aligned(4096)));
static struct pg_pool pool;
static u64 *roots[NR_VMS];
static volatile u8 *mmio;
static u16 self_devid;
static bool on;
static u32 cmd_tail;
static struct hv_timer evt_poll;

static u64  pa(const volatile void *p) { return (u64)(uintptr_t)p; }
static u64  rd(u32 r)        { return *(volatile u64 *)(mmio + r); }
static void wr(u32 r, u64 v) { *(volatile u64 *)(mmio + r) = v; }
static u16  domid(const struct vm *m) { return (u16)(m->id + 1U); }

static void cmd(u64 a, u64 b)
{
    cmdbuf[cmd_tail / 8U] = a;
    cmdbuf[cmd_tail / 8U + 1U] = b;
    cmd_tail = (cmd_tail + 16U) % RING;
    __asm__ volatile("" ::: "memory");      /* the entry before the tail (x86 orders stores) */
    wr(R_CMDTAIL, cmd_tail);
}

/* Every command before this one has taken effect. A wait that never ends
 * halts the host: returning would let a caller free a domain's tables
 * while the IOMMU may still walk them (ACRN asserts on the VT-d
 * equivalent). */
static void sync(void)
{
    cw_sem = 0;
    cmd(pa(&cw_sem) | 1U | CMD_COMPLETION_WAIT, 1);
    for (u32 spin = 0; cw_sem == 0U; spin++) {
        if (spin == 100000000U) {
            printk("[hv] BUG: AMD-Vi: COMPLETION_WAIT never completed (status 0x%lx), halting\n",
                   (unsigned long)rd(R_STATUS));
            cpu_arch_halt();
        }
        __asm__ volatile("pause");
    }
}

static void inval(u16 dev, bool with_dte, u16 dom)
{
    if (with_dte)
        cmd(CMD_INV_DEVTAB_ENTRY | dev, 0);
    cmd(CMD_INV_IOMMU_PAGES | (u64)dom << 32, INV_ALL_PAGES);
    sync();
}

/*
 * shortcut: the event log is polled at 100 Hz on pCPU0 and an overflow is
 * only reported (QEMU cannot clear it: STATUS writes are ignored). Take
 * the IOMMU's MSI and restart the log on overflow when a board's devices
 * fault often enough to fill 256 entries in 10 ms.
 */
static void evt_drain(struct hv_timer *t)
{
    static bool ovf_told;
    static u32 others;                      /* throttled as iommu_fault is */
    u32 head = (u32)rd(R_EVTHEAD) % RING, tail = (u32)rd(R_EVTTAIL) % RING;

    for (; head != tail; head = (head + 16U) % RING) {
        struct amdvi_event e;

        amdvi_event_decode(&evtlog[head / 8U], &e);
        if (e.type == 0U)
            break;                          /* tail moved before the entry landed: next tick */
        evtlog[head / 8U] = evtlog[head / 8U + 1U] = 0;
        if (e.type == AMDVI_EV_IO_PAGE_FAULT)
            iommu_fault(e.devid, e.addr, e.write);
        else if (++others <= 8U || others % 1024U == 0U)
            printk("[hv] AMD-Vi: event %u dev 0x%x addr 0x%lx (event %u)\n", (unsigned)e.type,
                   (unsigned)e.devid, (unsigned long)e.addr, (unsigned)others);
    }
    wr(R_EVTHEAD, head);
    if ((rd(R_STATUS) & ST_EVT_OVF) != 0U && !ovf_told) {
        printk("[hv] AMD-Vi: event log overflowed; later faults are not reported\n");
        ovf_told = true;
    }
    hv_timer_add(t, current_vcpu_id(), cpu_arch_now() + cpu_arch_timer_freq() / 100U);
}

/* The I/O APIC's interrupts pass: no interrupt remapping, and its DTE,
 * like every requester never given to a VM, keeps IV = 0 (amdvi_tbl.h).
 * Only a VM's devices, attached or released, have IV = 1. */
u64 x86_iommu_rte(u32 pin, u64 rte)
{
    (void)pin;
    return rte;
}

void x86_iommu_init(void)
{
    const u8 *ivrs = acpi_find("IVRS");
    struct amdvi_ivhd h;

    if (ivrs == NULL) {
        printk("x86: AMD-Vi: none (no IVRS), no DMA passthrough\n");
        return;
    }
    /* The identity map ends at 4 GB: registers above it are unreachable. */
    if (amdvi_ivrs_parse(ivrs, &h) != 0 || h.base >= 0x100000000ULL - 0x4000U ||
        pg_pool_init(&pool, pool_mem, CONFIG_IOMMU_POOL_PAGES) != 0) {
        printk("[hv] AMD-Vi: IVRS not usable (one IOMMU, segment 0, below 4 GB), no DMA passthrough\n");
        return;
    }
    mmio = (volatile u8 *)(uintptr_t)h.base;
    self_devid = h.devid;
    for (u32 i = 0; i < 65536U; i++)
        amdvi_dte_blocked(devtab[i]);
    wr(R_CONTROL, 0);
    wr(R_DEVTAB, pa(devtab) | DEVTAB_SIZE);
    wr(R_CMDBASE, pa(cmdbuf) | RING_LEN);
    wr(R_EVTBASE, pa(evtlog) | RING_LEN);
    wr(R_CMDHEAD, 0);                       /* firmware may have used the ring */
    wr(R_CMDTAIL, 0);
    wr(R_EVTHEAD, 0);
    wr(R_EVTTAIL, 0);
    wr(R_CONTROL, CTL_IOMMU_EN | CTL_EVTLOG_EN | CTL_CMDBUF_EN);
    /* Firmware may have left translations cached (pre-boot DMA protection,
     * a warm reboot): forget them before anything relies on the table. */
    if ((rd(R_EXTFEAT) & EFR_IA) != 0U) {
        cmd(CMD_INV_IOMMU_ALL, 0);
        sync();
    } else {
        for (u32 i = 0; i < 65536U; i++) {
            cmd(CMD_INV_DEVTAB_ENTRY | i, 0);
            if (i % 254U == 253U)
                sync();                     /* 254 plus the wait: 255 of 256 slots */
        }
        sync();
    }
    on = true;
    evt_poll = HV_TIMER_INIT(evt_drain);
    if (cpu_arch_timer_freq() != 0U)
        hv_timer_add(&evt_poll, current_vcpu_id(), cpu_arch_now() + cpu_arch_timer_freq() / 100U);
    printk("x86: AMD-Vi at 0x%lx (itself %x:%x.%u): on, every requester blocked\n",
           (unsigned long)h.base, (unsigned)(h.devid >> 8), (unsigned)((h.devid >> 3) & 0x1FU),
           (unsigned)(h.devid & 7U));
}

bool iommu_arch_present(void)
{
    return on;
}

int iommu_arch_map(struct vm *m, u64 gpa, u64 hpa, u64 len)
{
    u64 **r = &roots[m->id];

    int rc;

    if (!on || (*r == NULL && (*r = pg_pool_alloc(&pool)) == NULL))
        return -1;
    rc = amdvi_pt_map(&pool, *r, gpa, hpa, len);
    /* A device may be attached (MEM_REGION), and an IOMMU with NpCache
     * may have cached the entries this filled in as not present. */
    inval(0, false, domid(m));
    return rc == 0 ? 0 : -1;
}

int iommu_arch_unmap(struct vm *m, u64 gpa, u64 len)
{
    u64 *r = roots[m->id];
    int rc = r != NULL ? amdvi_pt_unmap(r, gpa, len) : -1;

    inval(0, false, domid(m));              /* the leaves cleared before a failure too */
    return rc == 0 ? 0 : -1;
}

void iommu_arch_unmap_all(struct vm *m)
{
    u64 *r = roots[m->id];

    if (r == NULL)
        return;
    inval(0, false, domid(m));
    amdvi_pt_teardown(&pool, r);
    pg_pool_free(&pool, r);
    roots[m->id] = NULL;
}

int iommu_arch_attach(struct vm *m, u32 dev)
{
    u64 **r = &roots[m->id], e[4];

    /* The IOMMU's own function is never a guest's. */
    if (!on || dev > 0xFFFFU || dev == self_devid ||
        (*r == NULL && (*r = pg_pool_alloc(&pool)) == NULL))
        return -1;
    amdvi_dte_attach(e, *r, domid(m));
    devtab[dev][3] = e[3];
    devtab[dev][2] = e[2];
    devtab[dev][1] = e[1];
    __asm__ volatile("" ::: "memory");
    devtab[dev][0] = e[0];                  /* translation switches on here */
    inval((u16)dev, true, domid(m));
    return 0;
}

void iommu_arch_detach(u32 dev)
{
    u16 old = (u16)devtab[dev][1];
    u64 e[4];

    amdvi_dte_released(e);
    devtab[dev][0] = e[0];                  /* permissions off first */
    __asm__ volatile("" ::: "memory");
    devtab[dev][1] = e[1];
    devtab[dev][2] = e[2];                  /* its MSIs stay aborted */
    devtab[dev][3] = e[3];
    inval((u16)dev, true, old);             /* its cached translations too */
}
