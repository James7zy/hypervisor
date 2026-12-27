/* SPDX-License-Identifier: BSD-3-Clause */
/* a passed-through function's configuration space as its VM sees
 * it -- BAR sizing and immobility, the command register mask, the
 * dropped header writes and the capabilities passed through -- against a
 * fake device. The MSI / MSI-X shadow, the trapped MSI-X table,
 * the BAR mapping around it and the quiesce, against a fake BAR, second
 * stage, MMIO bus and binding table (ptdev). */
#include <string.h>
#include "host_test.h"
#include <pci.h>
#include <mmio.h>
#include <ptdev.h>
#include <vm.h>
#include <hypercall.h>

int tests_run;
int tests_failed;

static u8 cs[256];              /* the device's configuration space */

static u32 writes;

u32 pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    u32 v = 0;

    (void)bdf;
    memcpy(&v, cs + off, size);
    return v;
}

void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    (void)bdf;
    memcpy(cs + off, &val, size);
    writes++;
}

static void put32(u32 off, u32 v) { memcpy(cs + off, &v, 4); }
static u32 get32(u32 off) { u32 v; memcpy(&v, cs + off, 4); return v; }

/* pci.c's SR-IOV records (pt_pci_test covers them): none here. */
struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
struct pci_sriov pci_sriovs[PCI_SRIOV_MAX];
struct pci_sriov *pci_sriov_of(u16 bdf) { (void)bdf; return NULL; }
void pci_scan_caps(struct pci_pdev *p) { (void)p; }
void pci_sriov_ctl(struct pci_sriov *s, u16 vbdf, u32 want) { (void)s; (void)vbdf; (void)want; }
void pci_sriov_restore(const struct pci_sriov *s) { (void)s; }
/* the quiesce's reset (pt_pci_test covers it): none of these has one */
int printk(const char *fmt, ...) { (void)fmt; return 0; }
static u64 now_t;
u64 cpu_arch_now(void) { return now_t += 1000U; }
u64 cpu_arch_timer_freq(void) { return 1000000U; }

/* BAR0 of the MSI-X function, 64 KB at BAR_PA. */
#define BAR_PA 0xFE800000ULL
static u8 bar[0x10000];
static u32 bar_bad;                     /* accesses outside it, or not decoded */

u32 pci_bar_read32(u64 pa)
{
    u32 v = 0;

    if (pa < BAR_PA || pa + 4U > BAR_PA + sizeof(bar) || (get32(0x04) & 2U) == 0U)
        bar_bad++;
    else
        memcpy(&v, bar + (pa - BAR_PA), 4);
    return v;
}

void pci_bar_write32(u64 pa, u32 val)
{
    if (pa < BAR_PA || pa + 4U > BAR_PA + sizeof(bar) || (get32(0x04) & 2U) == 0U)
        bar_bad++;
    else
        memcpy(bar + (pa - BAR_PA), &val, 4);
}

static u32 bar32(u32 off) { u32 v; memcpy(&v, bar + off, 4); return v; }
static void bar_put(u32 off, u32 v) { memcpy(bar + off, &v, 4); }

/* A log of the second stage, the bus and the binding table, in order. */
static char log_[512];

static void note(const char *fmt, unsigned long long a, unsigned long long b)
{
    size_t n = strlen(log_);

    snprintf(log_ + n, sizeof(log_) - n, fmt, a, b);
}

static bool log_is(const char *want)
{
    bool ok = strcmp(log_, want) == 0;

    if (!ok)
        printf("  log \"%s\", want \"%s\"\n", log_, want);
    log_[0] = '\0';
    return ok;
}

static int map_fail, reg_fail;
static u32 map_fail_at, map_calls;      /* the map_fail_at-th MAP fails (1-based; 0 none) */
static u32 reg_fail_at, reg_calls;      /* the same for the bus */
static mmio_handler_t trap;
static void *trap_ctx;

int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    (void)m; (void)prot;
    if (op == HC_MEM_OP_MAP && ipa != pa)
        note("BAD%llx%llx ", ipa, pa);
    note(op == HC_MEM_OP_MAP ? "M%llx+%llx " : "U%llx+%llx ", ipa - BAR_PA, len);
    if (op == HC_MEM_OP_MAP && map_fail_at != 0U && ++map_calls == map_fail_at) {
        map_calls = 0;
        return -1;
    }
    return op == HC_MEM_OP_MAP ? map_fail : 0;
}

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m;
    note("R%llx+%llx ", base - BAR_PA, len);
    trap = h;
    trap_ctx = ctx;
    if (reg_fail_at != 0U && ++reg_calls == reg_fail_at) {
        reg_calls = 0;
        return -1;
    }
    return reg_fail;
}

int mmio_bus_unregister(struct vm *m, u64 base)
{
    (void)m;
    note("X%llx ", base - BAR_PA, 0);
    return 0;
}

/* The binding table: what pci_vdev asked, and the device's state then. */
static int set_rc = 1;
static u32 set_n, set_idx, clear_n, released_n;
static u64 set_addr, set_addrs[4];
static u32 set_data, set_datas[4], hw_at_clear, cmd_at_release, msi_at_release, msix_at_release;

