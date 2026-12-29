/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * ADR-0043: the VT-d backend of the iommu_arch_* hooks,
 * after ACRN's arch/x86/vtd.c in legacy (root / context) mode.
 *
 * One remapping unit (the DMAR's one DRHD, segment 0), whose scope holds
 * every PCI function a guest could own (else the unit is not used).
 * Every root entry points at its bus's context table, whose entries stay
 * P = 0 -- the requester blocked, its DMA faulting -- until
 * iommu_arch_attach; translation is enabled only once that holds. Each VM
 * with a device has one domain: a 4-level second-level table built by
 * svm/npt.c's walker in vtd_fmt from this file's own pool, domain id =
 * VM id + 1 (0 is reserved under caching mode). Invalidation is queued
 * (ACRN does the same; register-based invalidation is optional on recent
 * units and absent in scalable mode): every hook ends with a global
 * context-cache and IOTLB invalidation and a wait descriptor; each batch
 * waits for its own completion under qi_lock (below), so the 256-entry
 * queue never fills. Table writes are flushed from the caches
 * (clflush) whatever ECAP.C says: QEMU and many client units do not snoop
 * their page walks. A new table page is flushed before the entry naming it
 * is stored (vtd_publish): a dirty line may be evicted at any time, and the
 * unit must not find the page's previous contents behind that entry.
 *
 * interrupt remapping is on, compatibility-format
 * interrupts blocked (CFI = 0). A device's MSI -- a DMA write to
 * 0xFEExxxxx -- is not translated by the second-level table; it is an
 * interrupt request, and with remapping on it needs a present IRTE whose
 * source id is its own. Handles 0-23 are the I/O APIC's pins (written by
 * x86_iommu_rte when ioapic.c routes a pin), each checked against the I/O
 * APIC's source id. ADR-0044: handle 24 + k is MSI binding slot
 * k, present only while bound (x86_iommu_msi), checked against its
 * device's BDF; any other MSI of a passed-through device is blocked and
 * recorded as a fault, as AMD-Vi aborts it. The queue is shared by the
 * hooks (under iommu.c's table lock) and x86_iommu_rte / x86_iommu_msi
 * (under ptdev_lock): qi_lock, a leaf, serializes them.
 */
#include <types.h>
#include <spinlock.h>
#include <printk.h>
#include <iommu.h>
#include <vm.h>
#include <cpu.h>
#include <percpu.h>
#include <pgpool.h>
#include <hv_timer.h>
#include "../common/acpi.h"
#include "../common/vendor.h"
#include "../common/pci.h"
#include "../common/x86.h"
#include "../common/ioapic.h"
#include "vtd_tbl.h"

#define R_CAP    0x08U
#define R_ECAP   0x10U
#define R_GCMD   0x18U
#define R_GSTS   0x1CU
#define R_RTADDR 0x20U
#define R_FSTS   0x34U
#define R_FECTL  0x38U
#define R_IQT    0x88U
#define R_IQA    0x90U
#define R_IRTA   0xB8U

#define G_TE     (1U << 31)     /* GCMD / GSTS: translation */
#define G_SRTP   (1U << 30)     /* GCMD: set root table pointer; GSTS: done */
#define G_QIE    (1U << 26)     /* queued invalidation */
#define G_IRE    (1U << 25)     /* interrupt remapping */
#define G_SIRTP  (1U << 24)     /* GCMD: set interrupt remapping table pointer; GSTS: done */
#define G_CFI    (1U << 23)     /* compatibility-format interrupts pass through */
#define FS_PFO   (1U << 0)
#define FS_PPF   (1U << 1)
#define FS_ERR   0x71U          /* PFO, IQE, ICE, ITE: write 1 to clear */
#define FECTL_IM (1U << 31)

#define CAP_RWBF       (1ULL << 4)
#define CAP_SAGAW_4LVL (1ULL << 10)     /* 48-bit, 4-level tables */
#define CAP_SLLPS_2M   (1ULL << 34)
#define ECAP_QI        (1ULL << 1)
#define ECAP_IR        (1ULL << 3)

#define SPIN_MAX      100000000U
#define REG_LIMIT     (0x100000000ULL - 0x1000U)    /* a 4 KB register page below 4 GB */
#define QUEUE         4096U             /* 256 descriptors of 16 bytes, IQA.QS = 0 */
#define D_CC_GLOBAL   (0x1ULL | (1ULL << 4))
#define D_IOTLB_GLOBAL (0x2ULL | (1ULL << 4) | (1ULL << 6) | (1ULL << 7))  /* DW, DR: drain */
#define D_WAIT_SW     (0x5ULL | (1ULL << 5))
#define D_IEC_GLOBAL  0x4ULL
#define IRT_N         256U              /* IRTA.S = 7: 2^(S + 1) entries, one page */
#define IRT_S         7U
#define IRT_MSI       IOAPIC_PINS_MAX   /* handle of MSI slot 0 */

_Static_assert(IRT_MSI + X86_MSI_VECS <= IRT_N, "an IRTE per MSI binding slot");

/* As amd_iommu.c's: a post-launched VM's scattered 4 KB pages. */
#ifndef CONFIG_IOMMU_POOL_PAGES
#define CONFIG_IOMMU_POOL_PAGES 96U
#endif

static u64 root_tbl[256][2] __attribute__((aligned(4096)));
static u64 ctx_tbl[256][256][2] __attribute__((aligned(4096)));     /* 1 MB: every bus */
static u64 queue[QUEUE / 8U] __attribute__((aligned(4096)));
static u64 irt[IRT_N][2] __attribute__((aligned(4096)));
static volatile u32 qi_stat;
static struct spinlock qi_lock = SPINLOCK_INIT;
static u16 ioapic_sid;
static u64 pool_mem[CONFIG_IOMMU_POOL_PAGES][512] __attribute__((aligned(4096)));
static struct pg_pool pool;
static u64 *roots[NR_VMS];
static volatile u8 *mmio;
static u32 gcmd, qi_tail, fro, nfr;
static bool on;
static struct hv_timer fault_poll;

static u64  pa(const volatile void *p) { return (u64)(uintptr_t)p; }
static u32  rd32(u32 r)        { return *(volatile u32 *)(mmio + r); }
static u64  rd64(u32 r)        { return *(volatile u64 *)(mmio + r); }
static void wr32(u32 r, u32 v) { *(volatile u32 *)(mmio + r) = v; }
static void wr64(u32 r, u64 v) { *(volatile u64 *)(mmio + r) = v; }
static u16  domid(const struct vm *m) { return (u16)(m->id + 1U); }

static void flush(const volatile void *p, u64 len)
{
    for (u64 a = pa(p) & ~63ULL; a < pa(p) + len; a += 64U) {
        __asm__ volatile("clflush (%0)" :: "r"(a) : "memory");
    }
    __asm__ volatile("mfence" ::: "memory");
}

void vtd_publish(const u64 *t)
{
    flush(t, 4096U);
}

/* A unit that never answers halts the host: returning would let a caller
 * free a domain's tables while the unit may still walk them (ACRN asserts,
 * amd_iommu.c halts the same way). */
static void spin(u32 n, const char *what)
{
    if (n == SPIN_MAX) {
        printk("[hv] BUG: VT-d: %s never completed (fault status 0x%x), halting\n", what,
               (unsigned)rd32(R_FSTS));
        cpu_arch_halt();
    }
    __asm__ volatile("pause");
}

/* GCMD is write-only: write the shadow with `bit` changed, then wait for
 * GSTS to follow. */
static void gcmd_set(u32 bit, bool set)
{
    gcmd = set ? (gcmd | bit) : (gcmd & ~bit);
    wr32(R_GCMD, gcmd);
    for (u32 n = 0U; ((rd32(R_GSTS) & bit) != 0U) != set; n++) {
        spin(n, "a global command");
    }
}

static void qi(u64 lo, u64 hi)
{
    queue[qi_tail / 8U] = lo;
    queue[(qi_tail / 8U) + 1U] = hi;
    qi_tail = (qi_tail + 16U) % QUEUE;
    __asm__ volatile("" ::: "memory");      /* the descriptor before the tail (x86 orders stores) */
    wr64(R_IQT, qi_tail);
}

/* End a batch with a wait descriptor and spin until the unit has done
 * it. The caller holds qi_lock. */
static void qi_wait(void)
{
    qi_stat = 0U;
    qi(D_WAIT_SW | (1ULL << 32), pa(&qi_stat));
    for (u32 n = 0U; qi_stat == 0U; n++) {
        spin(n, "an invalidation wait");
    }
}

/* Forget every cached context entry and translation, and wait until the
 * unit has (and has drained the DMA it translated with them). Global: the
 * hooks run at assignment, destruction and a post-launched VM's
 * MEM_REGION, none of them hot. */
static void inval_all(void)
{
    spin_lock(&qi_lock);
    qi(D_CC_GLOBAL, 0U);
    qi(D_IOTLB_GLOBAL, 0U);
    qi_wait();
    spin_unlock(&qi_lock);
}

/* Forget every cached IRTE (global: a pin is routed at VM creation and when
 * a vCPU on another pCPU ends its interrupt, an MSI bound when a guest
 * programs it; none is hot). */
static void inval_iec(void)
{
    spin_lock(&qi_lock);
    qi(D_IEC_GLOBAL, 0U);
    qi_wait();
    spin_unlock(&qi_lock);
}

/*
 * shortcut: fault records are polled at 100 Hz on pCPU0, and one overflow
 * is reported once (a looping device would repeat it). Take the unit's
 * fault event MSI when a board's devices fault often enough to lose
 * records that matter.
 */
static void fault_drain(struct hv_timer *t)
{
    static bool ovf_told;
    u32 fs = rd32(R_FSTS);

    for (u32 n = 0U; ((fs & FS_PPF) != 0U) && (n < nfr) && (((fs >> 8) & 0xFFU) < nfr); n++) {
        u32 r = fro + (((fs >> 8) & 0xFFU) * 16U);      /* FRI: the record */
        struct vtd_fault f;

        vtd_fault_decode(rd64(r), rd64(r + 8U), &f);
        wr32(r + 12U, 1U << 31);            /* F: write 1 to clear */
        if (f.f && f.intr) {
            const char *who;
            u32 k = iommu_fault_count(f.sid, IOMMU_FAULT_OTHER, &who);

            if (k != 0U) {
                printk("[hv] VT-d: interrupt blocked: dev 0x%x handle 0x%x reason 0x%x (%s, fault %u)\n",
                       (unsigned)f.sid, (unsigned)f.index, (unsigned)f.reason, who, (unsigned)k);
            }
        } else if (f.f) {
            iommu_fault(f.sid, f.addr, f.write);
        } else {
            /* the record was cleared under us: nothing to report */
        }
        fs = rd32(R_FSTS);
    }
    if ((fs & FS_PFO) != 0U) {
        if (!ovf_told) {
            printk("[hv] VT-d: fault records overflowed; some faults not reported\n");
        }
        ovf_told = true;
        wr32(R_FSTS, FS_PFO);
    }
    hv_timer_add(t, current_vcpu_id(), cpu_arch_now() + (cpu_arch_timer_freq() / 100U));
}

/* The first function a guest could be given that is not behind the unit
 * (it would do DMA untranslated, owned or not; pci_pt_hyp's bridges and
 * IOMMUs are never a guest's), or pci_n_pdevs. */
static u32 uncovered(const struct vtd_drhd *d)
{
    u32 i = 0U;

    while ((i < pci_n_pdevs) &&
           (pci_pt_hyp(&pci_pdevs[i]) || vtd_drhd_covers(d, pci_pdevs[i].bdf, pci_cfg_read))) {
        i++;
    }
    return i;
}

/* The DMAR's one unit, if this backend can drive it; why not is printed. */
static bool unit_ok(const u8 *dmar, struct vtd_drhd *d)
{
    bool ok = false;
    u32 u;
    u64 cap, ecap;

    if (dmar == NULL) {
        printk("x86: VT-d: none (no DMAR), no DMA passthrough\n");
    } else if ((vtd_dmar_parse(dmar, d, pci_cfg_read) != 0) || (d->base >= REG_LIMIT) || (d->n_ioapic != 1U)) {
        /* The identity map ends at 4 GB: registers above it are unreachable.
         * shortcut: one I/O APIC in the scope, taken to be ioapic.c's (the
         * MADT's first); match the scope's enumeration id to the MADT's
         * I/O APIC id when a board has more. */
        printk("[hv] VT-d: DMAR not usable (one DRHD, segment 0, below 4 GB, one I/O APIC), no DMA passthrough\n");
    } else if ((u = uncovered(d)) < pci_n_pdevs) {
        printk("[hv] VT-d: PCI %x:%x.%u is outside the DRHD's scope, no DMA passthrough\n",
               (unsigned)(pci_pdevs[u].bdf >> 8), (unsigned)((pci_pdevs[u].bdf >> 3) & 0x1FU),
               (unsigned)(pci_pdevs[u].bdf & 7U));
    } else {
        mmio = (volatile u8 *)(uintptr_t)d->base;
        cap = rd64(R_CAP);
        ecap = rd64(R_ECAP);
        /* shortcut: ACRN's floor (48-bit tables, 2 MB pages, queued
         * invalidation, interrupt remapping) and no write-buffer flushing
         * (CAP.RWBF, chipsets before 2010): such a unit is refused. */
        ok = ((cap & (CAP_SAGAW_4LVL | CAP_SLLPS_2M)) == (CAP_SAGAW_4LVL | CAP_SLLPS_2M)) &&
             ((cap & CAP_RWBF) == 0U) && ((ecap & (ECAP_QI | ECAP_IR)) == (ECAP_QI | ECAP_IR));
        if (!ok) {
            printk("[hv] VT-d: unit at 0x%lx not usable (cap 0x%lx ecap 0x%lx: needs 4-level, 2 MB pages, queued invalidation, interrupt remapping), no DMA passthrough\n",
                   (unsigned long)d->base, (unsigned long)cap, (unsigned long)ecap);
        }
        fro = (u32)((cap >> 24) & 0x3FFU) * 16U;
        nfr = (u32)((cap >> 40) & 0xFFU) + 1U;
        ioapic_sid = d->ioapic_sid;
    }
    return ok;
}

/* Every requester blocked, every interrupt handle empty, then interrupt
 * remapping and translation on. */
static void enable(void)
{
    /* Firmware may have left translation, the queue or interrupt
     * remapping on: everything off before the tables change. The shadow
     * starts from GSTS without its one-shot bits (ACRN's 0x96FFFFFF).
     * CFI stays off: once IRE is on, a compatibility-format interrupt --
     * what a guest would program its device's MSI with -- is blocked. */
    gcmd = rd32(R_GSTS) & 0x96FFFFFFU;
    gcmd_set(G_TE, false);
    gcmd_set(G_QIE, false);
    gcmd_set(G_IRE, false);
    gcmd_set(G_CFI, false);
    for (u32 b = 0U; b < 256U; b++) {
        root_tbl[b][0] = pa(ctx_tbl[b]) | 1U;
    }
    flush(root_tbl, sizeof(root_tbl));
    flush(ctx_tbl, sizeof(ctx_tbl));
    wr32(R_FECTL, FECTL_IM);                /* polled, no fault MSI */
    wr32(R_FSTS, FS_ERR);
    wr64(R_RTADDR, pa(root_tbl));           /* TTM = 0: legacy mode */
    wr32(R_GCMD, gcmd | G_SRTP);
    for (u32 n = 0U; (rd32(R_GSTS) & G_SRTP) == 0U; n++) {
        spin(n, "the root table pointer");
    }
    wr64(R_IQA, pa(queue));                 /* QS = 0, 128-bit descriptors */
    wr64(R_IQT, 0U);
    qi_tail = 0U;
    gcmd_set(G_QIE, true);
    /* Firmware may have left translations cached: forget them before
     * anything relies on the tables. */
    inval_all();
    /* ioapic.c masked every pin before this (smp_init): no interrupt the
     * hypervisor relies on is in flight while remapping comes on. */
    flush(irt, sizeof(irt));
    wr64(R_IRTA, pa(irt) | IRT_S);          /* EIME = 0: xAPIC destinations */
    wr32(R_GCMD, gcmd | G_SIRTP);
    for (u32 n = 0U; (rd32(R_GSTS) & G_SIRTP) == 0U; n++) {
        spin(n, "the interrupt remapping table pointer");
    }
    inval_iec();
    gcmd_set(G_IRE, true);
    gcmd_set(G_TE, true);
}

void x86_iommu_init(void)
{
    static struct vtd_drhd d;

    if (unit_ok(acpi_find("DMAR"), &d) &&
        (pg_pool_init(&pool, pool_mem, CONFIG_IOMMU_POOL_PAGES) == 0)) {
        enable();
        on = true;
        fault_poll = HV_TIMER_INIT(fault_drain);
        if (cpu_arch_timer_freq() != 0U) {
            hv_timer_add(&fault_poll, current_vcpu_id(),
                         cpu_arch_now() + (cpu_arch_timer_freq() / 100U));
        }
        printk("x86: VT-d at 0x%lx: on, every requester blocked, interrupt remapping on\n",
               (unsigned long)d.base);
    }
}

/* ADR-0044: slot k's IRTE (handle 24 + k) accepts only `bdf`'s
 * requests, and only once the function is attached (its context entry
 * present), as AMD-Vi finds an attached device's table in its DTE. A
 * rebind rewrites the low half alone (vector, destination), one 64-bit
 * store: the high half (SID, SVT) is the slot's for as long as it is
 * bound. The message never changes: its handle is k's. */
int x86_iommu_msi(u16 bdf, u32 idx, u32 k, u32 apic_id, u32 vector, u64 *addr, u32 *data)
{
    u32 h = IRT_MSI + k;
    u64 e[2], a;
    int rc = -1;

    (void)idx;
    if (on && (k < X86_MSI_VECS) && ((ctx_tbl[bdf >> 8][bdf & 0xFFU][0] & 1U) != 0U)) {    /* context P */
        a = vtd_ir_msi(e, apic_id, vector, (u16)h, bdf);
        irt[h][1] = e[1];
        __asm__ volatile("" ::: "memory");
        __atomic_store_n(&irt[h][0], e[0], __ATOMIC_RELAXED);  /* P (and the new vector, destination) last */
        flush(irt[h], 16U);
        inval_iec();
        *addr = a;
        *data = 0U;
        rc = 0;
    }
    return rc;
}

void x86_iommu_msi_clear(u16 bdf, u32 idx, u32 k)
{
    u32 h = IRT_MSI + k;

    (void)bdf; (void)idx;
    if (on && (k < X86_MSI_VECS)) {
        __atomic_store_n(&irt[h][0], 0ULL, __ATOMIC_RELAXED);   /* P = 0 first: blocked */
        __asm__ volatile("" ::: "memory");
        irt[h][1] = 0U;
        flush(irt[h], 16U);
        inval_iec();
    }
}

u64 x86_iommu_rte(u32 pin, u64 rte)
{
    u64 e[2], out = rte;

    if (on && (pin < IRT_N)) {
        out = vtd_ir_ioapic(e, rte, (u16)pin, ioapic_sid);
        irt[pin][1] = e[1];
        __asm__ volatile("" ::: "memory");
        irt[pin][0] = e[0];                 /* P (and the new vector, destination) last */
        flush(irt[pin], 16U);
        inval_iec();
    }
    return out;
}

bool iommu_arch_present(void)
{
    return on;
}

int iommu_arch_map(struct vm *m, u64 gpa, u64 hpa, u64 len)
{
    u64 **r = &roots[m->id];
    bool changed = false;
    int rc = -1;

    if (on && (*r == NULL)) {
        *r = pg_pool_alloc(&pool);
    }
    if (on && (*r != NULL) &&
        (npt_map(&vtd_fmt, &pool, *r, gpa, hpa, len, VTD_SL_W, &changed) == 0)) {
        rc = 0;
    }
    flush(pool_mem, sizeof(pool_mem));
    /* A device may be attached (MEM_REGION), and a unit in caching mode
     * may have cached the entries this filled in as not present. */
    if (on) {
        inval_all();
    }
    return rc;
}

int iommu_arch_unmap(struct vm *m, u64 gpa, u64 len)
{
    u64 *r = roots[m->id];
    bool changed = false;
    int rc = -1;

    if ((r != NULL) && (npt_unmap(&vtd_fmt, &pool, r, gpa, len, &changed) == 0)) {
        rc = 0;
    }
    flush(pool_mem, sizeof(pool_mem));
    inval_all();                            /* a split may have changed it, even on failure */
    return rc;
}

void iommu_arch_unmap_all(struct vm *m)
{
    u64 *r = roots[m->id];

    if (r != NULL) {
        inval_all();
        npt_teardown(&pool, r);
        pg_pool_free(&pool, r);
        roots[m->id] = NULL;
    }
}

int iommu_arch_attach(struct vm *m, u32 dev)
{
    u64 *r = roots[m->id], e[2], *ce;
    int rc = -1;

    if (on && (r == NULL)) {
        r = pg_pool_alloc(&pool);           /* an empty domain: no RAM mapped yet */
        roots[m->id] = r;
        if (r != NULL) {
            flush(r, 4096U);                /* zeroed in the cache, maybe not in memory */
        }
    }
    if (on && (r != NULL) && (dev <= 0xFFFFU)) {
        ce = ctx_tbl[dev >> 8][dev & 0xFFU];
        vtd_ctx_attach(e, r, domid(m));
        ce[1] = e[1];
        __asm__ volatile("" ::: "memory");
        ce[0] = e[0];                       /* translation switches on here */
        flush(ce, 16U);
        inval_all();
        rc = 0;
    }
    return rc;
}

void iommu_arch_detach(u32 dev)
{
    u64 *ce = ctx_tbl[(dev >> 8) & 0xFFU][dev & 0xFFU];

    ce[0] = 0U;                             /* P = 0 first: blocked */
    __asm__ volatile("" ::: "memory");
    ce[1] = 0U;
    flush(ce, 16U);
    inval_all();                            /* its cached translations too */
}
