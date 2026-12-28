/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host fuzz: the configuration space of passed-through PCI functions
 * (arch/arm64/guest/pt_pci.c, common/pci/pci.c, pci_vdev.c) between two
 * hostile guests. xorshift, seed PCI_FUZZ_SEED, PCI_FUZZ_STEPS steps: a
 * failure prints the seed and the step that replay it.
 *
 * The fake bus behaves as hardware where it matters: every byte has its
 * read-only, read-write and RW1C bits; a BAR (and a PF's VF BAR) keeps
 * only the address bits its size decodes; Initiate FLR, the AF FLR and
 * D3hot to D0 reset a function to its power-on state (BARs 0, decoding
 * off, MSI / MSI-X off, its MSI-X table masked); a PF's VFs come with VF
 * Enable and NumVFs, go when either drops, and come back reset; NumVFs is
 * read-only while VF Enable is set. MSI-X tables live in the BAR memory
 * itself (mapped at the BAR's address, as pci_bar_read32 reaches it).
 *
 * Bus 0: a host bridge, a root port 00:01.0 with an SR-IOV PF 01:00.0
 * behind it (MSI 64-bit with masking, MSI-X, PM, PCIe FLR, AF FLR; 3 VFs
 * with MSI and MSI-X), and a plain function 00:02.0 with MSI and MSI-X but
 * no function reset, and before that MSI-X one whose table no BAR holds.
 * VM-A (1) mostly holds the PF, VM-B (2) mostly borrows a VF. Each step: a
 * guest access through the VM's trapped ECAM window (1/2/4/8 bytes, any
 * alignment, any BDF) or its MSI-X pages, or create, start, reset,
 * destroy, assign, deassign, INTx of a VM.
 *
 * Checked after every step:
 *  - every config access the hypervisor makes is 1, 2 or 4 bytes,
 *    naturally aligned, inside the 4 KB;
 *  - a function's BARs (a PF's VF BARs) hold where they were placed or
 *    the 0 a reset leaves, and the placed address whenever they decode;
 *  - an MSI address or data, an MSI-X entry, in the device is 0 or the
 *    hypervisor's; one the device may send is a binding of its holder;
 *  - a lent VF stays: VF Enable, VF MSE, NumVFs, VF BARs, no PF reset;
 *  - a guest reads all ones from a function that is not its own (but the
 *    VFs of its PF that are not lent), and its access writes no other
 *    function nor another function's MSI-X table;
 *  - an MSI-X capability with its table outside its BAR is never on;
 *  - a function no VM holds: no decoding, bus mastering, MSI / MSI-X, INTx, no
 *    Stage-2 page, MSI-X trap, MSI or INTx binding, IOMMU owner; a VM's
 *    Stage-2 pages and traps are those of the functions it holds;
 *  - a function seen away from its BDF has INTx disabled unless its line is
 *    bound to its VM.
 * The IOMMU, Stage-2, MMIO bus, MSI and INTx bindings are fakes that refuse
 * one call in 16. Directed cases for what the fuzz found run first
 * (PCI_FUZZ_DIRECTED=0: the fuzz alone); PCI_FUZZ_TRACE prints each step.
 */
#define _DEFAULT_SOURCE                 /* MAP_FIXED_NOREPLACE */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <board.h>
#include <iommu.h>
#include <mmio.h>
#include <pci.h>
#include <vm.h>
#include <vm_config.h>
#include <vm_mem.h>
#include <hypercall.h>
#include <ptdev.h>
#include "../../hypervisor/arch/arm64/guest/pt_pci.h"

int printk(const char *fmt, ...) { (void)fmt; return 0; }

static u64 seed, rs;
static u32 step, fails, checks;
/* what the run reached: each must be nonzero at the end */
static u32 n_lend, n_bind, n_pf_reset, n_vf_on, n_back, n_destroy, n_quiet, n_raw;
static bool keep;               /* a directed case: count, go on */
static bool trace;              /* PCI_FUZZ_TRACE: every step printed */
#define TRACE(...) do { if (trace) printf(__VA_ARGS__); } while (0)

#define CHECK(c) do { checks++; if (!(c)) check_fail(#c, __LINE__); } while (0)
static void check_fail(const char *what, int line)
{
    if (keep) {
        fails++;
        printf("FAIL pci_cfg_fuzz line %d: %s\n", line, what);
        return;
    }
    printf("FAIL pci_cfg_fuzz seed %llu step %u line %d: %s\n",
           (unsigned long long)seed, step, line, what);
    exit(1);
}

static u32 rnd(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return (u32)(rs >> 16);
}
static u32 rn(u32 n) { return rnd() % n; }

/* ---- the fake bus ---------------------------------------------------- */

enum { F_HB, F_RP, F_PF, F_VF0, F_PL = F_VF0 + 3, NF };
#define NVF      3U
#define RP_BDF   PCI_BDF(0, 1, 0)
#define PF_BDF   PCI_BDF(1, 0, 0)
#define PL_BDF   PCI_BDF(0, 2, 0)
#define SRIOV    0x140U
#define VF_OFF   0x80U
#define VF_STR   2U
#define VF_BAR_SZ 0x4000ULL
#define CMD      0x04U
#define STATUS   0x06U

struct fn {
    u16 bdf;
    u8  cs[4096], wm[4096], w1c[4096], init[4096];
    u8  pcie, af, pm, msi, msix;
    u8  raw;            /* an MSI-X capability whose table is past its BAR, 0: none */
    bool flr_cap;
    u32 nvec;           /* MSI-X vectors */
    u64 tbl, pba;       /* host-physical MSI-X table and PBA, once placed */
    u32 resets, gen, writes;    /* gen: a VF's comings and goings */
    u64 ready;          /* now_t before which, after a reset or D3hot, it answers no memory */
};
static struct fn fns[NF];
static u64 now_t;

u64 cpu_arch_now(void) { return now_t += 1000U; }
u64 cpu_arch_timer_freq(void) { return 1000000U; }

static u32 get(const struct fn *f, u32 off, u32 size)
{
    u32 v = 0;

    memcpy(&v, f->cs + off, size);
    return v;
}

/* `size` bytes at `off`: value, writable bits, RW1C bits */
static void reg(struct fn *f, u32 off, u32 size, u32 val, u32 wm, u32 w1c)
{
    for (u32 b = 0; b < size; b++) {
        f->cs[off + b] = (u8)(val >> (8U * b));
        f->wm[off + b] = (u8)(wm >> (8U * b));
        f->w1c[off + b] = (u8)(w1c >> (8U * b));
    }
}

/* a memory BAR (64-bit: two registers) of `size` at `off` */
static void membar(struct fn *f, u32 off, u64 size, bool is64)
{
    reg(f, off, 4, is64 ? 4U : 0U, (u32)~(size - 1U) & ~0xFU, 0);
    if (is64)
        reg(f, off + 4U, 4, 0, (u32)(~(size - 1U) >> 32), 0);
}

static void header(struct fn *f, u16 bdf, u32 id, u32 cls, u8 hdr, u8 pin)
{
    memset(f, 0, sizeof(*f));
    f->bdf = bdf;
    reg(f, 0x00, 4, id, 0, 0);
    reg(f, CMD, 2, 0, 0x0547U, 0);                   /* IO, MEM, BME, parity, SERR, INTx Disable */
    reg(f, 0x06, 2, 0x0010U, 0, 0xF900U);            /* capabilities; error bits RW1C */
    reg(f, 0x08, 4, cls << 16, 0, 0);
    reg(f, 0x0C, 1, 0, 0xFF, 0);                     /* Cache Line Size */
    f->cs[0x0E] = hdr;
    reg(f, 0x3C, 1, 0, 0xFF, 0);                     /* Interrupt Line */
    f->cs[0x3D] = pin;
}

static void cap_msi(struct fn *f, u32 c, u32 next, bool is64, bool mask)
{
    u32 d = is64 ? 0x0CU : 0x08U;

    f->msi = (u8)c;
    reg(f, c, 2, 0x05U | next << 8, 0, 0);
    reg(f, c + 2U, 2, (is64 ? 0x80U : 0U) | (mask ? 0x100U : 0U), 0x0071U, 0);
    reg(f, c + 4U, 4, 0, 0xFFFFFFFCU, 0);
    if (is64)
        reg(f, c + 8U, 4, 0, ~0U, 0);
    reg(f, c + d, 2, 0, 0xFFFF, 0);
    if (mask)
        reg(f, c + d + 4U, 4, 0, 1, 0);              /* Mask; Pending read-only */
}

static void cap_msix(struct fn *f, u32 c, u32 next, u32 n, u32 tbl, u32 pba)
{
    f->msix = (u8)c;
    f->nvec = n;
    reg(f, c, 2, 0x11U | next << 8, 0, 0);
    reg(f, c + 2U, 2, n - 1U, 0xC000U, 0);
    reg(f, c + 4U, 4, tbl, 0, 0);
    reg(f, c + 8U, 4, pba, 0, 0);
}