int ptdev_msi_set(struct vm *m, u16 bdf, u32 idx, u64 addr, u32 data, u64 *paddr, u32 *pdata)
{
    (void)m; (void)bdf;
    if (set_n < 4U) {                   /* every call's message, the first four */
        set_addrs[set_n] = addr;
        set_datas[set_n] = data;
    }
    set_n++;
    set_idx = idx;
    set_addr = addr;
    set_data = data;
    *paddr = 0x1FEE00000ULL + idx;           /* bits above 32 reach the device */
    *pdata = 0x48U + idx;
    return set_rc;
}

/* the INTx line bound to the function's VM: this one only */
static u32 bound_line;
bool ptdev_bound(const struct vm *m, u32 phys) { (void)m; return phys != 0U && phys == bound_line; }

void ptdev_msi_clear(struct vm *m, u16 bdf, u32 idx)
{
    (void)m; (void)bdf; (void)idx;
    clear_n++;
    hw_at_clear = get32(0x40) >> 16;
}

void ptdev_msi_release_dev(struct vm *m, u16 bdf)
{
    (void)m; (void)bdf;
    released_n++;
    cmd_at_release = get32(0x04) & 0xFFFFU;
    msi_at_release = get32(0x40) >> 16;
    msix_at_release = get32(0x50) >> 16;
}

/* edu-like: BAR0 32-bit 1 MB, BAR1 io 32 B, BAR2/3 a 64-bit prefetchable
 * 8 GB, a ROM BAR the firmware left set, a capability at 0x40. */
static const struct pci_pdev dev = {
    .bdf = 0x20,
    .bar = { { 0xFE800000U, 0x100000U, false, false }, { 0xC000U, 0x20U, true, false },
             { 0x800000000ULL, 0x200000000ULL, false, true } },
};

static void reset(void)
{
    memset(cs, 0, sizeof(cs));
    put32(0x00, 0x11E81234U);
    put32(0x04, 0x02100003U);           /* status: caps, a pending error; I/O | Memory */
    put32(0x10, 0xFE800000U);
    put32(0x14, 0xC001U);
    put32(0x18, 0x0000000CU);           /* 64-bit prefetchable, low half */
    put32(0x1C, 0x8U);
    put32(0x30, 0xFEB00001U);
    put32(0x40, 0x00005005U);
    writes = 0;
}

static void test_bars(void)
{
    struct pci_vdev v = { .p = &dev, .vbdf = 0x20 };

    reset();
    TEST_ASSERT(pci_vdev_read(&v, 0x00, 4) == 0x11E81234U);
    TEST_ASSERT(pci_vdev_read(&v, 0x02, 2) == 0x11E8U && pci_vdev_read(&v, 0x01, 1) == 0x12U);
    /* Sizing: all ones, read the mask, restore, read the base. */
    pci_vdev_write(&v, 0x10, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFFF00000U);
    pci_vdev_write(&v, 0x10, 4, 0xFE800000U);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFE800000U);
    pci_vdev_write(&v, 0x14, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x14, 4) == 0xFFFFFFE1U);              /* io, flag kept */
    pci_vdev_write(&v, 0x18, 4, 0xFFFFFFFFU);
    pci_vdev_write(&v, 0x1C, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x18, 4) == 0x0000000CU);              /* 8 GB: low half 0 */
    TEST_ASSERT(pci_vdev_read(&v, 0x1C, 4) == 0xFFFFFFFEU);
    pci_vdev_write(&v, 0x20, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x20, 4) == 0U);                       /* not implemented */
    /* Moving, or a partial write: the base stays, nothing reaches the device. */
    pci_vdev_write(&v, 0x10, 4, 0x10000000U);
    pci_vdev_write(&v, 0x12, 2, 0xFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFE800000U);
    TEST_ASSERT(writes == 0U);
    /* The ROM BAR reads 0 and cannot be set. */
    TEST_ASSERT(pci_vdev_read(&v, 0x30, 4) == 0U);
    pci_vdev_write(&v, 0x30, 4, 0xFFFFFFFFU);
    TEST_ASSERT(pci_vdev_read(&v, 0x30, 4) == 0U && writes == 0U);
}

static void test_cmd(void)
{
    struct pci_vdev v = { .p = &dev, .vbdf = 0x20 };

    reset();
    /* Every command bit and every status bit: only Memory, Bus Master and
     * INTx Disable change; the status half is never written (RW1C). */
    pci_vdev_write(&v, 0x04, 4, 0xFFFF0000U | 0x0546U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 4) == 0x02100407U);
    pci_vdev_write(&v, 0x04, 2, 0x0000U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 4) == 0x02100001U);
    /* Byte writes: the high command byte alone (INTx Disable) leaves the
     * low byte; a status-only write does nothing. */
    pci_vdev_write(&v, 0x05, 1, 0x04U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0401U);
    writes = 0;
    pci_vdev_write(&v, 0x06, 2, 0xFFFFU);
    TEST_ASSERT(writes == 0U && pci_vdev_read(&v, 0x06, 2) == 0x0210U);
    /* seen away from its host BDF, INTx Disable stays set. */
    v.vbdf = 0x40;
    pci_vdev_write(&v, 0x04, 2, 0x0006U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0407U);              /* I/O Space is the host's */
    /* unless its line is its VM's now; given away, forced again */
    v.intx = 38;
    pci_vdev_write(&v, 0x04, 2, 0x0006U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0407U);
    bound_line = 38;
    pci_vdev_write(&v, 0x04, 2, 0x0006U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0007U);
    bound_line = 0;
    pci_vdev_write(&v, 0x04, 2, 0x0006U);
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0407U);
}

