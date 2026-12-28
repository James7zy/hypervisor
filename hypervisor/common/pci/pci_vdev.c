/* SPDX-License-Identifier: BSD-3-Clause */
/* a passed-through function's configuration space as its VM sees
 * it (see <pci.h>). Every arch: x86's 0xCFC window, arm64's ECAM trap.
 * its MSI / MSI-X shadow and the trapped MSI-X table (ADR-0044). */
#include <pci.h>
#include <mmio.h>
#include <ptdev.h>
#include <spinlock.h>
#include <vm.h>
#include <vm_mem.h>
#include <hypercall.h>
#include <cpu.h>
#include <printk.h>
#include <vm_config.h>

#define CMD_PASS 0x0406U        /* Memory Space, Bus Master, INTx Disable */
#define CMD_INTX_DIS 0x0400U
#define CMD_MEM  0x0002U
#define CAP_PM   0x01U
#define CAP_PCIE 0x10U
#define CAP_AF   0x13U
#define PM_STATE 0x0003U        /* PMCSR PowerState */
#define PM_NSR   0x0008U        /* PMCSR No_Soft_Reset */
#define STATUS_IMM_READY 0x0001U /* Status: Immediate Readiness */
#define AF_FLR   0x0001U        /* AF Control: Initiate FLR */
#define AF_CAPS  3U             /* AF Capabilities: TP (bit 0), FLR (bit 1) */
#define AF_CTL   4U
#define AF_STA   5U             /* AF Status: TP (bit 0) */
#define DEVCAP_FLR   (1U << 28)
#define DEVCTL_FLR   0x8000U    /* Initiate Function Level Reset */
#define DEVSTA_TRPND 0x0020U    /* Transactions Pending */
/* Device Control bits that reach beyond the function (VFIO keeps them too):
 * Max_Payload_Size above the upstream port's makes malformed TLPs, which
 * may take the host down; Phantom Functions add requester ids. */
#define DEVCTL_KEEP  0x02E0U
#define DEVCTL2_KEEP 0x0020U    /* ARI Forwarding Enable */
#define BAR0     0x10U
#define BAR_END  0x28U
#define ROM      0x30U
#define CAPS     0x40U
#define MSI_EN   0x0001U
#define MSI_MME  0x0070U
#define MSI_RO   0x0180U        /* 64-bit, per-vector masking: the device's */
#define MSIX_EN  0x8000U
#define MSIX_FM  0x4000U
#define VEC_MASK 0x1U
#define PAGE     0x1000ULL

/* One for every function: a guest's configuration and MSI-X table writes
 * are serialized, so the shadow, the bindings and the device agree, and
 * the BAR is never touched once another vCPU has turned decoding off.
 * Lock order: this, ptdev_lock, the arch's. */
static struct spinlock vdev_lock = SPINLOCK_INIT;

/* What BAR i of `bar` reads while being sized: the mask hardware answers. */
static u32 bar_mask(const struct pci_bar *bar, u32 i, u32 phys)
{
    const struct pci_bar *b = &bar[i];

    if (b->size != 0U)
        return (u32)~(b->size - 1U) | (phys & (b->io ? 3U : 0xFU));
    if (i > 0U && bar[i - 1U].is64)
        return (u32)(~(bar[i - 1U].size - 1U) >> 32);
    return 0;
}

/* Capability `id`'s offset, 0 if the function has none. */
static u32 cap_of(u16 bdf, u32 id)
{
    u32 c = (pci_cfg_read(bdf, 0x06, 2) & 0x10U) != 0U ? pci_cfg_read(bdf, 0x34, 1) & 0xFCU : 0U;

    for (u32 n = 0; c >= CAPS && n < 48U; n++) {
        if (pci_cfg_read(bdf, c, 1) == id)
            return c;
        c = pci_cfg_read(bdf, c + 1U, 1) & 0xFCU;
    }
    return 0;
}

/* `val`, written at `off`, with the bits `keep` marks in its dword taken
 * from the device instead. */
static u32 keep_hw(u16 bdf, u32 off, u32 size, u32 val, u32 keep)
{
    u32 sh = 8U * (off & 3U), k = (keep >> sh) & (size == 4U ? ~0U : (1U << (8U * size)) - 1U);

    return (val & ~k) | ((pci_cfg_read(bdf, off & 0xFCU, 4) >> sh) & k);
}

/* A function reset (the guest's FLR or D3hot to D0, or the quiesce's)
 * clears the BARs: put the checked addresses back before decoding starts
 * (ACRN's vpci does the same). The type bits are read-only. */
static void restore_bars(const struct pci_pdev *p)
{
    for (u32 i = 0; i < 6U; i++) {
        if (p->bar[i].size == 0U)
            continue;
        pci_cfg_write(p->bdf, BAR0 + 4U * i, 4, (u32)p->bar[i].base);
        if (p->bar[i].is64)
            pci_cfg_write(p->bdf, BAR0 + 4U * i + 4U, 4, (u32)(p->bar[i].base >> 32));
    }
}

/* BAR register i of a lent VF: its own read 0 (PCIe 9.3.4.1.11), so its
 * slice of its PF's VF BAR, with that BAR's type bits. */
static u32 vf_bar(const struct pci_pdev *p, u32 i)
{
    const struct pci_sriov *s = &pci_sriovs[p->vf - 1U];

    if (p->bar[i].size != 0U)
        return (u32)p->bar[i].base | (pci_cfg_read(s->pf, s->cap + PCI_SRIOV_VF_BAR + 4U * i, 4) & 0xFU);
    return i > 0U && p->bar[i - 1U].is64 ? (u32)(p->bar[i - 1U].base >> 32) : 0U;
}

static bool sizing(const struct pci_vdev *v, u32 dw)
{
    return dw >= BAR0 && dw < BAR_END && (v->sizing & (1U << ((dw - BAR0) / 4U))) != 0U;
}

/* The header of an MSI or MSI-X capability the scan did not record. */
static bool null_dw(const struct pci_pdev *p, u32 dw)
{
    return dw >= CAPS && dw < 0x100U && ((p->nullcap >> ((dw - CAPS) / 4U)) & 1U) != 0U;
}