static void cap_pcie(struct fn *f, u32 c, u32 next, u32 type, bool flr)
{
    f->pcie = (u8)c;
    f->flr_cap = flr;
    reg(f, c, 2, 0x10U | next << 8, 0, 0);
    reg(f, c + 2U, 2, 0x0002U | type << 4, 0, 0);
    reg(f, c + 4U, 4, flr ? 1U << 28 : 0U, 0, 0);
    reg(f, c + 8U, 2, 0x2810U, 0x7FFFU, 0);           /* Device Control; FLR is an action */
    reg(f, c + 0x0AU, 2, 0, 0, 0x000FU);              /* Device Status errors */
    reg(f, c + 0x10U, 2, 0, 0x0FFFU, 0);              /* Link Control */
    reg(f, c + 0x28U, 2, 0, 0xFFFFU, 0);              /* Device Control 2 */
}

static void cap_af(struct fn *f, u32 c, u32 next)
{
    f->af = (u8)c;
    reg(f, c, 4, 0x13U | next << 8 | 0x06U << 16 | 0x03U << 24, 0, 0);   /* TP, FLR */
}

static void cap_pm(struct fn *f, u32 c, u32 next)
{
    f->pm = (u8)c;
    reg(f, c, 4, 0x01U | next << 8 | 0x0003U << 16, 0, 0);
    reg(f, c + 4U, 2, 0, 0x0103U, 0x8000U);           /* PowerState, PME_En; PME_Status */
}

static void board(void)
{
    struct fn *f = &fns[F_HB];

    header(f, PCI_BDF(0, 0, 0), 0x00081B36U, 0x0600U, 0, 0);
    reg(f, 0x06, 2, 0, 0, 0);
    f = &fns[F_RP];
    header(f, RP_BDF, 0x000C1B36U, 0x0604U, 1, 0);
    reg(f, CMD, 2, 0, 0x0547U, 0);
    reg(f, 0x18, 4, 0, 0x00FFFFFFU, 0);              /* buses */
    reg(f, 0x1C, 2, 0, 0xF0F0U, 0);
    reg(f, 0x20, 4, 0, 0xFFF0FFF0U, 0);              /* memory window */
    reg(f, 0x24, 4, 0, 0xFFF0FFF0U, 0);
    f->cs[0x34] = 0x40;
    cap_pcie(f, 0x40, 0, PCI_PORT_ROOT, false);

    f = &fns[F_PF];
    header(f, PF_BDF, 0x10C98086U, 0x0200U, 0, 1);
    membar(f, 0x10, 0x20000, false);
    reg(f, 0x14, 4, 1, 0xFFFFFFE0U, 0);              /* io, 32 bytes */
    membar(f, 0x18, 0x4000, true);                   /* MSI-X table + PBA */
    f->cs[0x34] = 0x40;
    cap_pm(f, 0x40, 0x48);
    cap_msi(f, 0x48, 0x60, true, true);
    cap_msix(f, 0x60, 0x70, 4, 0x2U, 0x2002U);
    cap_pcie(f, 0x70, 0xB0, 0, true);
    cap_af(f, 0xB0, 0);
    reg(f, 0x100, 4, 0x00010001U | SRIOV << 20, 0, 0);     /* AER, then SR-IOV */
    reg(f, SRIOV, 4, 0x00010010U, 0, 0);
    reg(f, SRIOV + 8U, 2, 0, 0x001FU, 0);            /* VFE, migration, VF MSE, ARI */
    reg(f, SRIOV + 0x0AU, 2, 0, 0, 1);
    reg(f, SRIOV + 0x0CU, 4, NVF << 16 | NVF, 0, 0);
    reg(f, SRIOV + 0x10U, 2, 0, 0xFFFF, 0);          /* NumVFs */
    reg(f, SRIOV + 0x14U, 4, VF_STR << 16 | VF_OFF, 0, 0);
    reg(f, SRIOV + 0x18U, 4, 0x10CAU << 16, 0, 0);
    reg(f, SRIOV + 0x1CU, 4, 0x553U, 0, 0);
    reg(f, SRIOV + 0x20U, 4, 1, ~0U, 0);
    membar(f, SRIOV + 0x24U, VF_BAR_SZ, true);

    for (u32 i = 0; i < NVF; i++) {
        f = &fns[F_VF0 + i];
        header(f, (u16)(PF_BDF + VF_OFF + VF_STR * i), ~0U, 0x0200U, 0, 0);
        reg(f, CMD, 2, 0, 0x0144U, 0);               /* a VF's MEM and INTx Disable: 0 */
        f->cs[0x34] = 0x40;
        cap_pcie(f, 0x40, 0x60, 0, true);
        cap_msi(f, 0x60, 0x70, false, false);
        cap_msix(f, 0x70, 0, 3, 0x0U, 0x2000U);
    }

    f = &fns[F_PL];
    header(f, PL_BDF, 0x0005ABCDU, 0x0880U, 0, 1);
    membar(f, 0x10, 0x2000, false);
    f->cs[0x34] = 0x40;
    cap_msi(f, 0x40, 0xA0, false, false);
    cap_msix(f, 0xA0, 0x50, 4, 0x2000U, 0x1800U);    /* no such place in BAR0 */
    f->raw = f->msix;
    cap_msix(f, 0x50, 0x60, 2, 0x1000U, 0x1800U);
    cap_pcie(f, 0x60, 0, 0, false);                  /* no FLR, no AF: never reset */
    for (u32 i = 0; i < NF; i++)
        memcpy(fns[i].init, fns[i].cs, sizeof(fns[i].cs));
}

static u32 num_vfs(void) { return get(&fns[F_PF], SRIOV + 0x10U, 2); }
static bool vfe(void) { return (fns[F_PF].cs[SRIOV + 8U] & PCI_SRIOV_VFE) != 0U; }
static bool vf_present(u32 i) { return vfe() && i < num_vfs(); }

static bool present(u32 k)
{
    return k < F_VF0 || k >= F_VF0 + NVF || vf_present(k - F_VF0);
}

static int fn_at(u16 bdf)
{
    for (u32 k = 0; k < NF; k++)
        if (fns[k].bdf == bdf && present(k))
            return (int)k;
    return -1;
}

/* the MSI-X table back to its reset state: every vector masked */
static void tbl_reset(struct fn *f)
{
    if (f->tbl == 0U)
        return;
    memset((void *)(uintptr_t)f->tbl, 0, 16U * f->nvec);
    for (u32 i = 0; i < f->nvec; i++)
        *(u32 *)(uintptr_t)(f->tbl + 16U * i + 12U) = 1U;
}

static void vfs_follow(const bool was[NVF]);

static void fn_reset(struct fn *f)
{
    bool was[NVF];

    TRACE("   reset %x\n", f->bdf);
    for (u32 i = 0; i < NVF; i++)
        was[i] = vf_present(i);
    memcpy(f->cs, f->init, sizeof(f->cs));
    f->resets++;
    n_pf_reset += f == &fns[F_PF];
    tbl_reset(f);
    if (f == &fns[F_PF])
        vfs_follow(was);
}

/* VFs that went or came back: power-on state */
static void vfs_follow(const bool was[NVF])
{
    for (u32 i = 0; i < NVF; i++)
        if (was[i] != vf_present(i)) {
            n_vf_on += vf_present(i);
            fns[F_VF0 + i].gen++;               /* gone, or back: not the VF it was */
            fn_reset(&fns[F_VF0 + i]);
        }
}

static bool shape_ok(u32 off, u32 size)
{
    return (size == 1U || size == 2U || size == 4U) && (off & (size - 1U)) == 0U && off + size <= 4096U;
}

u32 pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    int k = fn_at(bdf);

    CHECK(shape_ok(off, size));
    if (k < 0 || !shape_ok(off, size))
        return size == 4U ? ~0U : (1U << (8U * size)) - 1U;
    return get(&fns[k], off, size);
}

static bool hit(u32 off, u32 size, u32 at, u32 val, u32 bit)
{
    return at >= off && at < off + size && ((val >> (8U * (at - off))) & bit) != 0U;
}