/* A reset the guest started cleared the BARs: Memory Space on puts them
 * back before decoding starts; already on, nothing is rewritten. */
static void test_restore(void)
{
    struct pci_vdev v = { .p = &dev, .vbdf = 0x20 };

    reset();
    put32(0x04, 0x00100000U);
    put32(0x10, 0);
    put32(0x18, 0x0000000CU);
    put32(0x1C, 0);
    pci_vdev_write(&v, 0x04, 2, 0x0006U);
    TEST_ASSERT(pci_vdev_read(&v, 0x10, 4) == 0xFE800000U);
    /* The fake has no read-only type bits: compare the address only. */
    TEST_ASSERT((pci_vdev_read(&v, 0x18, 4) & ~0xFU) == 0U && pci_vdev_read(&v, 0x1C, 4) == 0x8U);
    TEST_ASSERT(pci_vdev_read(&v, 0x14, 4) == 0xC000U);                  /* io: base */
    TEST_ASSERT(pci_vdev_read(&v, 0x04, 2) == 0x0006U);
    put32(0x10, 0);
    writes = 0;
    pci_vdev_write(&v, 0x04, 2, 0x0002U);
    TEST_ASSERT(writes == 1U && pci_vdev_read(&v, 0x10, 4) == 0U);
}

/* PCIe capability at 0x50 (chained from 0x40): Max_Payload_Size, Phantom
 * Functions and ARI Forwarding keep the device's values; the rest of
 * Device Control (Initiate FLR here) goes through. */
static void test_pcie(void)
{
    struct pci_vdev v = { .p = &dev, .vbdf = 0x20 };

    reset();
    put32(0x34, 0x40U);
    put32(0x40, 0x00005005U);           /* MSI, next 0x50 */
    put32(0x50, 0x00020010U);           /* PCIe */
    put32(0x58, 0x00000020U);           /* DevCtl: MPS 256 B */
    put32(0x78, 0x00000020U);           /* DevCtl2: ARI on */
    pci_vdev_write(&v, 0x58, 2, 0x82A0U);               /* FLR, MPS 512 B, phantom */
    TEST_ASSERT(pci_vdev_read(&v, 0x58, 2) == 0x8020U);
    pci_vdev_write(&v, 0x58, 4, 0xFFFF0000U);           /* MPS 128 B, status written */
    TEST_ASSERT(pci_vdev_read(&v, 0x58, 4) == 0xFFFF0020U);
    pci_vdev_write(&v, 0x59, 1, 0x02U);                 /* phantom alone */
    TEST_ASSERT(pci_vdev_read(&v, 0x58, 2) == 0x0020U);
    pci_vdev_write(&v, 0x78, 1, 0x00U);
    TEST_ASSERT(pci_vdev_read(&v, 0x78, 1) == 0x20U);
    /* A capability at 0x42 that is not Device Control (and not an MSI the
     * scan recorded): written as is. */
    pci_vdev_write(&v, 0x42, 2, 0x0081U);
    TEST_ASSERT(pci_vdev_read(&v, 0x40, 4) == 0x00815005U);
}

static void test_rest(void)
{
    struct pci_vdev v = { .p = &dev, .vbdf = 0x20 };

    reset();
    /* The rest of the header is dropped: interrupt line, latency, BIST. */
    pci_vdev_write(&v, 0x3C, 1, 0x0BU);
    pci_vdev_write(&v, 0x0C, 4, 0xFFFFFFFFU);
    TEST_ASSERT(writes == 0U && pci_vdev_read(&v, 0x3C, 1) == 0U);
    /* Capabilities pass through at the size written. */
    pci_vdev_write(&v, 0x42, 2, 0x0081U);
    TEST_ASSERT(writes == 1U && pci_vdev_read(&v, 0x40, 4) == 0x00815005U);
}

/* MSI at 0x40 (64-bit, 8 vectors capable), MSI-X at 0x50 (64 vectors,
 * table in BAR0 at 0x2000, PBA at 0x3000). */
static const struct pci_pdev mdev = {
    .bdf = 0x20,
    .bar = { { BAR_PA, 0x10000U, false, false } },
    .msi = 0x40, .msi_ctl = 0x0086U,
    .msix = 0x50, .msix_n = 64, .msix_tbl = 0x2000U, .msix_pba = 0x3000U,
};