/* Only its Next pointer; all ones if the function does not answer. */
static u32 null_read(const struct pci_pdev *p, u32 dw)
{
    u32 d = pci_cfg_read(p->bdf, dw, 4);

    return d == ~0U ? d : d & 0xFF00U;
}

/* Command as the VM sees it: INTx Disable, left on for whoever shares the
 * pin, reads 0 as after a reset until the VM writes the register. All
 * ones: the function does not answer yet (Linux's pci_dev_wait). */
static u32 cmd_view(const struct pci_vdev *v, u32 d)
{
    return v->cmd_set || d == ~0U ? d : d & ~CMD_INTX_DIS;
}

/* A dword `old` with the `size` bytes at `off` replaced by `val`. */
static u32 merge(u32 old, u32 off, u32 size, u32 val)
{
    u32 sh = 8U * (off & 3U), m = (size == 4U ? ~0U : (1U << (8U * size)) - 1U) << sh;

    return (old & ~m) | ((val << sh) & m);
}

/* MSI Data's offset in the capability (after Upper Address if 64-bit). */
static u32 msi_data_off(const struct pci_pdev *p)
{
    return (p->msi_ctl & 0x80U) != 0U ? 0x0CU : 0x08U;
}

/* A dword the MSI shadow answers for: control, address (upper), data.
 * Mask and Pending (per-vector masking) are the device's. */
static bool msi_dw(const struct pci_pdev *p, u32 dw)
{
    return p->msi != 0U && dw >= p->msi && dw <= p->msi + msi_data_off(p);
}

static u32 msi_read(const struct pci_vdev *v, u32 dw)
{
    const struct pci_pdev *p = v->p;
    u32 r = dw - p->msi;

    if (r == 0U)            /* Multiple Message Capable / Enable read 0 */
        return (pci_cfg_read(p->bdf, dw, 4) & 0xFFFFU) |
               ((u32)((p->msi_ctl & MSI_RO) | v->msi_ctl) << 16);
    if (r == 4U)
        return (u32)v->msi_addr;
    if (r == msi_data_off(p))
        return v->msi_data;
    return (u32)(v->msi_addr >> 32);
}

/* The device follows the guest's MSI: enabled, the vector is bound and,
 * the first time, the device gets the hypervisor's message and is
 * enabled; a later rebind leaves the device alone (its message never
 * changes), so a function without per-vector masking has no half-old,
 * half-new window. Refused or disabled, the device's MSI is off. */
static void msi_sync(struct pci_vdev *v, bool was)
{
    const struct pci_pdev *p = v->p;
    u32 c = p->msi + 2U, ctl = pci_cfg_read(p->bdf, c, 2), pd = 0;
    u64 pa = 0;
    int rc;

    if ((v->msi_ctl & MSI_EN) == 0U) {
        if (was) {
            pci_cfg_write(p->bdf, c, 2, ctl & ~MSI_EN);
            ptdev_msi_clear(v->m, v->vbdf, PCI_MSI_IDX);
        }
        return;
    }
    rc = ptdev_msi_set(v->m, v->vbdf, PCI_MSI_IDX, v->msi_addr, v->msi_data, &pa, &pd);
    if (rc < 0) {
        pci_cfg_write(p->bdf, c, 2, ctl & ~MSI_EN);
    } else if (rc == 1) {
        pci_cfg_write(p->bdf, p->msi + 4U, 4, (u32)pa);
        if ((p->msi_ctl & 0x80U) != 0U)
            pci_cfg_write(p->bdf, p->msi + 8U, 4, (u32)(pa >> 32));
        pci_cfg_write(p->bdf, p->msi + msi_data_off(p), 2, pd);
        pci_cfg_write(p->bdf, c, 2, (ctl & ~MSI_MME) | MSI_EN);    /* one vector */
    }
}

static void msi_write(struct pci_vdev *v, u32 dw, u32 off, u32 size, u32 val)
{
    const struct pci_pdev *p = v->p;
    u32 r = dw - p->msi, d = merge(msi_read(v, dw), off, size, val);
    bool was = (v->msi_ctl & MSI_EN) != 0U;

    if (r == 0U)
        v->msi_ctl = (u16)((d >> 16) & MSI_EN);       /* MME: one vector only */
    else if (r == 4U)
        v->msi_addr = (v->msi_addr & ~0xFFFFFFFFULL) | (d & ~3U);
    else if (r == msi_data_off(p))
        v->msi_data = (u16)d;
    else
        v->msi_addr = (v->msi_addr & 0xFFFFFFFFULL) | ((u64)d << 32);
    msi_sync(v, was);
}

/* The vectors the guest sees: Table Size, capped. */
static u32 vmsix_n(const struct pci_pdev *p)
{
    return p->msix_n < PCI_VMSIX_MAX ? p->msix_n : PCI_VMSIX_MAX;
}

static u32 msix_read(const struct pci_vdev *v)
{
    return (pci_cfg_read(v->p->bdf, v->p->msix, 4) & 0xFFFFU) |
           ((u32)v->msix_ctl | (vmsix_n(v->p) - 1U)) << 16;
}

/* Enable and Function Mask: the guest's, and the device's too. */
static void msix_write(struct pci_vdev *v, u32 off, u32 size, u32 val)
{
    u32 c = v->p->msix + 2U, d = merge(msix_read(v), off, size, val);

    v->msix_ctl = (u16)((d >> 16) & (MSIX_EN | MSIX_FM));
    pci_cfg_write(v->p->bdf, c, 2,
                  (pci_cfg_read(v->p->bdf, c, 2) & ~(MSIX_EN | MSIX_FM)) | v->msix_ctl);
}

/* ---- a PF's extended space (see <pci.h>) ---- */