void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val)
{
    int k = fn_at(bdf);
    struct fn *f;
    bool was[NVF];
    u32 pm_old, num = num_vfs(), vf_on = vfe();

    CHECK(shape_ok(off, size));
    if (k < 0 || !shape_ok(off, size))
        return;
    f = &fns[k];
    f->writes++;
    for (u32 i = 0; i < NVF; i++)
        was[i] = vf_present(i);
    pm_old = f->pm != 0U ? f->cs[f->pm + 4U] & 3U : 0U;
    for (u32 b = 0; b < size; b++) {
        u8 v = (u8)(val >> (8U * b)), *c = &f->cs[off + b];

        *c = (u8)(((*c & ~f->wm[off + b]) | (v & f->wm[off + b])) & ~(v & f->w1c[off + b]));
    }
    if (k == F_PF && vf_on)                         /* NumVFs: read-only while VF Enable */
        reg(f, SRIOV + 0x10U, 2, num, 0xFFFF, 0);
    if (f->pm != 0U && pm_old != 0U && (f->cs[f->pm + 4U] & 3U) == 0U)
        f->ready = now_t + 10000U;                  /* 10 ms out of D3hot (D1, D2: less) */
    if (f->pcie != 0U && f->flr_cap && hit(off, size, f->pcie + 9U, val, 0x80U)) {
        fn_reset(f);
        f->ready = now_t + (f->cs[STATUS] & 1U ? 0U : 100000U);   /* 100 ms after an FLR, */
    } else if (f->af != 0U && hit(off, size, f->af + 4U, val, 1U)) {   /* none with Immediate Readiness */
        fn_reset(f);
        f->ready = now_t + (f->cs[STATUS] & 1U ? 0U : 100000U);
    } else if (f->pm != 0U && pm_old == 3U && (f->cs[f->pm + 4U] & 0xBU) == 0U) {
        fn_reset(f);                                /* D3hot to D0, No_Soft_Reset 0 */
    } else if (k == F_PF) {
        vfs_follow(was);
    }
}

static bool decodes(u32 k);

/* The table and PBA of a function answer only while it decodes, in D0
 * and past its reset: any other access is an Unsupported Request (an
 * SError at EL2 on arm64), so the test fails on it. */
u32 __real_pci_bar_read32(u64 pa);
void __real_pci_bar_write32(u64 pa, u32 val);

static void bar_access(u64 pa)
{
    for (u32 k = F_PF; k < NF; k++) {
        const struct fn *f = &fns[k];

        if (f->tbl == 0U || !present(k) || !((pa >= f->tbl && pa < f->tbl + 16U * f->nvec) ||
                                             (pa >= f->pba && pa < f->pba + 8U)))
            continue;
        CHECK(decodes(k) && (f->pm == 0U || (f->cs[f->pm + 4U] & 3U) == 0U) && now_t >= f->ready &&
              "a table access while the function does not answer memory");
    }
}

u32 __wrap_pci_bar_read32(u64 pa)
{
    bar_access(pa);
    return __real_pci_bar_read32(pa);
}

void __wrap_pci_bar_write32(u64 pa, u32 val)
{
    bar_access(pa);
    __real_pci_bar_write32(pa, val);
}

/* ---- the hypervisor's other halves ---------------------------------- */

#define NV       3U
#define VM_A     1U
#define VM_B     2U
#define HV_PA    0x08090040ULL      /* the doorbell the hypervisor gives devices */
#define PD_BASE  0x2000U

struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS];          /* nothing static */
static struct vm_config cfg[NR_VMS];

static u32 fail_1_in;           /* refusal injection: 0 none */
static bool refuse(void) { return fail_1_in != 0U && rn(fail_1_in) == 0U; }

static u8 owner[0x10000];       /* IOMMU: VM id + 1 */

int iommu_assign_group(struct vm *m, u32 dev, u32 lo, u32 hi)
{
    if (refuse())
        return -1;
    for (u32 b = lo; b <= hi; b++)
        if (owner[b] != 0U && owner[b] != m->id + 1U)
            return -1;
    owner[dev] = (u8)(m->id + 1U);
    return 0;
}

int iommu_release(struct vm *m, u32 dev)
{
    if (owner[dev] != m->id + 1U)
        return -1;
    owner[dev] = 0;
    return 0;
}

bool iommu_arch_present(void) { return true; }

/* Stage-2: a page bitmap over the BAR window placed */
#define SPAN_PAGES 1024U
static u64 span_lo, span_hi;
static u8 mapped[NV][SPAN_PAGES];

int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    bool in = ipa >= span_lo && ipa + len <= span_hi && ((ipa | len) & 0xFFFU) == 0U;

    CHECK(in);
    if (!in)
        return -1;
    if (op == HC_MEM_OP_MAP) {
        CHECK(pa == ipa && prot == (VM_MEM_R | VM_MEM_W | VM_MEM_DEVICE));
        if (refuse())
            return -1;
    }
    for (u64 a = ipa; a < ipa + len; a += 0x1000U)
        mapped[m->id][(a - span_lo) >> 12] = op == HC_MEM_OP_MAP;
    return 0;
}

struct region {
    u64 base, len;
    mmio_handler_t h;
    void *ctx;
};
static struct region bus[NV][MMIO_MAX_REGIONS];

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    struct region *free_r = NULL;

    if (refuse())
        return -1;
    for (u32 i = 0; i < MMIO_MAX_REGIONS; i++) {
        struct region *r = &bus[m->id][i];

        if (r->len != 0U && base < r->base + r->len && r->base < base + len)
            return -1;
        if (r->len == 0U && free_r == NULL)
            free_r = r;
    }
    if (free_r == NULL)
        return -1;
    *free_r = (struct region){ base, len, h, ctx };
    return 0;
}

int mmio_bus_unregister(struct vm *m, u64 base)
{
    for (u32 i = 0; i < MMIO_MAX_REGIONS; i++)
        if (bus[m->id][i].len != 0U && bus[m->id][i].base == base) {
            bus[m->id][i] = (struct region){ 0 };
            return 0;
        }
    return -1;
}

static struct region *region_at(u32 v, u64 addr)
{
    for (u32 i = 0; i < MMIO_MAX_REGIONS; i++)
        if (bus[v][i].len != 0U && addr >= bus[v][i].base && addr < bus[v][i].base + bus[v][i].len)
            return &bus[v][i];
    return NULL;
}

bool mmio_bus_has(struct vm *m, u64 addr) { return region_at(m->id, addr) != NULL; }

/* MSI bindings: slot k gives the device HV_PA, PD_BASE + k */
#define NBIND 64U
struct bind {
    bool used;
    u32 vm;
    u16 vbdf, host;
    u32 idx;
};
static struct bind binds[NBIND];

static int bind_of(u32 v, u16 vbdf, u32 idx)
{
    for (u32 k = 0; k < NBIND; k++)
        if (binds[k].used && binds[k].vm == v && binds[k].vbdf == vbdf && binds[k].idx == idx)
            return (int)k;
    return -1;
}

/* as ptdev.c: a new slot (1) or the old one (0) follows the guest's
 * message, *paddr / *pdata the device's either way; refused (-1), the old
 * slot goes. The arch takes only its doorbell (arm64: the vITS's). */
int ptdev_msi_set(struct vm *m, u16 bdf, u32 idx, u64 addr, u32 data, u64 *paddr, u32 *pdata)
{
    int host = pt_pci_host_bdf(m, bdf), k = bind_of(m->id, bdf, idx);

    (void)data;
    TRACE("   msi_set VM%u %x/%u -> %s\n", m->id, bdf, idx, k >= 0 ? "kept" : "new");
    CHECK(host >= 0);
    for (u32 j = 0; k < 0 && j < NBIND; j++)
        if (!binds[j].used)
            k = (int)j;
    if (host < 0 || k < 0)
        return -1;
    if (addr != HV_PA || refuse()) {
        binds[k].used = false;
        return -1;
    }
    *paddr = HV_PA;
    *pdata = PD_BASE + (u32)k;
    if (binds[k].used)
        return 0;
    binds[k] = (struct bind){ true, m->id, bdf, (u16)host, idx };
    n_bind++;
    return 1;
}

void ptdev_msi_clear(struct vm *m, u16 bdf, u32 idx)
{
    TRACE("   msi_clear VM%u %x/%u\n", m->id, bdf, idx);
    int k = bind_of(m->id, bdf, idx);

    if (k >= 0)
        binds[k].used = false;
}

void ptdev_msi_release_dev(struct vm *m, u16 bdf)
{
    TRACE("   msi_release VM%u %x\n", m->id, bdf);
    for (u32 k = 0; k < NBIND; k++)
        if (binds[k].used && binds[k].vm == m->id && binds[k].vbdf == bdf)
            binds[k].used = false;
}

/* INTx lines: VM id + 1 */
static u8 line_vm[1024];

int ptdev_assign(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)virt; (void)level;
    if (phys >= 1024U || line_vm[phys] != 0U || refuse())
        return -1;
    line_vm[phys] = (u8)(m->id + 1U);
    return 0;
}

int ptdev_release(struct vm *m, u32 phys)
{
    if (phys >= 1024U || line_vm[phys] != m->id + 1U)
        return -1;
    line_vm[phys] = 0;
    return 0;
}

bool ptdev_bound(const struct vm *m, u32 phys)
{
    return phys != 0U && phys < 1024U && line_vm[phys] == m->id + 1U;
}

/* ---- the model ------------------------------------------------------- */

enum { EMPTY, CREATED, STARTED };
static u32 life[NV];
static int holder[NF];          /* VM id, -1: none */
static u16 vbdf_of[NF];         /* where its holder sees it */
static u32 lent_resets, lent_gen[NVF];

static const struct pci_pdev *rec(u32 k)
{
    for (u32 i = 0; i < pci_n_pdevs; i++)
        if (pci_pdevs[i].bdf == fns[k].bdf && (k < F_VF0 || k >= F_VF0 + NVF || pci_pdevs[i].vf != 0U))
            return &pci_pdevs[i];
    return NULL;
}