static void mreset(void)
{
    reset();
    put32(0x34, 0x40U);
    put32(0x40, 0x00A65005U);           /* MSI, next 0x50; firmware left MME 2 */
    put32(0x44, 0xAAAAAAA0U);           /* what firmware left */
    put32(0x50, 0x003F0011U);           /* MSI-X, Table Size 64 */
    put32(0x54, 0x2000U);
    put32(0x58, 0x3000U);
    memset(bar, 0, sizeof(bar));
    for (u32 i = 0; i < 64U; i++)
        bar_put(0x2000U + 16U * i + 12U, 0x00010001U);   /* masked; a reserved bit */
    bar_put(0x3000, 0x5U);              /* pending: vectors 0 and 2 */
    log_[0] = '\0';
    set_rc = 1;
    set_n = clear_n = released_n = bar_bad = 0;
    writes = 0;
}

static void test_msi(void)
{
    struct pci_vdev v = { .p = &mdev, .vbdf = 0x20 };

    mreset();
    v.msix[0].ctl = 1;
    /* Control: Multiple Message Capable reads 0, 64-bit is the device's. */
    TEST_ASSERT(pci_vdev_read(&v, 0x40, 4) == 0x00805005U);
    TEST_ASSERT(pci_vdev_read(&v, 0x42, 2) == 0x0080U && pci_vdev_read(&v, 0x41, 1) == 0x50U);
    /* Address and data are the guest's: nothing reaches the device. */
    pci_vdev_write(&v, 0x44, 4, 0xFEE01003U);
    pci_vdev_write(&v, 0x48, 4, 0x1U);
    pci_vdev_write(&v, 0x4C, 2, 0x4041U);
    TEST_ASSERT(writes == 0U && get32(0x44) == 0xAAAAAAA0U);
    TEST_ASSERT(pci_vdev_read(&v, 0x44, 4) == 0xFEE01000U && pci_vdev_read(&v, 0x48, 4) == 1U);
    TEST_ASSERT(pci_vdev_read(&v, 0x4C, 4) == 0x4041U && pci_vdev_read(&v, 0x4D, 1) == 0x40U);
    TEST_ASSERT(set_n == 0U);
    /* Enable, asking for 4 vectors: bound once; the device gets the
     * hypervisor's message and one vector. */
    pci_vdev_write(&v, 0x42, 2, 0x0021U);
    TEST_ASSERT(set_n == 1U && set_idx == PCI_MSI_IDX && set_addr == 0x1FEE01000ULL && set_data == 0x4041U);
    TEST_ASSERT(get32(0x44) == 0xFEE00000U + PCI_MSI_IDX && get32(0x48) == 1U &&
                (get32(0x4C) & 0xFFFFU) == 0x48U + PCI_MSI_IDX);
    TEST_ASSERT(get32(0x40) >> 16 == 0x0087U);                      /* Enable, MME 0 */
    TEST_ASSERT(pci_vdev_read(&v, 0x42, 2) == 0x0081U);             /* MME reads 0 */
    /* The guest moves it: rebound, the device left alone. */
    set_rc = 0;
    writes = 0;
    pci_vdev_write(&v, 0x4C, 2, 0x4042U);
    TEST_ASSERT(set_n == 2U && set_data == 0x4042U && writes == 0U);
    /* A message the arch refuses: the device's MSI goes off, the guest
     * still reads its own; a good one later turns it on again. */
    set_rc = -1;
    pci_vdev_write(&v, 0x44, 4, 0x1000U);
    TEST_ASSERT(get32(0x40) >> 16 == 0x0086U && pci_vdev_read(&v, 0x42, 2) == 0x0081U);
    set_rc = 1;
    pci_vdev_write(&v, 0x44, 4, 0xFEE02000U);
    TEST_ASSERT(get32(0x40) >> 16 == 0x0087U);
    /* Disable: the device's MSI off before the binding goes. */
    pci_vdev_write(&v, 0x42, 1, 0x00U);
    TEST_ASSERT(clear_n == 1U && (hw_at_clear & 1U) == 0U && get32(0x40) >> 16 == 0x0086U);
    pci_vdev_write(&v, 0x44, 4, 0xFEE03000U);
    TEST_ASSERT(set_n == 4U && clear_n == 1U);                      /* off: shadow only */
    /* Refused when enabled: the device stays off, its message untouched. */
    set_rc = -1;
    put32(0x44, 0xAAAAAAA0U);
    pci_vdev_write(&v, 0x40, 4, 0x00015005U);
    TEST_ASSERT(get32(0x40) >> 16 == 0x0086U && get32(0x44) == 0xAAAAAAA0U);
}

/* 32-bit MSI with per-vector masking: data at 0x48; Mask (0x4C) and
 * Pending (0x50) are the device's. */
static void test_msi_pvm(void)
{
    static const struct pci_pdev pdev = { .bdf = 0x20, .msi = 0x40, .msi_ctl = 0x0100U };
    struct pci_vdev v = { .p = &pdev, .vbdf = 0x20 };

    reset();
    put32(0x40, 0x01000005U);
    put32(0x50, 0x2U);
    pci_vdev_write(&v, 0x48, 2, 0x4041U);
    pci_vdev_write(&v, 0x4C, 4, 0x1U);
    TEST_ASSERT(pci_vdev_read(&v, 0x48, 4) == 0x4041U && get32(0x48) == 0U);
    TEST_ASSERT(get32(0x4C) == 1U && pci_vdev_read(&v, 0x4C, 4) == 1U);
    TEST_ASSERT(pci_vdev_read(&v, 0x50, 4) == 2U && pci_vdev_read(&v, 0x42, 2) == 0x0100U);
}