static u32 ext_read(const struct pci_vdev *v, u32 dw)
{
    const struct pci_sriov *s = pci_sriov_of(v->p->bdf);
    u32 c = s != NULL ? s->cap : 0U, d;

    if (s == NULL)
        return ~0U;
    if (dw == 0x100U && c != 0x100U)
        return c << 20;                 /* ID 0, version 0: next is it */
    if (dw < c || dw >= c + 0x40U)
        return ~0U;
    d = pci_cfg_read(v->p->bdf, dw, 4);
    if (dw == c)
        return d & 0xFFFFFU;            /* the last */
    /* Function Dependency Link, a function number: Linux takes it as the
     * PF's devfn (bar a Root Complex endpoint), so in the VM's numbering. */
    if (dw == c + PCI_SRIOV_NUM)
        return (d & ~0xFF0000U) | (((v->vbdf & 0xF8U) | ((d >> 16) & 7U)) << 16);
    if (dw >= c + PCI_SRIOV_VF_BAR && dw < c + PCI_SRIOV_VF_BAR + 24U &&
        (v->vf_sizing & (1U << ((dw - c - PCI_SRIOV_VF_BAR) / 4U))) != 0U)
        return bar_mask(s->vf_bar, (dw - c - PCI_SRIOV_VF_BAR) / 4U, d);
    return d;
}

static void ext_write(struct pci_vdev *v, u32 off, u32 size, u32 val)
{
    struct pci_sriov *s = pci_sriov_of(v->p->bdf);
    u32 dw = off & 0xFFCU, c = s != NULL ? s->cap : 0U;

    if (s == NULL || dw < c || dw >= c + 0x40U)
        return;
    if (dw >= c + PCI_SRIOV_VF_BAR && dw < c + PCI_SRIOV_VF_BAR + 24U && size == 4U) {
        u8 bit = (u8)(1U << ((dw - c - PCI_SRIOV_VF_BAR) / 4U));

        v->vf_sizing = val == ~0U ? (u8)(v->vf_sizing | bit) : (u8)(v->vf_sizing & ~bit);
    } else if (dw == c + PCI_SRIOV_CTL && (off & 3U) < 2U) {
        /* the Status half: VF Migration Status only, not the guest's */
        pci_sriov_ctl(s, v->vbdf, merge(pci_cfg_read(s->pf, dw, 2), off, size, val) & 0xFFFFU);
    } else if (dw == c + PCI_SRIOV_NUM && (off & 3U) < 2U && !s->on) {
        pci_cfg_write(s->pf, dw, 2, merge(pci_cfg_read(s->pf, dw, 2), off, size, val) & 0xFFFFU);
    } else if (dw == c + PCI_SRIOV_PAGE && size == 4U && val == 1U) {
        pci_cfg_write(s->pf, dw, 4, val);
    }
}

const struct pci_pdev *pci_vdev_vf(const struct pci_vdev *v, u16 vbdf)
{
    const struct pci_sriov *s = v->p != NULL ? pci_sriov_of(v->p->bdf) : NULL;
    u32 d, i;

    if (s == NULL || !__atomic_load_n(&s->on, __ATOMIC_ACQUIRE) || vbdf < v->vbdf)
        return NULL;
    d = (u32)vbdf - v->vbdf;
    if (d < s->offset)
        return NULL;
    d -= s->offset;
    if (s->stride == 0U)                /* one VF */
        i = d == 0U ? 0U : s->num;
    else
        i = d % s->stride == 0U ? d / s->stride : s->num;
    if (i >= s->num || (i < 64U && ((__atomic_load_n(&s->lent, __ATOMIC_RELAXED) >> i) & 1U) != 0U))
        return NULL;
    return &pci_pdevs[s->vfs + i];
}

int pci_vf_lend(const struct pci_pdev *vf, bool lend)
{
    struct pci_sriov *s = &pci_sriovs[vf->vf - 1U];
    u32 i = (u32)(vf - &pci_pdevs[s->vfs]), pm = cap_of(s->pf, CAP_PM);
    int rc = 0;

    spin_lock(&vdev_lock);              /* against pci_sriov_ctl */
    if (!lend) {
        __atomic_fetch_and(&s->lent, i < 64U ? ~(1ULL << i) : ~0ULL, __ATOMIC_RELAXED);
        if (s->lent == 0U && s->off_due) {
            s->off_due = false;
            pci_sriov_ctl(s, 0, 0);     /* as the PF's VM asked meanwhile */
        }
    } else if (!__atomic_load_n(&s->on, __ATOMIC_ACQUIRE) || i >= s->num || i >= 64U ||
               ((s->lent >> i) & 1U) != 0U ||
               (pci_cfg_read(s->pf, s->cap + PCI_SRIOV_CTL, 2) & PCI_SRIOV_MSE) == 0U ||
               (pm != 0U && (pci_cfg_read(s->pf, pm + 4U, 2) & PM_STATE) != 0U)) {
        rc = -1;                        /* a PF out of D0 stays so while lent */
    } else {
        /* shortcut: its capabilities are read now, taken to be past the
         * 100 ms after VF Enable (PCIe 9.3.3.3.1); hold a lend back that
         * long on a board whose root complex errors on an early read. */
        pci_scan_caps(&pci_pdevs[s->vfs + i]);
        __atomic_fetch_or(&s->lent, 1ULL << i, __ATOMIC_RELAXED);
    }
    spin_unlock(&vdev_lock);
    return rc;
}

/* shortcut: the VF's own registers are read whenever the VM asks, also
 * within the 100 ms after VF Enable when a device may answer with an
 * error (PCIe 9.3.3.3.1; QEMU does not); hold them back for that long on
 * a board whose root complex makes such an answer an SError. */
u32 pci_vdev_vf_read(const struct pci_pdev *vf, u32 off, u32 size)
{
    u32 dw = off & 0xFFCU, d;

    if (dw == 0U)
        d = vf->vendor | ((u32)vf->device << 16);
    else if ((dw >= BAR0 && dw < BAR_END) || dw == ROM)
        d = 0;
    else if (dw >= 0x100U)
        d = ~0U;
    else
        d = pci_cfg_read(vf->bdf, dw, 4);
    d >>= 8U * (off & 3U);
    return size == 4U ? d : d & ((1U << (8U * size)) - 1U);
}

/* As after reset: Command not written, MSI and MSI-X off, every vector masked. */
static void shadow_reset(struct pci_vdev *v)
{
    v->sizing = 0;
    v->vf_sizing = 0;
    v->msi_ctl = 0;
    v->msi_data = 0;
    v->msi_addr = 0;
    v->msix_ctl = 0;
    v->cmd_set = false;
    for (u32 i = 0; i < PCI_VMSIX_MAX; i++)
        v->msix[i] = (struct pci_vmsix){ .ctl = VEC_MASK };
}