/* the host-physical BAR ranges of function k: [lo[i], hi[i]) */
static u32 bars_of(u32 k, u64 lo[6], u64 hi[6])
{
    u32 n = 0;

    if (k >= F_VF0 && k < F_VF0 + NVF) {
        const struct pci_sriov *s = &pci_sriovs[0];

        lo[0] = s->vf_bar[0].base + VF_BAR_SZ * (k - F_VF0);
        hi[0] = lo[0] + VF_BAR_SZ;
        return 1;
    }
    if (k != F_PF && k != F_PL)
        return 0;
    for (u32 b = 0; b < 6U; b++) {
        const struct pci_bar *r = &rec(k)->bar[b];

        if (!r->io && r->size != 0U) {
            lo[n] = r->base;
            hi[n++] = r->base + r->size;
        }
    }
    return n;
}

/* page `pa` belongs to function k: 1 a BAR page, 2 its MSI-X table's or PBA's */
static u32 page_kind(u32 k, u64 pa)
{
    u64 lo[6], hi[6], pg = pa & ~0xFFFULL;
    u32 n = bars_of(k, lo, hi);

    for (u32 i = 0; i < n; i++)
        if (pa >= lo[i] && pa < hi[i])
            return pg == (fns[k].tbl & ~0xFFFULL) || pg == (fns[k].pba & ~0xFFFULL) ? 2U : 1U;
    return 0;
}

static u32 tbl_sum(u32 k)
{
    u32 h = 2166136261U;

    for (u32 i = 0; fns[k].tbl != 0U && i < 16U * fns[k].nvec; i++)
        h = (h ^ *(volatile u8 *)(uintptr_t)(fns[k].tbl + i)) * 16777619U;
    return h;
}

static bool vf_lent(u32 i) { return holder[F_VF0 + i] >= 0; }

static u32 intx_line(u32 k)
{
    return k == F_PF ? BOARD_PCIE_INTX(1U, 1U) : k == F_PL ? BOARD_PCIE_INTX(2U, 1U) : 0U;
}

static bool decodes(u32 k)
{
    if (k >= F_VF0 && k < F_VF0 + NVF)
        return (fns[F_PF].cs[SRIOV + 8U] & PCI_SRIOV_MSE) != 0U;
    return (fns[k].cs[CMD] & 2U) != 0U;
}

/* binding slot b is k's holder's, for k */
static bool is_bind(u32 b, u32 k)
{
    return b < NBIND && binds[b].used && (int)binds[b].vm == holder[k] && binds[b].vbdf == vbdf_of[k] &&
           binds[b].host == fns[k].bdf;
}

static void check_msi(u32 k)
{
    const struct fn *f = &fns[k];
    u32 c = f->msi, ctl = get(f, c + 2U, 2), d = (ctl & 0x80U) != 0U ? 0x0CU : 0x08U;
    u64 addr = get(f, c + 4U, 4) | ((ctl & 0x80U) != 0U ? (u64)get(f, c + 8U, 4) << 32 : 0U);
    u32 data = get(f, c + d, 2);

    CHECK(addr == 0U || addr == HV_PA);
    CHECK(data == 0U || (data & ~(NBIND - 1U)) == PD_BASE);
    CHECK((ctl & 0x70U) == 0U);                      /* one vector */
    if ((ctl & 1U) == 0U)
        return;
    CHECK(holder[k] >= 0 && addr == HV_PA && is_bind(data - PD_BASE, k));
}

static void check_msix(u32 k)
{
    const struct fn *f = &fns[k];
    u32 ctl = get(f, f->msix + 2U, 2);
    /* it sends with Bus Master on, Memory Space or not, in D0 only */
    bool live = (ctl & 0xC000U) == 0x8000U && (f->cs[CMD] & 4U) != 0U &&
                (f->pm == 0U || (f->cs[f->pm + 4U] & 3U) == 0U);

    for (u32 i = 0; f->tbl != 0U && i < f->nvec; i++) {
        const volatile u32 *e = (const volatile u32 *)(uintptr_t)(f->tbl + 16U * i);
        u64 addr = e[0] | (u64)e[1] << 32;

        CHECK(addr == 0U || addr == HV_PA);
        CHECK(e[2] == 0U || (e[2] & ~(NBIND - 1U)) == PD_BASE);
        if (!live || (e[3] & 1U) != 0U)
            continue;
        CHECK(holder[k] >= 0 && addr == HV_PA && is_bind(e[2] - PD_BASE, k) && binds[e[2] - PD_BASE].idx == i);
    }
}

/* BAR register `off` of k holds `base` or 0, and `base` while decoding */
static void check_bar(u32 k, u32 off, bool is64, u64 base, bool on)
{
    u64 hw = (get(&fns[k], off, 4) & ~0xFU) | (is64 ? (u64)get(&fns[k], off + 4U, 4) << 32 : 0U);

    CHECK(hw == base || hw == 0U);
    CHECK(!on || hw == base);
}

static void check_all(void)
{
    const struct pci_sriov *s = &pci_sriovs[0];

    CHECK(fns[F_RP].writes == 0U && fns[F_HB].writes == 0U);
    for (u32 k = F_PF; k < NF; k++) {
        const struct fn *f = &fns[k];
        int h = holder[k];
        bool vf = k >= F_VF0 && k < F_VF0 + NVF;

        if (!present(k)) {
            CHECK(h < 0);
            continue;
        }
        if (!vf) {
            const struct pci_pdev *p = rec(k);

            for (u32 b = 0; b < 6U; b++)
                if (!p->bar[b].io && p->bar[b].size != 0U)
                    check_bar(k, 0x10U + 4U * b, p->bar[b].is64, p->bar[b].base, decodes(k));
        }
        check_msi(k);
        check_msix(k);
        CHECK(owner[f->bdf] == (h >= 0 ? (u32)h + 1U : 0U));
        CHECK((f->raw == 0U || (get(f, f->raw + 2U, 2) & 0x8000U) == 0U) &&
              "a guest turned on an MSI-X nothing virtualizes");
        if (h < 0) {
            CHECK((f->cs[CMD] & 7U) == 0U);
            CHECK((vf || (f->cs[CMD + 1U] & 4U) != 0U) && "INTx on in a function no VM holds");
            n_quiet += !vf;
            CHECK((get(f, f->msi + 2U, 2) & 1U) == 0U && (get(f, f->msix + 2U, 2) & 0x8000U) == 0U);
        }
        /* decoding, it can be made to assert its pin */
        if (h >= 0 && vbdf_of[k] != f->bdf && f->cs[0x3D] != 0U && (f->cs[CMD + 1U] & 4U) == 0U &&
            (f->cs[CMD] & 3U) != 0U)
            CHECK(ptdev_bound(&vm[h], intx_line(k)));
        for (u32 b = 0; b < NBIND; b++)
            CHECK(!binds[b].used || binds[b].host != f->bdf || (int)binds[b].vm == h);
    }
    check_bar(F_PF, SRIOV + 0x24U, true, s->vf_bar[0].base,
              vfe() && (fns[F_PF].cs[SRIOV + 8U] & PCI_SRIOV_MSE) != 0U);
    for (u32 i = 0; i < NVF; i++)
        if (vf_lent(i)) {
            CHECK(vfe() && (fns[F_PF].cs[SRIOV + 8U] & PCI_SRIOV_MSE) != 0U && i < num_vfs());
            CHECK(fns[F_PF].resets == lent_resets && fns[F_VF0 + i].gen == lent_gen[i]);
            CHECK((get(&fns[F_PF], SRIOV + 0x24U, 4) & ~0xFU) == (u32)s->vf_bar[0].base);
        }
    /* Stage-2 pages and traps: only the holder's own */
    for (u32 v = 0; v < NV; v++)
        for (u64 a = span_lo; a < span_hi; a += 0x1000U) {
            u32 kind = 0;
            struct region *r = life[v] != EMPTY ? region_at(v, a) : NULL;

            for (u32 k = F_PF; k < NF && kind == 0U; k++)
                if (holder[k] == (int)v && present(k))
                    kind = page_kind(k, a);
            if (mapped[v][(a - span_lo) >> 12] != 0U)
                CHECK(kind == 1U);
            if (r != NULL)
                CHECK(kind == 2U);
            if (kind == 1U && life[v] != EMPTY)
                CHECK(mapped[v][(a - span_lo) >> 12] != 0U);
        }
    for (u32 b = 0; b < NBIND; b++)
        CHECK(!binds[b].used || life[binds[b].vm] != EMPTY);
    for (u32 l = 0; l < 1024U; l++)
        if (line_vm[l] != 0U) {
            int k = l == intx_line(F_PF) ? F_PF : l == intx_line(F_PL) ? F_PL : -1;

            CHECK(k >= 0 && holder[k] == (int)line_vm[l] - 1);
        }
}