/* A trapped access at BAR offset `off`. */
static u64 mm(struct pci_vdev *v, u32 off, u8 size, bool wr, u64 data)
{
    struct mmio_access a = { .addr = BAR_PA + off, .size = size, .is_write = wr, .data = data };

    TEST_ASSERT(trap(&a, v) == 0);
    return a.data;
}

static void test_msix_map(void)
{
    struct pci_vdev v;
    struct pci_pdev two = mdev;
    struct vm m;

    mreset();
    /* Table and PBA in neighbouring pages: one hole, mapped around it,
     * one trapped region; the shadow starts masked. */
    TEST_ASSERT(pci_vdev_assign(&v, &m, &mdev) == 0);
    TEST_ASSERT(log_is("M0+2000 M4000+c000 R2000+2000 "));
    TEST_ASSERT(v.p == &mdev && v.m == &m && trap_ctx == &v && v.msix[31].ctl == 1U);
    pci_vdev_release(&v);
    TEST_ASSERT(log_is("U0+2000 U4000+c000 X2000 ") && v.p == NULL);
    /* PBA first and apart: two holes, three ranges, two regions. */
    two.msix_tbl = 0x8000U;
    two.msix_pba = 0x1000U;
    TEST_ASSERT(pci_vdev_assign(&v, &m, &two) == 0);
    TEST_ASSERT(log_is("M0+1000 M2000+6000 M9000+7000 R1000+1000 R8000+1000 "));
    pci_vdev_drop(&v);
    TEST_ASSERT(log_is("X1000 X8000 ") && v.p == NULL);
    pci_vdev_drop(&v);                                  /* empty: nothing */
    TEST_ASSERT(log_is(""));
    /* The PBA in another BAR: a hole in each. */
    two.bar[2] = (struct pci_bar){ BAR_PA + 0x10000U, 0x1000U, false, false };
    two.msix_tbl = 0x0U;
    two.msix_pba = 0x2U;
    TEST_ASSERT(pci_vdev_assign(&v, &m, &two) == 0);
    TEST_ASSERT(log_is("M1000+f000 R0+1000 R10000+1000 "));
    pci_vdev_drop(&v);
    log_[0] = '\0';
    /* The second stage refuses: only the ranges that were mapped are
     * unmapped (another mapping may sit in the rest) -- none when the first
     * fails, the first when the second does -- and nothing is registered
     * or unregistered; the bus refuses: both ranges unmapped, and only the
     * regions it took unregistered (another device's trap may sit there). */
    map_fail = -1;
    TEST_ASSERT(pci_vdev_assign(&v, &m, &mdev) == -1 && v.p == NULL);
    TEST_ASSERT(log_is("M0+2000 "));
    map_fail = 0;
    map_fail_at = 2;
    TEST_ASSERT(pci_vdev_assign(&v, &m, &mdev) == -1 && v.p == NULL);
    TEST_ASSERT(log_is("M0+2000 M4000+c000 U0+2000 "));
    map_fail_at = 0;
    reg_fail = -1;
    TEST_ASSERT(pci_vdev_assign(&v, &m, &mdev) == -1 && v.p == NULL);
    TEST_ASSERT(log_is("M0+2000 M4000+c000 R2000+2000 U0+2000 U4000+c000 "));
    reg_fail = 0;
    two.bar[2] = (struct pci_bar){ 0 };
    two.msix_tbl = 0x8000U;
    two.msix_pba = 0x1000U;
    reg_fail_at = 2;
    TEST_ASSERT(pci_vdev_assign(&v, &m, &two) == -1 && v.p == NULL);
    TEST_ASSERT(log_is("M0+1000 M2000+6000 M9000+7000 R1000+1000 R8000+1000 "
                       "U0+1000 U2000+6000 U9000+7000 X1000 "));
    reg_fail_at = 0;
}