/* The function may not answer memory for `ms` from now: answers() keeps
 * the table from it until then; the quiesce waits it out.
 * shortcut: 10 ms out of D3hot also for a device Linux quirks to
 * d3hot_delay 0 (some Intel devices), whose restore is then dropped;
 * track such a device's delay once a board has one. */
static void settle(struct pci_vdev *v, u64 ms)
{
    v->ready_at = cpu_arch_now() + cpu_arch_timer_freq() / 1000U * ms;
}

/* The guest's write of `val` (`size` bytes at `off`, past the header),
 * read before it is made: true if it resets the function, Initiate FLR
 * where it has FLR (PCIe or AF) or D3hot to D0 without No_Soft_Reset.
 * Keeps v->pm_low and v->ready_at: 100 ms after an FLR (PCIe 6.6.2) but
 * for a function with Immediate Readiness (Status bit 0: Linux's pcie_flr
 * and pci_af_flr wait not at all then), 10 after leaving D3hot (PCI PM
 * 5.6.1; D1 and D2 need less). */
static bool resets(struct pci_vdev *v, u32 off, u32 size, u32 val)
{
    u16 b = v->p->bdf;
    u32 dw = off & 0xFFCU, d = merge(0, off, size, val);
    u32 e = cap_of(b, CAP_PCIE), a = cap_of(b, CAP_AF), pm = cap_of(b, CAP_PM);
    bool rst = false;

    if (e != 0U && dw == e + 8U)
        rst = (d & DEVCTL_FLR) != 0U && (pci_cfg_read(b, e + 4U, 4) & DEVCAP_FLR) != 0U;
    else if (a != 0U && dw == a + AF_CTL)
        rst = (d & AF_FLR) != 0U && (pci_cfg_read(b, a + AF_CAPS, 1) & 2U) != 0U;
    else if (pm != 0U && dw == pm + 4U && (off & 3U) == 0U) {
        u32 cs = pci_cfg_read(b, pm + 4U, 2);

        if ((cs & PM_STATE) != 0U && (d & PM_STATE) == 0U)
            settle(v, 10);
        v->pm_low = (d & PM_STATE) != 0U;
        return (cs & PM_STATE) == 3U && (d & PM_STATE) == 0U && (cs & PM_NSR) == 0U;
    }
    if (rst && (pci_cfg_read(b, 0x06, 2) & STATUS_IMM_READY) == 0U)
        settle(v, 100);
    return rst;
}

u32 pci_vdev_read(const struct pci_vdev *v, u32 off, u32 size)
{
    u32 dw = off & 0xFFCU, d;

    if (dw >= 0x100U)
        d = ext_read(v, dw);
    else if (msi_dw(v->p, dw))
        d = msi_read(v, dw);
    else if (v->p->msix != 0U && dw == v->p->msix)
        d = msix_read(v);
    else if (null_dw(v->p, dw))
        d = null_read(v->p, dw);
    else if (dw == 0x04U)
        d = cmd_view(v, pci_cfg_read(v->p->bdf, dw, 4));
    else if (v->p->vf != 0U && dw == 0U)
        d = v->p->vendor | ((u32)v->p->device << 16);
    else if (v->p->vf != 0U && dw >= BAR0 && dw < BAR_END)
        d = vf_bar(v->p, (dw - BAR0) / 4U);
    else
        d = dw == ROM ? 0U : pci_cfg_read(v->p->bdf, dw, 4);

    if (sizing(v, dw))
        d = bar_mask(v->p->bar, (dw - BAR0) / 4U, d);
    d >>= 8U * (off & 3U);
    return size == 4U ? d : d & ((1U << (8U * size)) - 1U);
}

void pci_vdev_write(struct pci_vdev *v, u32 off, u32 size, u32 val)
{
    u32 dw = off & 0xFFCU, sh = 8U * (off & 3U);

    spin_lock(&vdev_lock);
    if (dw >= 0x100U) {
        ext_write(v, off, size, val);
    } else if (msi_dw(v->p, dw)) {
        msi_write(v, dw, off, size, val);
    } else if (v->p->msix != 0U && dw == v->p->msix) {
        msix_write(v, off, size, val);
    } else if (null_dw(v->p, dw)) {
        /* read-only */
    } else if (dw >= CAPS) {
        u32 c = cap_of(v->p->bdf, CAP_PCIE);
        struct pci_sriov *s = pci_sriov_of(v->p->bdf);

        if (c != 0U && dw == c + 0x08U) {
            /* Initiate Function Level Reset takes the VFs away: off first.
             * shortcut: a D3hot to D0 reset does too, unseen here while
             * none is lent; the VFs then read as absent until the VM
             * turns them on again. */
            if (s != NULL && (merge(0, off, size, val) & 0x8000U) != 0U) {
                if (s->lent != 0U)      /* it would take a lent VF away: dropped */
                    val &= ~(0x8000U >> (8U * (off & 3U)));
                else
                    pci_sriov_ctl(s, v->vbdf, 0);
            }
            val = keep_hw(v->p->bdf, off, size, val, DEVCTL_KEEP);
        }
        else if (c != 0U && dw == c + 0x28U)
            val = keep_hw(v->p->bdf, off, size, val, DEVCTL2_KEEP);
        /* Nor the other PF resets while a VF is lent: D3hot to D0 (with
         * No_Soft_Reset 0) and the AF FLR. The PF stays in D0; Linux
         * reads that back and reports the change refused. */
        if (s != NULL && s->lent != 0U) {
            if (dw == cap_of(v->p->bdf, CAP_PM) + 4U)
                val = keep_hw(v->p->bdf, off, size, val, PM_STATE);
            else if (dw == cap_of(v->p->bdf, CAP_AF) + 4U)
                val = keep_hw(v->p->bdf, off, size, val, AF_FLR);
        }
        bool rst = resets(v, off, size, val);

        pci_cfg_write(v->p->bdf, off, size, val);
        /* The device's MSI and MSI-X are as after reset, without the
         * hypervisor's messages: so are the shadow and the bindings, and
         * the guest's restore programs them anew. Nothing touches the
         * device in its reset window. */
        if (rst) {
            shadow_reset(v);
            ptdev_msi_release_dev(v->m, v->vbdf);
        }
    } else if (dw == 0x04U && sh < 16U) {
        /* The command bytes written; the status half (RW1C) is dropped. */
        u32 m = ((size == 4U ? 0xFFFFU : (1U << (8U * size)) - 1U) << sh) & 0xFFFFU;
        u32 cmd = pci_cfg_read(v->p->bdf, 0x04, 2);
        u32 want = (cmd_view(v, cmd) & ~m) | ((val << sh) & m);
        u32 out = (cmd & ~CMD_PASS) | (want & CMD_PASS);

        /* one seen away from its host BDF keeps INTx off unless its line
         * is m's now (a release may have given it away): else its port's
         * line may be another VM's. vdev_lock -> ptdev_lock, as MSI.
         * shortcut: a line released under a running guest is re-forced at
         * its next command write, not at the release (the Service VM is
         * trusted with lines already, hc_ptdev_assign); force it there if
         * a less trusted caller ever releases. */
        if (v->vbdf != v->p->bdf && !ptdev_bound(v->m, __atomic_load_n(&v->intx, __ATOMIC_ACQUIRE)))
            out |= CMD_INTX_DIS;

        if ((out & CMD_MEM) != 0U && (cmd & CMD_MEM) == 0U && v->p->vf == 0U)
            restore_bars(v->p);         /* a VF's MEM reads 0, its BARs too */
        pci_cfg_write(v->p->bdf, 0x04, 2, out);
        v->cmd_set = true;
    } else if (dw >= BAR0 && dw < BAR_END && size == 4U) {
        u8 bit = (u8)(1U << ((dw - BAR0) / 4U));

        v->sizing = val == 0xFFFFFFFFU ? (u8)(v->sizing | bit) : (u8)(v->sizing & ~bit);
    }
    spin_unlock(&vdev_lock);
}