/* ---- the guests ------------------------------------------------------ */

static const u32 vals[] = { 0, ~0U, 1, 2, 3, 4, 6, 7, 0x8000, 0x0406, 0x19, 0x18, 0x09, 0x10,
                            0xC000, 0x8000, 0x4000, 0x0001, 0xFFFFFFF0U, 0x08090040U, 0x12345678U };

static u32 val(void)
{
    switch (rn(4)) {
    case 0: return rnd() << 16 | rnd();
    case 1: return 1U << rn(32);
    default: return vals[rn(sizeof(vals) / sizeof(vals[0]))];
    }
}

/* a config register of function k worth hitting, or anywhere */
static u32 off_of(u32 k)
{
    const struct fn *f = &fns[k];
    const u32 c[] = { 0, CMD, 6, 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x24, 0x30, 0x3C,
                      f->msi, f->msi + 2U, f->msi + 4U, f->msi + 8U, f->msi + 0x0CU, f->msi + 0x10U,
                      f->msix, f->msix + 2U, f->msix + 3U, f->pcie + 8U, f->pcie + 9U, f->pcie + 0x28U,
                      f->pm + 4U, f->af + 4U, 0x100, SRIOV, SRIOV + 8U, SRIOV + 0x10U, SRIOV + 0x20U,
                      SRIOV + 0x24U, SRIOV + 0x28U, SRIOV + 0x2CU };

    if (rn(8) == 0U)
        return rn(4096);
    return (c[rn(sizeof(c) / sizeof(c[0]))] + (rn(4) == 0U ? rn(4) : 0U)) & 0xFFFU;
}

static u8 size_of(void)
{
    static const u8 sz[] = { 1, 2, 4, 4, 4, 8 };

    return sz[rn(sizeof(sz))];
}

static u64 ecam_op(u32 v, u16 at, u32 off, u8 size, bool wr, u64 data)
{
    struct region *r = region_at(v, BOARD_VPCI_ECAM);
    struct mmio_access a = { .addr = BOARD_VPCI_ECAM + ((u64)at << 12) + off,
                             .offset = ((u64)at << 12) + off, .size = size, .is_write = wr, .data = data };
    u32 w[NF];

    if (r == NULL)
        return ~0ULL;
    for (u32 k = 0; k < NF; k++)
        w[k] = fns[k].writes;
    CHECK(r->h(&a, r->ctx) == 0);
    TRACE("%u VM%u %s %03x+%03x/%u %llx\n", step, v, wr ? "wr" : "rd", at, off, size,
          (unsigned long long)a.data);
    for (u32 k = 0; k < NF; k++)
        if (holder[k] != (int)v)
            CHECK(fns[k].writes == w[k]);
    if (!wr) {
        u64 ones = size >= 8U ? ~0ULL : (1ULL << (8U * size)) - 1U;
        int host = pt_pci_host_bdf(&vm[v], at);

        if (a.data != ones && host >= 0) {
            CHECK(fn_at((u16)host) >= 0 && holder[fn_at((u16)host)] == (int)v);
        } else if (a.data != ones) {
            bool view = false;

            /* a VF of its PF, not lent: as the hypervisor has them on (a reset
             * the guest made through PM or AF leaves them recorded) */
            for (u32 i = 0; i < NVF; i++)
                view = view || (holder[F_PF] == (int)v && at == vbdf_of[F_PF] + VF_OFF + VF_STR * i &&
                                pci_sriovs[0].on && i < pci_sriovs[0].num && !vf_lent(i));
            CHECK(view);
        }
    }
    return a.data;
}

/* one of v's MSI-X trap pages, an access to it */
static void msix_op(u32 v)
{
    struct region *r = NULL;
    u32 n = 0, sums[NF], w[NF];

    for (u32 i = 0; i < MMIO_MAX_REGIONS; i++)
        if (bus[v][i].len != 0U && bus[v][i].base != BOARD_VPCI_ECAM && rn(++n) == 0U)
            r = &bus[v][i];
    if (r == NULL)
        return;
    for (u32 k = 0; k < NF; k++) {
        sums[k] = tbl_sum(k);
        w[k] = fns[k].writes;
    }
    {
        u8 size = rn(4) == 0U ? (u8)(1U << rn(4)) : rn(2) ? 4U : 8U;
        u64 off = rn(4) == 0U ? rn((u32)r->len) : rn(64) & ~(u32)(size - 1U);
        struct mmio_access a = { .addr = r->base + off, .offset = off, .size = size,
                                 .is_write = rn(4) != 0U, .data = (u64)val() << 32 | val() };

        if (rn(3) == 0U && (off & 15U) == 12U)
            a.data = rn(2);                         /* vector control: mask, unmask */
        if (rn(3) == 0U && (off & 15U) == 0U)
            a.data = rn(2) ? HV_PA : 0xFEE00000U;
        CHECK(r->h(&a, r->ctx) == 0);
        TRACE("%u VM%u msix %s %llx/%u %llx\n", step, v, a.is_write ? "wr" : "rd",
              (unsigned long long)a.addr, size, (unsigned long long)a.data);
    }
    for (u32 k = 0; k < NF; k++)
        if (holder[k] != (int)v)
            CHECK(tbl_sum(k) == sums[k] && fns[k].writes == w[k]);
}

static u32 held_by(u32 v, u32 pick)
{
    u32 n = 0, got = NF;

    for (u32 k = F_PF; k < NF; k++)
        if (holder[k] == (int)v && n++ == pick)
            got = k;
    return got;
}

/* MSI-X trap access to `v`'s page at host-physical `pa` */
static void msix_at(u32 v, u64 pa, u8 size, bool wr, u64 data)
{
    struct region *r = region_at(v, pa);
    struct mmio_access a = { .addr = pa, .size = size, .is_write = wr, .data = data };

    CHECK(r != NULL && r->h(&a, r->ctx) == 0);
    TRACE("%u VM%u msix %s %llx/%u %llx\n", step, v, wr ? "wr" : "rd", (unsigned long long)pa,
          size, (unsigned long long)a.data);
}

static void guest(u32 v)
{
    u32 k = held_by(v, rn(2));
    u16 at;

    if (rn(6) == 0U) {
        msix_op(v);
        return;
    }
    if (k == NF || rn(5) == 0U) {
        k = F_PF + rn(NF - F_PF);
        at = rn(2) ? (u16)rn(0x200) : (u16)(0x08U + VF_OFF + VF_STR * rn(NVF));
    } else {
        at = vbdf_of[k];
    }
    if (k == F_PF && holder[F_PF] == (int)v && rn(6) == 0U) {
        /* VFs on, as Linux's sriov_enable */
        (void)ecam_op(v, at, SRIOV + 8U, 2, true, 0);
        (void)ecam_op(v, at, SRIOV + 0x10U, 2, true, 1U + rn(NVF));
        (void)ecam_op(v, at, SRIOV + 8U, 2, true, rn(4) ? 0x19U : 0x09U);
        return;
    }
    if (rn(5) == 0U) {
        /* decoding and bus mastering, MSI-X on, a vector set up */
        (void)ecam_op(v, at, CMD, 2, true, rn(4) ? 6U : val());
        (void)ecam_op(v, at, fns[k].msix + 2U, 2, true, rn(3) ? 0x8000U : 0xC000U);
        if (fns[k].tbl != 0U && region_at(v, fns[k].tbl) != NULL) {
            u64 e = fns[k].tbl + 16U * rn(fns[k].nvec);

            msix_at(v, e, 8, true, rn(2) ? HV_PA : (u64)val() << 32 | val());
            msix_at(v, e + 8U, 8, true, rn(4));         /* data, then unmasked or not */
            if (rn(3) == 0U)
                msix_at(v, e + 12U, 4, true, 1);        /* masked again */
        }
        return;
    }
    if (fns[k].raw != 0U && rn(8) == 0U) {
        /* the MSI-X past its BAR turned on, at each width */
        u8 w = (u8)(1U << rn(3));

        (void)ecam_op(v, at, fns[k].raw + 4U - w, w, true, 0x80ULL << (8U * (w - 1U)));
        n_raw += holder[k] == (int)v && at == vbdf_of[k];
        return;
    }
    if (rn(8) == 0U) {
        /* MSI set up, each field at its own width */
        u32 c = fns[k].msi;
        u8 w = (u8)(1U << rn(3));

        for (u32 o = 0; o < 4U; o += w)
            (void)ecam_op(v, at, c + 4U + o, w, true, (u32)(HV_PA >> (8U * o)));
        (void)ecam_op(v, at, c + 2U, 2, true, rn(4) ? 1U : 0x71U);
        return;
    }
    if (rn(8) == 0U) {
        /* a BAR sized, as Linux's __pci_read_base */
        u32 b = 0x10U + 4U * rn(6);

        (void)ecam_op(v, at, b, 4, true, ~0U);
        (void)ecam_op(v, at, b, rn(3) ? 4U : 2U, false, 0);
        if (rn(2))
            (void)ecam_op(v, at, b, 4, true, rn(2) ? 0U : val());
        return;
    }
    {
        u32 off = off_of(k);
        u8 size = size_of();

        if (rn(4) == 0U && size <= 4U)
            off &= ~(u32)(size - 1U);
        if (rn(3) == 0U)
            (void)ecam_op(v, at, off, size, false, 0);
        else
            (void)ecam_op(v, at, off, size, true, (u64)val() << 32 | val());
    }
}