static void test_msix(void)
{
    struct pci_vdev v;
    struct vm m;

    mreset();
    TEST_ASSERT(pci_vdev_assign(&v, &m, &mdev) == 0);
    log_[0] = '\0';
    put32(0x04, 0x0006U);                               /* decoding */
    /* Control: Table Size reads 32; Enable and Function Mask reach the
     * device too; the BIR dwords are the device's. */
    TEST_ASSERT(pci_vdev_read(&v, 0x52, 2) == 0x001FU && pci_vdev_read(&v, 0x54, 4) == 0x2000U);
    pci_vdev_write(&v, 0x53, 1, 0xC0U);
    TEST_ASSERT(pci_vdev_read(&v, 0x52, 2) == 0xC01FU && get32(0x50) >> 16 == 0xC03FU);
    pci_vdev_write(&v, 0x50, 4, 0x80000000U);
    TEST_ASSERT(pci_vdev_read(&v, 0x50, 4) == 0x801F0011U && get32(0x50) >> 16 == 0x803FU);
    /* Entry 0: address and data are the guest's; the device's untouched. */
    mm(&v, 0x2000, 4, true, 0xFEE01003U);
    mm(&v, 0x2004, 4, true, 0x1U);
    mm(&v, 0x2008, 4, true, 0x41U);
    TEST_ASSERT(mm(&v, 0x2000, 8, false, 0) == 0x1FEE01000ULL && mm(&v, 0x2008, 4, false, 0) == 0x41U);
    TEST_ASSERT(mm(&v, 0x200C, 4, false, 0) == 1U && bar32(0x2000) == 0U && set_n == 0U);
    /* Unmasked: bound, the hypervisor's message written, then unmasked
     * (the reserved bit kept). */
    mm(&v, 0x200C, 4, true, 0x0U);
    TEST_ASSERT(set_n == 1U && set_idx == 0U && set_addr == 0x1FEE01000ULL && set_data == 0x41U);
    TEST_ASSERT(bar32(0x2000) == 0xFEE00000U && bar32(0x2004) == 1U && bar32(0x2008) == 0x48U);
    TEST_ASSERT(bar32(0x200C) == 0x00010000U);
    /* Masked: the device's vector masked, the binding kept. */
    mm(&v, 0x200C, 4, true, 0x1U);
    TEST_ASSERT(bar32(0x200C) == 0x00010001U && set_n == 1U && clear_n == 0U);
    /* Moved while masked, then unmasked: the same slot follows; the
     * device's message is not rewritten. */
    set_rc = 0;
    bar_put(0x2000, 0x12345678U);
    mm(&v, 0x2008, 8, true, 0x42U);                     /* data, and unmask */
    TEST_ASSERT(set_n == 2U && set_data == 0x42U && bar32(0x2000) == 0x12345678U);
    TEST_ASSERT(bar32(0x200C) == 0x00010000U);
    /* Moved while unmasked (undefined, Linux does not): rebound too. */
    mm(&v, 0x2000, 4, true, 0xFEE02000U);
    TEST_ASSERT(set_n == 3U && set_addr == 0x1FEE02000ULL && bar32(0x200C) == 0x00010000U);
    /* A message the arch refuses: the vector stays masked. */
    set_rc = -1;
    mm(&v, 0x201C, 4, true, 0x0U);
    TEST_ASSERT(set_n == 4U && set_idx == 1U && bar32(0x201C) == 0x00010001U);
    TEST_ASSERT(mm(&v, 0x201C, 4, false, 0) == 0U);     /* the guest's view */
    /* A refused rebind of a live vector masks it. */
    mm(&v, 0x2000, 4, true, 0x1000U);
    TEST_ASSERT(bar32(0x200C) == 0x00010001U);
    set_rc = 1;
    /* Past the 32 the guest sees, outside the table, or a bad access:
     * all ones, nothing written. */
    TEST_ASSERT(mm(&v, 0x2200, 4, false, 0) == 0xFFFFFFFFU);
    mm(&v, 0x220C, 4, true, 0);
    TEST_ASSERT(mm(&v, 0x2F00, 8, false, 0) == ~0ULL && mm(&v, 0x2002, 2, false, 0) == 0xFFFFU);
    mm(&v, 0x2008, 2, true, 0x99U);
    mm(&v, 0x2004, 8, true, 0x99U);
    TEST_ASSERT(set_n == 5U && mm(&v, 0x2008, 4, false, 0) == 0x42U);
    /* The PBA reads the device; written, nothing. */
    TEST_ASSERT(mm(&v, 0x3000, 8, false, 0) == 0x5U && mm(&v, 0x3008, 4, false, 0) == ~0U);
    mm(&v, 0x3000, 4, true, 0);
    TEST_ASSERT(bar32(0x3000) == 0x5U);
    /* Decoding off: as the device would, every access is lost. */
    put32(0x04, 0x0004U);
    TEST_ASSERT(mm(&v, 0x2008, 4, false, 0) == ~0U);
    mm(&v, 0x203C, 4, true, 0);
    TEST_ASSERT(set_n == 5U && mm(&v, 0x203C, 4, false, 0) == ~0U && bar_bad == 0U);
    put32(0x04, 0x0006U);
    TEST_ASSERT(mm(&v, 0x203C, 4, false, 0) == 1U);
    pci_vdev_drop(&v);
}

/* An 8-byte table write is one write of the whole qword: on a live entry
 * it binds once, with the complete new message -- never first with the
 * new half next to the old one -- and a qword that masks the entry masks
 * the device's vector without binding. 4-byte writes bind per write. */