/* ---- the MSI-X table and PBA pages, trapped ---- */

/* Host-physical address of an "offset | BIR" dword of the capability. */
static u64 bar_pa(const struct pci_pdev *p, u32 ob)
{
    return p->bar[ob & 7U].base + (ob & ~7U);
}

static u64 pba_len(const struct pci_pdev *p)
{
    return 8ULL * ((p->msix_n + 63U) / 64U);
}

/* The function decodes its memory BARs (a register reading all ones: it
 * does not answer). */
static bool decodes(const struct pci_pdev *p)
{
    const struct pci_sriov *s = p->vf != 0U ? &pci_sriovs[p->vf - 1U] : NULL;
    u32 c = s != NULL ? pci_cfg_read(s->pf, s->cap + PCI_SRIOV_CTL, 2) : pci_cfg_read(p->bdf, 0x04, 2);

    /* a VF's Memory Space Enable is its PF's */
    return c != 0xFFFFU && (c & (s != NULL ? PCI_SRIOV_MSE : CMD_MEM)) != 0U;
}

/* The function answers memory: it decodes, in D0, and past a reset or
 * D3hot exit the guest began. The hypervisor touches the table only
 * then: otherwise the access is lost or an Unsupported Request, which
 * may abort at EL2 (arm64). */
static bool answers(const struct pci_vdev *v)
{
    return !v->pm_low && cpu_arch_now() >= v->ready_at && decodes(v->p);
}

static void vec_mask(u64 vec, bool mask)
{
    u32 c = pci_bar_read32(vec + 12U);     /* the reserved bits are kept */

    pci_bar_write32(vec + 12U, (c & ~VEC_MASK) | (mask ? VEC_MASK : 0U));
}

/* The device follows guest vector i (ADR-0044 decision 3): unmasked, it is
 * bound -- the device gets the hypervisor's message the first time --
 * then unmasked; refused, it stays masked. Just masked, the device's
 * vector is masked and the binding kept (no remapping entry churn);
 * masked all along, nothing. */
static void msix_sync(struct pci_vdev *v, u32 i, bool was_on)
{
    const struct pci_pdev *p = v->p;
    const struct pci_vmsix *e = &v->msix[i];
    u64 vec = bar_pa(p, p->msix_tbl) + 16ULL * i, pa = 0;
    u32 pd = 0;
    int rc;

    if ((e->ctl & VEC_MASK) != 0U) {
        if (was_on)
            vec_mask(vec, true);
        return;
    }
    rc = ptdev_msi_set(v->m, v->vbdf, i, e->addr, e->data, &pa, &pd);
    if (rc == 1) {
        pci_bar_write32(vec, (u32)pa);
        pci_bar_write32(vec + 4U, (u32)(pa >> 32));
        pci_bar_write32(vec + 8U, pd);
    }
    vec_mask(vec, rc < 0);
}

/* One dword of the table pages at host-physical `a`: a table entry's
 * shadow, the PBA's device value (read only); anything else in the pages
 * reads all ones, its write is dropped. A write only updates the shadow:
 * msix_mmio syncs the entry once per access. */
static u32 msix_dword(struct pci_vdev *v, u64 a, bool wr, u32 val)
{
    const struct pci_pdev *p = v->p;
    u64 tbl = bar_pa(p, p->msix_tbl), pba = bar_pa(p, p->msix_pba);

    if (a >= tbl && a < tbl + 16ULL * vmsix_n(p)) {
        struct pci_vmsix *e = &v->msix[(a - tbl) / 16U];
        u32 w = (u32)((a - tbl) % 16U) / 4U;

        if (!wr)
            return w == 0U ? (u32)e->addr : w == 1U ? (u32)(e->addr >> 32) :
                   w == 2U ? e->data : e->ctl;
        if (w == 0U)
            e->addr = (e->addr & ~0xFFFFFFFFULL) | (val & ~3U);
        else if (w == 1U)
            e->addr = (e->addr & 0xFFFFFFFFULL) | ((u64)val << 32);
        else if (w == 2U)
            e->data = val;
        else
            e->ctl = val & VEC_MASK;
        return 0;
    }
    if (!wr && a >= pba && a < pba + pba_len(p))
        return pci_bar_read32(a);
    return wr ? 0U : ~0U;
}