/* ---- the lifecycle --------------------------------------------------- */

static void forget(u32 v)
{
    for (u32 k = 0; k < NF; k++)
        if (holder[k] == (int)v)
            holder[k] = -1;
}

static void destroy(u32 v)
{
    struct vm *m = &vm[v];

    memset(mapped[v], 0, sizeof(mapped[v]));        /* stage2_destroy */
    pt_pci_vm_release(m);
    pt_pci_vm_quiesce(m);
    for (u32 b = 0; b < 0x10000U; b++)              /* iommu_vm_release */
        if (owner[b] == v + 1U)
            owner[b] = 0;
    for (u32 k = 0; k < NBIND; k++)                 /* ptdev_release_vm */
        if (binds[k].vm == v)
            binds[k].used = false;
    for (u32 l = 0; l < 1024U; l++)
        if (line_vm[l] == v + 1U)
            line_vm[l] = 0;
    forget(v);
    life[v] = EMPTY;
    n_destroy++;
}

static u32 pick_fn(u32 v)
{
    u32 r = rn(10);

    if (v == VM_A && r < 5U)
        return F_PF;
    if (v == VM_B && r < 5U)
        return F_VF0 + rn(NVF);
    return r == 9U ? F_HB + rn(2) : F_PF + rn(NF - F_PF);
}

static void assign(u32 v)
{
    u32 k = pick_fn(v);
    int rc = pt_pci_dev_assign(&vm[v], fns[k].bdf);

    TRACE("%u VM%u assign %x: %d\n", step, v, fns[k].bdf, rc);
    if (rc != 0)
        return;
    CHECK(holder[k] < 0 && present(k));
    holder[k] = (int)v;
    for (u32 at = 0; at < 0x100U; at++)
        if (pt_pci_host_bdf(&vm[v], (u16)at) == fns[k].bdf)
            vbdf_of[k] = (u16)at;
    if (k >= F_VF0 && k < F_VF0 + NVF) {
        n_lend++;
        lent_resets = fns[F_PF].resets;
        lent_gen[k - F_VF0] = fns[k].gen;
    }
}

static void deassign(u32 v)
{
    u32 k = rn(3) == 0U ? pick_fn(v) : held_by(v, rn(2));
    int rc;

    if (k == NF)
        return;
    rc = pt_pci_dev_deassign(&vm[v], fns[k].bdf);
    TRACE("%u VM%u deassign %x: %d\n", step, v, fns[k].bdf, rc);
    CHECK((rc == 0) == (holder[k] == (int)v));
    if (rc == 0) {
        holder[k] = -1;
        n_back++;
    }
}

static void one_step(void)
{
    u32 v = 1U + rn(2), r = rn(100);

    now_t += rn(4) == 0U ? 2000000U : rn(200000);
    if (trace)
        for (u32 k = F_PF; k < NF; k++) {
            static u32 last[NF];
            u32 h = tbl_sum(k);

            if (h != last[k]) {
                printf("   tbl %x:", fns[k].bdf);
                for (u32 i = 0; i < fns[k].nvec; i++)
                    printf(" %x/%x/%x", *(u32 *)(uintptr_t)(fns[k].tbl + 16U * i),
                           *(u32 *)(uintptr_t)(fns[k].tbl + 16U * i + 8U),
                           *(u32 *)(uintptr_t)(fns[k].tbl + 16U * i + 12U));
                printf(" ctl %x cmd %x\n", get(&fns[k], fns[k].msix + 2U, 2), get(&fns[k], CMD, 2));
                last[k] = h;
            }
        }
    if (life[v] == STARTED && r < 75U) {
        guest(v);
    } else if (life[v] == EMPTY) {
        CHECK(pt_pci_vm_assign(&vm[v]) == 0);
        TRACE("%u VM%u create\n", step, v);
        life[v] = CREATED;
    } else if (life[v] == CREATED && r < 40U) {
        assign(v);
    } else if (life[v] == CREATED && r < 50U) {
        deassign(v);
    } else if (life[v] == CREATED && r < 55U) {
        u32 k = pick_fn(v);

        int rc = pt_pci_dev_intx(&vm[v], fns[k].bdf);

        TRACE("%u VM%u intx %x: %d\n", step, v, fns[k].bdf, rc);
    } else if (life[v] == CREATED && r < 90U) {
        TRACE("%u VM%u start\n", step, v);
        life[v] = STARTED;
    } else if (life[v] == STARTED && r < 92U) {
        TRACE("%u VM%u reset\n", step, v);
        pt_pci_vm_quiesce(&vm[v]);                 /* vm_reset: bindings kept */
        life[v] = CREATED;
    } else if (r >= 98U) {
        TRACE("%u VM%u destroy\n", step, v);
        destroy(v);
    }
    check_all();
}

/* the placed BAR window, mapped where the BARs are: the MSI-X tables */
static void map_bars(void)
{
    const struct pci_sriov *s = &pci_sriovs[0];

    span_lo = BOARD_PCIE_MMIO;
    span_hi = span_lo;
    for (u32 i = 0; i < pci_n_pdevs; i++)
        for (u32 b = 0; b < 6U; b++)
            if (!pci_pdevs[i].bar[b].io && pci_pdevs[i].bar[b].base + pci_pdevs[i].bar[b].size > span_hi)
                span_hi = pci_pdevs[i].bar[b].base + pci_pdevs[i].bar[b].size;
    if (s->vf_bar[0].base + VF_BAR_SZ * NVF > span_hi)
        span_hi = s->vf_bar[0].base + VF_BAR_SZ * NVF;
    if (span_hi - span_lo > (u64)SPAN_PAGES << 12 ||
        mmap((void *)(uintptr_t)span_lo, span_hi - span_lo, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)(uintptr_t)span_lo) {
        printf("FAIL pci_cfg_fuzz: no room for the BAR window at 0x%llx\n", (unsigned long long)span_lo);
        exit(1);
    }
    fns[F_PF].tbl = rec(F_PF)->bar[2].base;
    fns[F_PF].pba = fns[F_PF].tbl + 0x2000U;
    fns[F_PL].tbl = rec(F_PL)->bar[0].base + 0x1000U;
    fns[F_PL].pba = fns[F_PL].tbl + 0x800U;
    for (u32 i = 0; i < NVF; i++) {
        fns[F_VF0 + i].tbl = s->vf_bar[0].base + VF_BAR_SZ * i;
        fns[F_VF0 + i].pba = fns[F_VF0 + i].tbl + 0x2000U;
    }
    for (u32 k = 0; k < NF; k++)
        tbl_reset(&fns[k]);
}

/*
 * A function with no reset (00:02.0) whose guest turned Memory Space off
 * with an MSI-X vector unmasked: the quiesce cannot reach the table
 * (decodes() is false), so the device keeps the vector unmasked with the
 * hypervisor's message while its binding is released. The next guest's
 * MSI-X Enable (Bus Master on, Memory Space off: no table access needed)
 * lets the device send a message no binding of that VM stands for.
 */
static void test_stale_vector(void)
{
    const struct fn *f = &fns[F_PL];
    const volatile u32 *e = (const volatile u32 *)(uintptr_t)f->tbl;

    keep = true;
    CHECK(pt_pci_vm_assign(&vm[VM_A]) == 0 && pt_pci_dev_assign(&vm[VM_A], PL_BDF) == 0);
    holder[F_PL] = VM_A;
    vbdf_of[F_PL] = PL_BDF;
    (void)ecam_op(VM_A, PL_BDF, CMD, 2, true, 6);                 /* MEM, BME */
    (void)ecam_op(VM_A, PL_BDF, f->msix + 2U, 2, true, 0x8000);  /* MSI-X on */
    msix_at(VM_A, f->tbl, 8, true, HV_PA);
    msix_at(VM_A, f->tbl + 8U, 8, true, 0);                       /* data 0, unmasked */
    CHECK(e[3] == 0U && bind_of(VM_A, PL_BDF, 0) >= 0);
    (void)ecam_op(VM_A, PL_BDF, CMD, 2, true, 4);                 /* MEM off, BME on */
    pt_pci_vm_quiesce(&vm[VM_A]);
    CHECK(pt_pci_dev_deassign(&vm[VM_A], PL_BDF) == 0);
    holder[F_PL] = -1;
    CHECK(bind_of(VM_A, PL_BDF, 0) < 0);
    CHECK((e[3] & 1U) != 0U && "a released vector left unmasked in the device");
    CHECK(pt_pci_vm_assign(&vm[VM_B]) == 0 && pt_pci_dev_assign(&vm[VM_B], PL_BDF) == 0);
    holder[F_PL] = VM_B;
    (void)ecam_op(VM_B, PL_BDF, CMD, 2, true, 4);                 /* BME only */
    (void)ecam_op(VM_B, PL_BDF, f->msix + 2U, 2, true, 0x8000);
    check_msix(F_PL);                       /* the device may send: whose binding? */
    CHECK(pt_pci_dev_deassign(&vm[VM_B], PL_BDF) == 0);
    holder[F_PL] = -1;
    keep = false;
}