static void test_msix_qword(void)
{
    struct pci_vdev v;
    struct vm m;

    mreset();
    TEST_ASSERT(pci_vdev_assign(&v, &m, &mdev) == 0);
    put32(0x04, 0x0006U);                               /* decoding */
    pci_vdev_write(&v, 0x50, 4, 0x80000000U);           /* MSI-X on */
    /* Entry 2 live at 0xFEE01000 / 0x41. */
    mm(&v, 0x2020, 4, true, 0xFEE01000U);
    mm(&v, 0x2024, 4, true, 0x0U);
    mm(&v, 0x2028, 4, true, 0x41U);
    mm(&v, 0x202C, 4, true, 0x0U);
    TEST_ASSERT(set_n == 1U && set_idx == 2U && set_addr == 0xFEE01000ULL && set_data == 0x41U);
    /* Address low and high in one write: one bind, the whole address. */
    set_n = 0;
    mm(&v, 0x2020, 8, true, 0x2FEE03000ULL);
    TEST_ASSERT(set_n == 1U && set_idx == 2U && set_addrs[0] == 0x2FEE03000ULL &&
                set_datas[0] == 0x41U);
    TEST_ASSERT(bar32(0x2020) == 0xFEE00002U && bar32(0x2024) == 1U && bar32(0x2028) == 0x4AU &&
                (bar32(0x202C) & 1U) == 0U);
    /* Data and an unmasked ctl in one write: one bind, the new data. */
    set_n = 0;
    mm(&v, 0x2028, 8, true, 0x77U);
    TEST_ASSERT(set_n == 1U && set_idx == 2U && set_addrs[0] == 0x2FEE03000ULL &&
                set_datas[0] == 0x77U && (bar32(0x202C) & 1U) == 0U);
    /* Data and a masking ctl: no bind, the device's vector masked. */
    set_n = 0;
    mm(&v, 0x2028, 8, true, (1ULL << 32) | 0x55U);
    TEST_ASSERT(set_n == 0U && bar32(0x202C) == 0x00010001U);
    /* Masked, the address in one write: no bind. */
    set_n = 0;
    mm(&v, 0x2020, 8, true, 0x3FEE04000ULL);
    TEST_ASSERT(set_n == 0U && bar32(0x202C) == 0x00010001U);
    /* Data and an unmasking ctl: one bind, the new address and data. */
    set_n = 0;
    mm(&v, 0x2028, 8, true, 0x66U);
    TEST_ASSERT(set_n == 1U && set_idx == 2U && set_addrs[0] == 0x3FEE04000ULL &&
                set_datas[0] == 0x66U && (bar32(0x202C) & 1U) == 0U);
    /* 4-byte writes to the live entry: each binds, as before. */
    set_n = 0;
    mm(&v, 0x2020, 4, true, 0xFEE05000U);
    mm(&v, 0x2024, 4, true, 0x0U);
    TEST_ASSERT(set_n == 2U && set_addrs[0] == 0x3FEE05000ULL && set_addrs[1] == 0xFEE05000ULL);
    /* Exactly at the table's end (entry 32 of the 32 the guest sees):
     * 4- and 8-byte writes are dropped, no entry is synced, the device's
     * entry 32 is untouched, and the address still reads all ones. */
    set_n = 0;
    mm(&v, 0x2200, 4, true, 0xFEE06000U);
    mm(&v, 0x2200, 8, true, 0x4FEE07000ULL);
    mm(&v, 0x2208, 8, true, 0x88U);
    TEST_ASSERT(set_n == 0U && bar32(0x2200) == 0U && bar32(0x2204) == 0U && bar32(0x2208) == 0U &&
                bar32(0x220C) == 0x00010001U && v.msix[31].ctl == 1U);
    TEST_ASSERT(mm(&v, 0x2200, 8, false, 0) == ~0ULL);
    TEST_ASSERT(bar_bad == 0U);
    pci_vdev_drop(&v);
}

/* vm_reset / vm_destroy / deassign: the device stops before its bindings
 * go, and the guest sees a function after reset. */
static void test_quiesce(void)
{
    struct pci_vdev v;
    struct vm m;

    mreset();
    TEST_ASSERT(pci_vdev_assign(&v, &m, &mdev) == 0);
    put32(0x04, 0x0007U);
    pci_vdev_write(&v, 0x44, 4, 0xFEE01000U);
    pci_vdev_write(&v, 0x42, 2, 0x0001U);
    pci_vdev_write(&v, 0x52, 2, 0x8000U);
    mm(&v, 0x200C, 4, true, 0x0U);
    mm(&v, 0x2010, 4, true, 0x1234U);
    pci_vdev_write(&v, 0x10, 4, 0xFFFFFFFFU);
    TEST_ASSERT(bar32(0x200C) == 0x00010000U && get32(0x40) >> 16 == 0x0087U);
    pci_vdev_quiesce(&v);
    TEST_ASSERT(bar32(0x200C) == 0x00010001U);
    TEST_ASSERT(released_n == 1U && cmd_at_release == 0x0400U && msi_at_release == 0x0086U &&
                msix_at_release == 0x403FU);
    TEST_ASSERT((get32(0x40) >> 16 & 1U) == 0U && get32(0x50) >> 16 == 0x403FU);
    TEST_ASSERT(pci_vdev_read(&v, 0x42, 2) == 0x0080U && pci_vdev_read(&v, 0x44, 4) == 0U);
    TEST_ASSERT(pci_vdev_read(&v, 0x52, 2) == 0x001FU && v.msix[0].ctl == 1U && v.msix[1].addr == 0U);
    TEST_ASSERT(v.sizing == 0U && v.p == &mdev && v.m == &m);
    /* Decoding off, a vector unmasked: decoding goes on (BARs back, bus
     * mastering off) for the mask, then off again. */
    put32(0x04, 0x0006U);
    mm(&v, 0x200C, 4, true, 0x0U);
    put32(0x04, 0x0000U);
    put32(0x10, 0);
    pci_vdev_quiesce(&v);
    TEST_ASSERT(bar32(0x200C) == 0x00010001U && bar_bad == 0U);
    TEST_ASSERT((get32(0x10) & ~0xFU) == (u32)BAR_PA && (get32(0x04) & 7U) == 0U);
    /* none unmasked: the table is not touched, decoding stays off */
    bar_put(0x200C, 0x00010000U);
    pci_vdev_quiesce(&v);
    TEST_ASSERT(bar32(0x200C) == 0x00010000U && bar_bad == 0U && (get32(0x04) & 2U) == 0U);
    pci_vdev_drop(&v);
}