/* The MSI-X table and PBA pages on the VM's MMIO bus (ACRN's
 * vmsix_handle_table_mmio_access): 4- or 8-byte aligned accesses, low
 * dword first. A write to a table entry syncs it once, after the whole
 * access and from its state before: an aligned qword stays inside one
 * 16-byte entry, so a per-dword sync would bind a half-written one.
 * Others, and every access while the function does not answer memory
 * (answers: as hardware would drop it), read all ones and write nothing. */
static int msix_mmio(struct mmio_access *acc, void *ctx)
{
    struct pci_vdev *v = ctx;
    u64 d = 0;

    if (!acc->is_write)
        acc->data = acc->size >= 8U ? ~0ULL : (1ULL << (8U * acc->size)) - 1U;
    if ((acc->size != 4U && acc->size != 8U) || (acc->addr & (acc->size - 1U)) != 0U)
        return 0;
    spin_lock(&vdev_lock);
    if (answers(v)) {
        u64 tbl = bar_pa(v->p, v->p->msix_tbl);
        bool ent = acc->is_write && acc->addr >= tbl && acc->addr < tbl + 16ULL * vmsix_n(v->p);
        u32 i = ent ? (u32)((acc->addr - tbl) / 16U) : 0U;
        bool was_on = ent && (v->msix[i].ctl & VEC_MASK) == 0U;

        for (u32 h = 0; h < acc->size / 4U; h++)
            d |= (u64)msix_dword(v, acc->addr + 4U * h, acc->is_write,
                                 (u32)(acc->data >> (32U * h))) << (32U * h);
        if (!acc->is_write)
            acc->data = d;
        if (ent)
            msix_sync(v, i, was_on);
    }
    spin_unlock(&vdev_lock);
    return 0;
}

struct range {
    u64 lo, hi;
};

static struct range pages(u64 off, u64 len)
{
    return (struct range){ off & ~(PAGE - 1U), (off + len + PAGE - 1U) & ~(PAGE - 1U) };
}

/* The pages of BAR b holding the MSI-X table or PBA, as offsets into the
 * BAR: at most two, sorted, disjoint. The PCI specification keeps every
 * other register out of them, so trapping whole pages loses nothing. */
static u32 holes(const struct pci_pdev *p, u32 b, struct range h[2])
{
    u32 n = 0;

    if (p->msix == 0U)
        return 0;
    if ((p->msix_tbl & 7U) == b)
        h[n++] = pages(p->msix_tbl & ~7U, 16ULL * p->msix_n);
    if ((p->msix_pba & 7U) == b)
        h[n++] = pages(p->msix_pba & ~7U, pba_len(p));
    if (n == 2U && h[1].lo < h[0].lo) {
        struct range t = h[0];

        h[0] = h[1];
        h[1] = t;
    }
    if (n == 2U && h[1].lo <= h[0].hi) {
        h[0].hi = h[1].hi > h[0].hi ? h[1].hi : h[0].hi;
        n = 1U;
    }
    return n;
}

/* The memory BARs of `p` into (or out of) m's second stage, GPA = HPA,
 * but for their MSI-X pages: range by range, the first `max` of them,
 * and a MAP stops at the first the second stage refuses. *done counts
 * the ranges handled, so a failed assign undoes only those (another
 * mapping may sit where it stopped). */
static int bar_ops(struct vm *m, const struct pci_pdev *p, bool map, u32 max, u32 *done)
{
    *done = 0;
    for (u32 b = 0; b < 6U; b++) {
        struct range h[3];
        u32 n;
        u64 at = 0, base = p->bar[b].base;

        if (p->bar[b].io || p->bar[b].size == 0U)
            continue;
        n = holes(p, b, h);
        h[n] = (struct range){ p->bar[b].size, p->bar[b].size };
        for (u32 i = 0; i <= n; i++) {
            if (h[i].lo > at) {
                if (*done == max)
                    return 0;
                if (map && vm_arch_mem_region(m, (u32)HC_MEM_OP_MAP, base + at, base + at, h[i].lo - at,
                                              VM_MEM_R | VM_MEM_W | VM_MEM_DEVICE) != 0)
                    return -1;
                if (!map)
                    (void)vm_arch_mem_region(m, (u32)HC_MEM_OP_UNMAP, base + at, 0, h[i].lo - at, 0);
                (*done)++;
            }
            at = h[i].hi;
        }
    }
    return 0;
}

/* The MSI-X pages onto (or off) m's MMIO bus: the first `max` regions; a
 * registration stops at the first the bus refuses, *done as bar_ops. */
static int traps(struct pci_vdev *v, bool on, u32 max, u32 *done)
{
    *done = 0;
    for (u32 b = 0; b < 6U; b++) {
        struct range h[2];
        u32 n = holes(v->p, b, h);

        for (u32 i = 0; i < n; i++) {
            u64 at = v->p->bar[b].base + h[i].lo;

            if (*done == max)
                return 0;
            if (on && mmio_bus_register(v->m, at, h[i].hi - h[i].lo, msix_mmio, v) != 0)
                return -1;
            if (!on)
                (void)mmio_bus_unregister(v->m, at);
            (*done)++;
        }
    }
    return 0;
}

/* Every assigned slot, linked through held_next under vdev_lock: what
 * MEM_REGION may not edit (pci_vdev_bar_hit). */
static struct pci_vdev *held;

static void hold(struct pci_vdev *v, bool on)
{
    struct pci_vdev **at = &held;

    spin_lock(&vdev_lock);
    while (*at != NULL && *at != v)
        at = &(*at)->held_next;
    if (on && *at == NULL) {
        v->held_next = held;
        held = v;
    } else if (!on && *at != NULL) {
        *at = v->held_next;
    }
    spin_unlock(&vdev_lock);
}

bool pci_vdev_bar_hit(const struct vm *m, u64 ipa, u64 len)
{
    bool hit = false;

    spin_lock(&vdev_lock);
    for (const struct pci_vdev *v = held; v != NULL && !hit; v = v->held_next)
        for (u32 b = 0; v->m == m && b < 6U && !hit; b++) {
            u64 base = v->p->bar[b].base, size = v->p->bar[b].size;

            /* wrap-safe: [ipa, ipa + len) and [base, base + size) share a byte */
            hit = !v->p->bar[b].io && len != 0U && size != 0U &&
                  (ipa - base < size || base - ipa < len);
        }
    spin_unlock(&vdev_lock);
    return hit;
}