/* VM-A given the PF, seen at 00:01.0, decoding and bus mastering */
static void pf_to_a(void)
{
    keep = true;
    CHECK(pt_pci_vm_assign(&vm[VM_A]) == 0 && pt_pci_dev_assign(&vm[VM_A], PF_BDF) == 0);
    holder[F_PF] = VM_A;
    vbdf_of[F_PF] = (u16)RP_BDF;
    CHECK(pt_pci_host_bdf(&vm[VM_A], RP_BDF) == PF_BDF);
    (void)ecam_op(VM_A, RP_BDF, CMD, 2, true, 6);
}

static void pf_back(void)
{
    CHECK(pt_pci_dev_deassign(&vm[VM_A], PF_BDF) == 0);
    holder[F_PF] = -1;
    keep = false;
}

/* MSI-X vector i of the PF: message, then unmasked */
static void pf_vector(u32 i)
{
    u64 e = fns[F_PF].tbl + 16U * i;

    msix_at(VM_A, e, 8, true, HV_PA);
    msix_at(VM_A, e + 8U, 8, true, 0x31U);
}

/*
 * MSI and MSI-X vector 0 of one function share a binding (pci_vdev.c binds
 * both as index 0): with MSI on, unmasking vector 0 finds the binding there
 * (ptdev_msi_set 0), so the device's vector is unmasked with the message
 * it had -- 0, never the hypervisor's; MSI turned off then releases the
 * binding vector 0 still sends through.
 */
static void test_msi_msix_share(void)
{
    const volatile u32 *e = (const volatile u32 *)(uintptr_t)fns[F_PF].tbl;
    u32 c = fns[F_PF].msi;

    pf_to_a();
    (void)ecam_op(VM_A, RP_BDF, c + 4U, 4, true, (u32)HV_PA);
    (void)ecam_op(VM_A, RP_BDF, c + 8U, 4, true, 0);
    (void)ecam_op(VM_A, RP_BDF, c + 0x0CU, 2, true, 0x30);
    (void)ecam_op(VM_A, RP_BDF, c + 2U, 2, true, 1);             /* MSI on */
    CHECK((get(&fns[F_PF], c + 2U, 2) & 1U) != 0U);
    (void)ecam_op(VM_A, RP_BDF, fns[F_PF].msix + 2U, 2, true, 0x8000);
    pf_vector(0);
    CHECK(e[3] == 0U && "vector 0 unmasked");
    CHECK((e[0] | (u64)e[1] << 32) == HV_PA && "the device sends vector 0 to the hypervisor's doorbell");
    (void)ecam_op(VM_A, RP_BDF, c + 2U, 2, true, 0);             /* MSI off */
    check_msix(F_PF);                       /* vector 0 still bound? */
    pf_back();
    fn_reset(&fns[F_PF]);
}

/*
 * A reset the guest starts (Initiate FLR, the AF's FLR, D3hot to D0)
 * clears the device's MSI and
 * MSI-X, not the shadow and its bindings: Linux's restore after the reset
 * (pci_restore_msi_state) writes the same messages, which find their
 * bindings (ptdev_msi_set 0), so nothing reaches the device -- MSI stays
 * off, and an MSI-X vector is unmasked with the reset's message, 0.
 */
static void test_guest_reset(u32 how, bool imm)
{
    const volatile u32 *e = (const volatile u32 *)(uintptr_t)(fns[F_PF].tbl + 16U);
    u32 c = fns[F_PF].msi;

    fns[F_PF].init[STATUS] |= imm ? 1U : 0U;        /* Immediate Readiness */
    fns[F_PF].cs[STATUS] |= imm ? 1U : 0U;
    pf_to_a();
    (void)ecam_op(VM_A, RP_BDF, c + 4U, 4, true, (u32)HV_PA);
    (void)ecam_op(VM_A, RP_BDF, c + 0x0CU, 2, true, 0x30);
    (void)ecam_op(VM_A, RP_BDF, c + 2U, 2, true, 1);
    (void)ecam_op(VM_A, RP_BDF, fns[F_PF].msix + 2U, 2, true, 0x8000);
    pf_vector(1);
    CHECK(e[3] == 0U && (e[0] | (u64)e[1] << 32) == HV_PA);
    if (how == 0U) {
        (void)ecam_op(VM_A, RP_BDF, fns[F_PF].pcie + 8U, 2, true, 0x8000);   /* Initiate FLR */
    } else if (how == 1U) {
        (void)ecam_op(VM_A, RP_BDF, fns[F_PF].af + 4U, 1, true, 1);         /* AF Initiate FLR */
    } else {
        (void)ecam_op(VM_A, RP_BDF, fns[F_PF].pm + 4U, 2, true, 3);         /* D3hot */
        CHECK((get(&fns[F_PF], CMD, 2) & 7U) == 6U && e[3] == 0U);     /* D3hot keeps its state */
        (void)ecam_op(VM_A, RP_BDF, fns[F_PF].pm + 4U, 2, true, 0);         /* D0: a reset */
    }
    CHECK(get(&fns[F_PF], CMD, 2) == 0U && e[3] == 1U);
    if (!imm)
        now_t += 200000U;                   /* Linux waits it out; not after an FLR then */
    CHECK((ecam_op(VM_A, RP_BDF, c + 2U, 2, false, 0) & 1U) == 0U &&
          (ecam_op(VM_A, RP_BDF, fns[F_PF].msix + 2U, 2, false, 0) & 0x8000U) == 0U &&
          "the guest reads MSI and MSI-X off, as after reset");
    /* as pci_restore_state: command, MSI, MSI-X and its table */
    (void)ecam_op(VM_A, RP_BDF, CMD, 2, true, 6);
    (void)ecam_op(VM_A, RP_BDF, c + 4U, 4, true, (u32)HV_PA);
    (void)ecam_op(VM_A, RP_BDF, c + 0x0CU, 2, true, 0x30);
    (void)ecam_op(VM_A, RP_BDF, c + 2U, 2, true, 1);
    CHECK((get(&fns[F_PF], c + 2U, 2) & 1U) != 0U && "MSI on again in the device");
    check_msi(F_PF);
    (void)ecam_op(VM_A, RP_BDF, fns[F_PF].msix + 2U, 2, true, 0x8000);
    pf_vector(1);
    CHECK(e[3] == 0U && (e[0] | (u64)e[1] << 32) == HV_PA && "vector 1 unmasked with the hypervisor's message");
    check_msix(F_PF);
    pf_back();
    fns[F_PF].init[STATUS] &= (u8)~1U;
    fn_reset(&fns[F_PF]);
}

/*
 * A function that does not answer memory -- in D3hot, in the 10 ms after
 * it, in the 100 ms after an FLR -- has its table left alone: the guest's
 * table accesses are dropped (as the function would), and the quiesce of
 * one left in D3hot brings it to D0 and waits before it masks what its
 * guest left unmasked. The fake device fails any access in between.
 */
static void test_not_answering(void)
{
    const volatile u32 *e = (const volatile u32 *)(uintptr_t)fns[F_PF].tbl;
    u32 pm = fns[F_PF].pm + 4U, x = fns[F_PF].msix + 2U;

    pf_to_a();
    (void)ecam_op(VM_A, RP_BDF, x, 2, true, 0x8000);
    pf_vector(1);
    CHECK(e[7] == 0U);
    (void)ecam_op(VM_A, RP_BDF, pm, 2, true, 3);             /* D3hot */
    pf_vector(2);
    CHECK(e[11] == 1U && "in D3hot: dropped");
    (void)ecam_op(VM_A, RP_BDF, pm, 2, true, 0);             /* D0: a reset, then 10 ms */
    (void)ecam_op(VM_A, RP_BDF, CMD, 2, true, 6);
    (void)ecam_op(VM_A, RP_BDF, x, 2, true, 0x8000);
    pf_vector(2);
    CHECK(e[11] == 1U && "leaving D3hot: dropped");
    now_t += 200000U;
    pf_vector(2);
    CHECK(e[11] == 0U && "answering again");
    (void)ecam_op(VM_A, RP_BDF, fns[F_PF].pcie + 8U, 2, true, 0x8000);   /* Initiate FLR */
    (void)ecam_op(VM_A, RP_BDF, CMD, 2, true, 6);
    (void)ecam_op(VM_A, RP_BDF, x, 2, true, 0x8000);
    pf_vector(2);
    CHECK(e[11] == 1U && "in the reset: dropped");
    now_t += 200000U;
    pf_vector(2);
    CHECK(e[11] == 0U);
    (void)ecam_op(VM_A, RP_BDF, pm, 2, true, 3);             /* left in D3hot */
    pf_back();
    CHECK(e[11] == 1U && (get(&fns[F_PF], fns[F_PF].pm + 4U, 2) & 3U) == 0U);
    fn_reset(&fns[F_PF]);
}