/* A write that resets the function drops the shadow and the bindings:
 * D3hot to D0 without No_Soft_Reset, the AF's FLR where it has one. */
static void test_guest_reset(void)
{
    struct pci_vdev v;
    static const struct { u32 pmcsr, af_caps, at, size, val; bool rst; } c[] = {
        { 0x0BU, 3U, 0x64U, 2U, 0x08U, false },    /* D3hot, No_Soft_Reset: to D0 */
        { 0x03U, 3U, 0x64U, 2U, 0x00U, true },     /* D3hot to D0 */
        { 0x03U, 3U, 0x64U, 2U, 0x03U, false },    /* D3hot to D3hot */
        { 0x00U, 3U, 0x64U, 2U, 0x00U, false },    /* D0 to D0 */
        { 0x03U, 3U, 0x65U, 1U, 0x00U, false },    /* not the PowerState byte */
        { 0x00U, 1U, 0x74U, 1U, 0x01U, false },    /* AF without FLR */
        { 0x00U, 3U, 0x74U, 1U, 0x01U, true },     /* AF Initiate FLR */
    };

    for (u32 i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        mreset();
        v = (struct pci_vdev){ .p = &mdev, .vbdf = 0x20 };
        put32(0x50, 0x003F6011U);       /* MSI-X, next PM at 0x60, AF at 0x70 */
        put32(0x60, 0x00037001U);
        put32(0x64, c[i].pmcsr);
        put32(0x70, c[i].af_caps << 24 | 0x13U);
        pci_vdev_write(&v, 0x44, 4, 0xFEE01000U);
        pci_vdev_write(&v, 0x42, 2, 0x0001U);
        TEST_ASSERT(set_n == 1U && (pci_vdev_read(&v, 0x42, 2) & 1U) != 0U);
        pci_vdev_write(&v, c[i].at, c[i].size, c[i].val);
        TEST_ASSERT(released_n == (c[i].rst ? 1U : 0U));
        TEST_ASSERT(((pci_vdev_read(&v, 0x42, 2) & 1U) == 0U) == c[i].rst);
    }
}

/* In D3hot and the 10 ms after it the table is not touched; one that
 * does not answer at its quiesce, and has no reset, goes to no VM again. */
static void test_not_answering(void)
{
    struct pci_vdev v;
    struct vm m;

    mreset();
    pci_pdevs[0] = mdev;
    put32(0x50, 0x003F6011U);           /* MSI-X, next PM at 0x60 */
    put32(0x60, 0x00030001U);
    TEST_ASSERT(pci_vdev_assign(&v, &m, &pci_pdevs[0]) == 0);
    put32(0x04, 0x00100006U);           /* capabilities; Memory, Bus Master */
    pci_vdev_write(&v, 0x52, 2, 0x8000U);
    pci_vdev_write(&v, 0x64, 2, 3U);    /* D3hot */
    mm(&v, 0x200C, 4, true, 0x0U);
    TEST_ASSERT(bar32(0x200C) == 0x00010001U && mm(&v, 0x200C, 4, false, 0) == ~0U);
    pci_vdev_write(&v, 0x64, 2, 0U);    /* D0, 10 ms */
    mm(&v, 0x200C, 4, true, 0x0U);
    TEST_ASSERT(bar32(0x200C) == 0x00010001U);
    now_t += 20000U;
    mm(&v, 0x200C, 4, true, 0x0U);
    TEST_ASSERT(bar32(0x200C) == 0x00010000U && bar_bad == 0U);
    put32(0x04, 0xFFFFFFFFU);           /* gone */
    pci_vdev_quiesce(&v);
    TEST_ASSERT(bar32(0x200C) == 0x00010000U && bar_bad == 0U && pci_pdevs[0].unmasked_left);
    pci_vdev_drop(&v);
    TEST_ASSERT(pci_vdev_assign(&v, &m, &pci_pdevs[0]) == -1);
    pci_pdevs[0] = (struct pci_pdev){ 0 };
}

int main(void)
{
    test_bars();
    test_cmd();
    test_restore();
    test_pcie();
    test_rest();
    test_msi();
    test_msi_pvm();
    test_msix_map();
    test_msix();
    test_msix_qword();
    test_quiesce();
    test_guest_reset();
    test_not_answering();
    printf("pci_vdev %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