static void wait_ms(u64 ms)
{
    u64 end = cpu_arch_now() + cpu_arch_timer_freq() / 1000U * ms;

    while (cpu_arch_now() < end)
        cpu_arch_relax();
}

static void log_fn(const struct pci_pdev *p, const char *what)
{
    printk("[hv] PCI %x:%x.%u %s\n", (unsigned)(p->bdf >> 8), (unsigned)((p->bdf >> 3) & 0x1FU),
           (unsigned)(p->bdf & 7U), what);
}

/* Its function reset: *e its PCIe capability where it has FLR, else *a
 * its AF capability where that has FLR; both 0: none. */
static void flr_caps(const struct pci_pdev *p, u32 *e, u32 *a)
{
    u16 b = p->bdf;

    *e = p->pcie != 0U && (pci_cfg_read(b, p->pcie + 4U, 4) & DEVCAP_FLR) != 0U ? p->pcie : 0U;
    *a = *e == 0U ? cap_of(b, CAP_AF) : 0U;
    if (*a != 0U && (pci_cfg_read(b, *a + AF_CAPS, 1) & 3U) != 3U)
        *a = 0;
}

/* pci_pdevs' record of p, NULL for one pci_scan did not make */
static struct pci_pdev *rec_of(const struct pci_pdev *p)
{
    for (u32 i = 0; i < PCI_PDEV_MAX; i++)
        if (&pci_pdevs[i] == p)
            return &pci_pdevs[i];
    return NULL;
}

/* Linux's pcie_flr / pci_af_flr, bus mastering already off: false if
 * the function has not answered again about a second after the 100 ms
 * (Configuration RRS; Command, as a VF's Vendor ID reads all ones), and
 * is left as it is.
 * ponytail: a busy wait with IRQs masked, under the VM's lifecycle lock:
 * about 100 ms a function, at most 0.7 s of pending transactions + 0.1 +
 * 1 s, a VM's functions one after the other. The VMs sharing the pCPU
 * stop that long and it acks no pause meanwhile (the device model waits
 * 2 s for one); vm_restart's 2 ms scrub budget does not bound it; a
 * guest rebooting in a loop gets a reset at most every ten of its
 * durations (reset_fn). The first assign waits as long, a static VM's at
 * boot, before any VM runs. Not put back: a Resizable BAR's size (none on
 * our boards) and Link Control. Defer the wait (FLR issued, the rest at
 * vm_start or the next assign, as scrub_step) once a real-time VM shares
 * a pCPU with the Service VM or a rebooting VM, or a VM has more than
 * about two such functions; restore ReBAR once a board has one. */
static bool flr(const struct pci_pdev *p)
{
    u16 b = p->bdf;
    u32 e, a;
    u64 end;

    flr_caps(p, &e, &a);
    /* ponytail: assignable unreset, as with Linux's vfio (ADR-0043 has the
     * risk): what firmware or its last guest left running reaches the next
     * VM. Add PM D3hot to D0 where No_Soft_Reset is 0, or an opt-in, once
     * such a device goes from one VM to another. */
    if (e == 0U && a == 0U) {
        log_fn(p, "has no function reset: quiesced only");
        return true;
    }
    /* in flight: 0, 100, 300 ms, then reset anyway after 700 (Linux's) */
    for (u32 i = 0; i < 3U && (e != 0U ? (pci_cfg_read(b, e + 0x0AU, 2) & DEVSTA_TRPND) != 0U :
                                         (pci_cfg_read(b, a + AF_STA, 1) & 1U) != 0U); i++)
        wait_ms(100ULL << i);
    if (e != 0U)
        pci_cfg_write(b, e + 8U, 2, pci_cfg_read(b, e + 8U, 2) | DEVCTL_FLR);
    else
        pci_cfg_write(b, a + AF_CTL, 1, AF_FLR);
    wait_ms(100);                       /* no configuration access before (PCIe 6.6.2) */
    end = cpu_arch_now() + cpu_arch_timer_freq();
    while (pci_cfg_read(b, 0x04, 4) == ~0U) {
        if (cpu_arch_now() >= end) {
            log_fn(p, "not answering after its reset");
            return false;
        }
        wait_ms(1);
    }
    if (p->pcie != 0U) {
        pci_cfg_write(b, p->pcie + 8U, 2, p->devctl & ~DEVCTL_FLR);
        if ((pci_cfg_read(b, p->pcie + 2U, 2) & 0xFU) >= 2U)     /* has Device Control 2 */
            pci_cfg_write(b, p->pcie + 0x28U, 2, p->devctl2);
    }
    if (p->vf == 0U) {          /* a VF's BARs are its PF's, the rest read-only */
        restore_bars(p);        /* as vfio's restore, Memory Space off */
        pci_cfg_write(b, 0x0C, 1, p->cache_line);
        pci_cfg_write(b, 0x3C, 1, p->line);
    }
    pci_cfg_write(b, 0x04, 2, CMD_INTX_DIS);
    return true;
}

/* p reset, but not a PF under a VF another VM holds (that would take the
 * VF away), nor, if `limit`, one whose last limited reset ended less than
 * nine of its durations ago: a guest's reboot loop costs the pCPU at most a
 * tenth (wrap-safe; a clock behind the last end resets). Otherwise owed
 * one, by `m`, which goes on with it. A record pci_scan did not make
 * (host tests) keeps nothing and is never limited. */
static void reset_fn(const struct pci_pdev *p, const struct vm *m, bool limit)
{
    struct pci_sriov *s = pci_sriov_of(p->bdf);
    struct pci_pdev *r = rec_of(p);
    u64 t = cpu_arch_now();
    bool done;

    if (limit && r != NULL && t - r->reset_end < 9U * r->reset_cost) {
        r->owed = m;
        return;
    }
    done = (s == NULL || __atomic_load_n(&s->lent, __ATOMIC_RELAXED) == 0U) && flr(p);
    if (done && s != NULL)
        pci_sriov_restore(s);
    if (r != NULL) {
        r->owed = done ? NULL : m;
        r->fw = r->fw && !done;
        if (limit) {        /* an assign's is the Service VM's or the boot's, not the guest's */
            r->reset_end = cpu_arch_now();
            r->reset_cost = r->reset_end - t;
        }
    }
}