/*
 * One without a reset (no FLR, No_Soft_Reset) left in D3hot: only the
 * quiesce's wait for D0 lets it mask the vectors, or the function would
 * go to no VM again.
 */
static void test_no_reset_left_low(void)
{
    struct fn *f = &fns[F_PF], keep_f = *f;
    const volatile u32 *e = (const volatile u32 *)(uintptr_t)f->tbl;

    f->init[f->pcie + 7U] = 0;                      /* Device Capabilities: no FLR */
    f->init[f->af + 3U] = 0;
    f->init[f->pm + 4U] = 0x08;                     /* No_Soft_Reset */
    f->flr_cap = false;
    fn_reset(f);
    pf_to_a();
    (void)ecam_op(VM_A, RP_BDF, f->msix + 2U, 2, true, 0x8000);
    pf_vector(1);
    CHECK(e[7] == 0U);
    (void)ecam_op(VM_A, RP_BDF, f->pm + 4U, 2, true, 3);
    pf_back();
    CHECK(e[7] == 1U && !rec(F_PF)->unmasked_left && "masked once in D0");
    pf_to_a();                                      /* given out again */
    pf_back();
    memcpy(f->init, keep_f.init, sizeof(f->init));
    f->flr_cap = keep_f.flr_cap;
    fn_reset(f);
}

/*
 * While a VF of it is lent, the PF's resets are dropped (Initiate FLR,
 * the AF's FLR, D3hot): the function keeps its MSI-X, and so do the
 * shadow and the bindings.
 */
static void test_lent_pf_reset(void)
{
    const volatile u32 *e = (const volatile u32 *)(uintptr_t)(fns[F_PF].tbl + 16U);
    const struct { u32 off; u8 size; u32 val; } w[] = {
        { fns[F_PF].pcie + 8U, 2, 0x8000U }, { fns[F_PF].af + 4U, 1, 1U },
        { fns[F_PF].pm + 4U, 2, 3U }, { fns[F_PF].pm + 4U, 2, 0U },
    };
    u32 r0;

    pf_to_a();
    (void)ecam_op(VM_A, RP_BDF, SRIOV + 0x10U, 2, true, 1);  /* NumVFs 1, VF Enable, VF MSE */
    (void)ecam_op(VM_A, RP_BDF, SRIOV + 8U, 2, true, PCI_SRIOV_VFE | PCI_SRIOV_MSE);
    now_t += 200000U;
    CHECK(vf_present(0) && pt_pci_vm_assign(&vm[VM_B]) == 0 && pt_pci_dev_assign(&vm[VM_B], fns[F_VF0].bdf) == 0);
    holder[F_VF0] = VM_B;
    (void)ecam_op(VM_A, RP_BDF, fns[F_PF].msix + 2U, 2, true, 0x8000);
    pf_vector(1);
    r0 = fns[F_PF].resets;
    for (u32 i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
        (void)ecam_op(VM_A, RP_BDF, w[i].off, w[i].size, true, w[i].val);
        CHECK(fns[F_PF].resets == r0 && e[3] == 0U && (e[0] | (u64)e[1] << 32) == HV_PA &&
              bind_of(VM_A, RP_BDF, 1) >= 0 &&
              (ecam_op(VM_A, RP_BDF, fns[F_PF].msix + 2U, 2, false, 0) & 0x8000U) != 0U &&
              "a lent PF's reset dropped: MSI-X, shadow and binding kept");
        check_msix(F_PF);
    }
    CHECK(pt_pci_dev_deassign(&vm[VM_B], fns[F_VF0].bdf) == 0);
    holder[F_VF0] = -1;
    pf_back();
    fn_reset(&fns[F_PF]);
}

/*
 * A VF of a PF out of D0 (D2, D3hot) is lent to no VM: the PF's power
 * state is frozen while one is lent, and D0 would be a reset there. The
 * refusal leaves nothing behind; in D0 again the lend goes through.
 */
static void test_lend_pf_low(u32 state)
{
    pf_to_a();
    (void)ecam_op(VM_A, RP_BDF, SRIOV + 0x10U, 2, true, 1);
    (void)ecam_op(VM_A, RP_BDF, SRIOV + 8U, 2, true, PCI_SRIOV_VFE | PCI_SRIOV_MSE);
    (void)ecam_op(VM_A, RP_BDF, fns[F_PF].pm + 4U, 2, true, state);
    now_t += 200000U;
    CHECK(vf_present(0) && pt_pci_vm_assign(&vm[VM_B]) == 0);
    CHECK(pt_pci_dev_assign(&vm[VM_B], fns[F_VF0].bdf) != 0 && pci_sriovs[0].lent == 0U &&
          vf_present(0) && "refused under a PF out of D0, nothing left");
    (void)ecam_op(VM_A, RP_BDF, fns[F_PF].pm + 4U, 2, true, 0);
    now_t += 200000U;
    CHECK(vf_present(0) || state == 3U);            /* D3hot to D0 resets the PF: VFs off */
    if (state != 3U) {
        CHECK(pt_pci_dev_assign(&vm[VM_B], fns[F_VF0].bdf) == 0 && pci_sriovs[0].lent == 1U);
        holder[F_VF0] = VM_B;
        CHECK(pt_pci_dev_deassign(&vm[VM_B], fns[F_VF0].bdf) == 0);
        holder[F_VF0] = -1;
    }
    pf_back();
    fn_reset(&fns[F_PF]);
}

int main(void)
{
    const char *e = getenv("PCI_FUZZ_SEED"), *n = getenv("PCI_FUZZ_STEPS");
    u32 steps = n != NULL ? (u32)strtoul(n, NULL, 0) : 20000U;

    seed = e != NULL ? strtoull(e, NULL, 0) : 1U;
    trace = getenv("PCI_FUZZ_TRACE") != NULL;
    rs = seed * 0x9E3779B97F4A7C15ULL + 1U;
    board();
    pci_scan(true);
    pci_place_bars(BOARD_PCIE_MMIO, BOARD_PCIE_MMIO_SIZE);
    for (u32 k = 0; k < NF; k++)
        fns[k].writes = 0;
    map_bars();
    if (rec(F_PF) == NULL || rec(F_PL) == NULL || pci_n_sriovs != 1U || rec(F_PF)->msix == 0U ||
        rec(F_PL)->msix == 0U || pci_sriovs[0].vf_bar[0].base == 0U) {
        printf("FAIL pci_cfg_fuzz: the fake bus did not scan as built\n");
        return 1;
    }
    for (u32 v = 0; v < NV; v++) {
        vm[v].id = v;
        cfg[v].load_order = VM_LOAD_POST_LAUNCHED;
        vm[v].config = &cfg[v];
    }
    for (u32 k = 0; k < NF; k++)
        holder[k] = -1;
    e = getenv("PCI_FUZZ_DIRECTED");
    if (e == NULL || strcmp(e, "0") != 0) {     /* 0: the fuzz alone */
        test_stale_vector();
        fn_reset(&fns[F_PL]);               /* the fuzz starts from power-on */
        test_msi_msix_share();
        for (u32 how = 0; how < 3U; how++)
            test_guest_reset(how, false);
        test_guest_reset(0, true);          /* Immediate Readiness: FLR, AF FLR */
        test_guest_reset(1, true);
        test_not_answering();
        test_no_reset_left_low();
        test_lent_pf_reset();
        test_lend_pf_low(2);
        test_lend_pf_low(3);
        fns[F_PF].cs[CMD + 1U] |= 4U;       /* INTx off again after the fn_resets above */
        fns[F_PL].cs[CMD + 1U] |= 4U;
        keep = true;
        for (u32 k = 0; k < NBIND; k++)
            CHECK(!binds[k].used);
        keep = false;
    }
    for (u32 k = 0; k < NF; k++)
        fns[k].writes = 0;
    fail_1_in = 16U;
    for (step = 0; step < steps; step++)
        one_step();
    keep = true;
    if (steps >= 20000U)
        CHECK(n_lend != 0U && n_bind != 0U && n_pf_reset != 0U && n_vf_on != 0U && n_back != 0U &&
              n_destroy != 0U && n_quiet != 0U && n_raw != 0U);
    if (trace || steps >= 20000U)
        printf("pci_cfg_fuzz: %u lends, %u bindings, %u PF resets, %u VFs on, %u deassigns, "
               "%u destroys\n", n_lend, n_bind, n_pf_reset, n_vf_on, n_back, n_destroy);
    printf("pci_cfg_fuzz %s (seed %llu, %u steps, %u checks)\n", fails ? "FAIL" : "PASS",
           (unsigned long long)seed, steps, checks);
    return fails != 0U;
}