/* p is owed a reset that keeps it from `m`: as firmware left it, from any
 * VM; as a VM left it, not from that VM if static, which takes it back as
 * it is (set before that VM lets the IOMMU go).
 * shortcut: so does one it got at run time, not only its configured ones
 * (its own DMA, into its own RAM; another VM is still refused); tell them
 * apart if a static VM must get a run-time function back reset. */
static bool owed_from(const struct pci_pdev *p, const struct vm *m)
{
    return p->fw || (p->owed != NULL && (p->owed != m || m->config->load_order != VM_LOAD_STATIC));
}

int pci_vdev_assign(struct pci_vdev *v, struct vm *m, const struct pci_pdev *p)
{
    u32 mapped = 0, regd = 0, n;
    int rc;

    if (owed_from(p, m))
        reset_fn(p, p->owed, false);    /* it may answer by now, or its VF be back */
    if (owed_from(p, m)) {
        log_fn(p, "not reset: refused");
        return -1;
    }
    if (p->unmasked_left) {
        log_fn(p, "MSI-X vectors left unmasked, no reset: refused");
        return -1;
    }
    /* v is empty (p NULL: dropped or never assigned), so not on held. */
    *v = (struct pci_vdev){ .p = p, .m = m, .vbdf = p->bdf };
    shadow_reset(v);
    rc = bar_ops(m, p, true, ~0U, &mapped);
    if (rc == 0)
        rc = traps(v, true, ~0U, &regd);
    if (rc == 0) {
        hold(v, true);
        return 0;
    }
    /* Only what this call did: a range or region it did not get may be
     * someone else's. */
    (void)bar_ops(m, p, false, mapped, &n);
    (void)traps(v, false, regd, &n);
    *v = (struct pci_vdev){ 0 };
    return -1;
}

void pci_vdev_release(struct pci_vdev *v)
{
    u32 n;

    if (v->p != NULL)
        (void)bar_ops(v->m, v->p, false, ~0U, &n);
    pci_vdev_drop(v);
}

void pci_vdev_drop(struct pci_vdev *v)
{
    u32 n;

    if (v->p != NULL) {
        hold(v, false);
        (void)traps(v, false, ~0U, &n);
    }
    *v = (struct pci_vdev){ 0 };
}

/* The vectors the guest left unmasked, masked even if it left decoding
 * off: one without a reset, or whose reset is skipped, keeps the
 * hypervisor's message for its next holder. Decoding on for it (BARs
 * back, bus mastering off; a lent VF decodes, its PF's MSE held). False
 * if the function does not answer memory: the table is not touched. */
static bool mask_left(struct pci_vdev *v)
{
    const struct pci_pdev *p = v->p;

    if (p->vf == 0U && pci_cfg_read(p->bdf, 0x04, 2) != 0xFFFFU && !decodes(p)) {
        restore_bars(p);
        pci_cfg_write(p->bdf, 0x04, 2, (pci_cfg_read(p->bdf, 0x04, 2) & ~7U) | CMD_MEM | CMD_INTX_DIS);
    }
    if (!answers(v))
        return false;
    for (u32 i = 0; i < vmsix_n(p); i++)
        if ((v->msix[i].ctl & VEC_MASK) == 0U)
            vec_mask(bar_pa(p, p->msix_tbl) + 16ULL * i, true);
    return true;
}

/* ADR-0044's order: the device stops (vectors the guest left unmasked,
 * decoding, bus mastering, MSI / MSI-X) before its bindings go. */
void pci_vdev_quiesce(struct pci_vdev *v)
{
    const struct pci_pdev *p = v->p;
    struct pci_sriov *s = pci_sriov_of(p->bdf);
    u32 pm = cap_of(p->bdf, CAP_PM), e, a;
    bool unmasked = false, left;

    for (u32 i = 0; p->msix != 0U && i < vmsix_n(p); i++)
        unmasked |= (v->msix[i].ctl & VEC_MASK) == 0U;
    /* D0 for the next holder too (its reset may be skipped; a PF whose VF
     * is lent is in D0: pci_vf_lend), then what is left of that (10 ms) or
     * of a reset the guest began: 100 ms at most, the VM is stopped */
    if (v->pm_low && pm != 0U) {
        pci_cfg_write(p->bdf, pm + 4U, 2, pci_cfg_read(p->bdf, pm + 4U, 2) & ~PM_STATE);
        v->pm_low = false;
        settle(v, 10);
    }
    while (cpu_arch_now() < v->ready_at)
        cpu_arch_relax();
    left = unmasked && !mask_left(v);
    pci_cfg_write(p->bdf, 0x04, 2, (pci_cfg_read(p->bdf, 0x04, 2) & ~7U) | 0x400U);
    if (p->msi != 0U)
        pci_cfg_write(p->bdf, p->msi + 2U, 2, pci_cfg_read(p->bdf, p->msi + 2U, 2) & ~MSI_EN);
    if (p->msi != 0U && (p->msi_ctl & 0x100U) != 0U)     /* Mask Bits, as after a reset */
        pci_cfg_write(p->bdf, p->msi + msi_data_off(p) + 4U, 4, 0);
    if (p->msix != 0U)
        pci_cfg_write(p->bdf, p->msix + 2U, 2,
                      (pci_cfg_read(p->bdf, p->msix + 2U, 2) & ~MSIX_EN) | MSIX_FM);
    if (s != NULL) {
        spin_lock(&vdev_lock);
        pci_sriov_ctl(s, v->vbdf, 0);   /* VFs off */
        spin_unlock(&vdev_lock);
    }
    ptdev_msi_release_dev(v->m, v->vbdf);
    reset_fn(p, v->m, true);
    /* Not masked: a reset does it (now, or before the next VM: owed);
     * without one the function goes to no VM again.
     * ponytail: refused until the host reboots; mask it at the next
     * assign instead once a board has such a function. */
    flr_caps(p, &e, &a);
    if (left && e == 0U && a == 0U && rec_of(p) != NULL) {
        rec_of(p)->unmasked_left = true;
        log_fn(p, "MSI-X vectors left unmasked, not answering, no reset: given to no other VM");
    }
    v->ready_at = 0;
    shadow_reset(v);
}
