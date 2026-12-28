/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_PCI_H
#define HV_PCI_H

/*
 * The host's PCI functions as the hypervisor found them at boot,
 * and a passed-through function's configuration space as its VM sees it.
 * Arch-neutral: the arch supplies the
 * configuration access (x86: ports 0xCF8/0xCFC; arm64: the ECAM) and the
 * trap that brings a VM's access here.
 */
#include <types.h>

#define PCI_BDF(b, d, f)  ((u16)(((b) << 8) | ((d) << 3) | (f)))

/* The bus the scan starts from (board-cflags): 0, or the root bus a
 * board's controller decodes (RK3588's pcie2x1l2: 0x40, its msi-map's
 * RIDs). The tree below is numbered up from it. */
#ifndef CONFIG_PCI_ROOT_BUS
#define CONFIG_PCI_ROOT_BUS 0U
#endif
/* The last bus the scan numbers (board-cflags): the controller's
 * bus-range end, past which its RIDs leave the msi-map. */
#ifndef CONFIG_PCI_LAST_BUS
#define CONFIG_PCI_LAST_BUS 0xFFU
#endif

/* The fewest RID bits that cover the root bus (8 for bus 0): an SMMU's
 * StreamIDs or an ITS's DeviceIDs narrower than that cannot be used. */
static inline u32 pci_rid_min_bits(void)
{
    u32 bits = 8U;

    while ((((u32)CONFIG_PCI_ROOT_BUS << 8 | 0xFFU) >> bits) != 0U)
        bits++;
    return bits;
}
/* shortcut: a fixed table; devices past it are not recorded (the scan says
 * so once; a VM naming one is refused, ENODEV). Grow it, or allocate, for
 * a board with more. */
#ifdef CONFIG_PCI_PDEV_MAX
#define PCI_PDEV_MAX      CONFIG_PCI_PDEV_MAX   /* a board's own (board.mk) */
#else
#define PCI_PDEV_MAX      32U
#endif

struct pci_bar {
    u64  base;
    u64  size;      /* 0: not implemented */
    bool io;
    bool is64;      /* a 64-bit memory BAR: the next slot is its upper half */
};

struct vm;

struct pci_pdev {
    u16 bdf;
    u16 vendor, device;
    u16 cls;        /* base class << 8 | subclass */
    u8  pin;        /* interrupt pin, 0 = none */
    /* Interrupt Line and Cache Line Size as the scan found them: a guest's
     * writes there are dropped, so a reset puts these back */
    u8  line, cache_line;
    /* a bridge (class 06, never passed through) is recorded too,
     * with its secondary and subordinate bus; 0 for any other function. */
    u8  sec, sub;
    /* its PCIe capability's Device/Port Type: PCI_PORT_*; 0 without one */
    u8  port;
    /* a switch's downstream port whose ACS Source Validation, P2P Request
     * and Completion Redirect and Upstream Forwarding the scan turned on */
    bool acs;
    u8  vf;         /* a VF: 1 + its PF's pci_sriovs index; 0 for any other */
    struct pci_bar bar[6];
    /* ADR-0044: what the scan found of the MSI and MSI-X
     * capabilities; offset 0 = none. An MSI-X table or PBA that does not
     * lie inside an implemented memory BAR is not recorded (msix = 0). */
    u8  msi, msix;
    u16 msi_ctl;    /* MSI Message Control, Enable off: 64-bit (bit 7), per-vector mask (bit 8) */
    u16 msix_n;     /* MSI-X Table Size, entries */
    u32 msix_tbl;   /* Table Offset | BIR, as the capability holds it */
    u32 msix_pba;   /* PBA Offset | BIR */
    /* bit i: an MSI or MSI-X capability at 0x40 + 4i not recorded above;
     * its VM sees a Null Capability (ID 0) there and cannot write it */
    u64 nullcap;
    /* its PCIe capability (0: none) and Device Control (2) as the scan
     * found them: what a reset (pci_vdev_quiesce, pci_vdev_assign) puts back */
    u8  pcie;
    u16 devctl, devctl2;
    /* the VM whose last quiesce left it unreset (pci_vdev_quiesce), NULL
     * if none: pci_vdev_assign gives it to no other VM before a reset */
    const struct vm *owed;
    bool fw;        /* as firmware left it: no VM gets it before a reset */
    u64 reset_end, reset_cost;      /* pci_vdev_quiesce's last, cpu_arch_now() counts */
    /* its last quiesce found it not answering memory with MSI-X vectors
     * its guest left unmasked, and it has no reset: given to no VM again */
    bool unmasked_left;
};

extern struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
extern u32 pci_n_pdevs;

/* A PF's SR-IOV capability, as pci_scan found it; VFs off.
 * pci_place_bars (arm64) or pci_place_vf_bars (x86) puts VF BAR i's array
 * (vf_bar[i].size per VF, `total` VFs) on the PF's bus: base is VF 0's, 0
 * if it did not fit.
 * shortcut: two PFs; a third is logged and keeps no VFs, raise it for a
 * board with more. */
#define PCI_SRIOV_MAX 2U
struct pci_sriov {
    u16 pf;         /* the PF's BDF */
    u16 cap;        /* its SR-IOV extended capability */
    u16 total;      /* TotalVFs */
    struct pci_bar vf_bar[6];
    /* while VFs are on (pci_sriov_ctl): NumVFs, First VF Offset and
     * VF Stride as they were turned on with; VF i is pci_pdevs[vfs + i] */
    bool on;
    u16 num, offset, stride;
    u32 vfs;        /* 0: none recorded yet (index 0 is never a VF) */
    /* bit i: VF i is another VM's (pci_vf_lend), so the PF's VM cannot
     * turn the VFs off. shortcut: VFs past 63 are never lent; widen it for
     * a device with more. */
    u64 lent;
    bool off_due;   /* VF Enable cleared while one was lent: off when none is */
    bool ari;       /* ARI Capable Hierarchy as the scan found it */
};
extern struct pci_sriov pci_sriovs[PCI_SRIOV_MAX];
extern u32 pci_n_sriovs;

#define PCI_SRIOV_CTL     0x08U /* SR-IOV Control */
#define PCI_SRIOV_VFE     0x01U /* VF Enable */
#define PCI_SRIOV_MSE     0x08U /* VF Memory Space Enable */
#define PCI_SRIOV_ARI     0x10U /* ARI Capable Hierarchy */
#define PCI_SRIOV_NUM     0x10U /* NumVFs */
#define PCI_SRIOV_PAGE    0x20U /* System Page Size */
#define PCI_SRIOV_VF_BAR  0x24U

/* `p`'s MSI, MSI-X and PCIe capabilities as the scan records them: a
 * VF's once it is lent (the scan reads none of a VF's before). Turns MSI
 * and MSI-X off: never for a function a VM holds. */
void pci_scan_caps(struct pci_pdev *p);
/* the PF at `bdf`'s record, NULL if it has none. */
struct pci_sriov *pci_sriov_of(u16 bdf);
/* A write of SR-IOV Control `want` by the VM that holds the PF and sees
 * it at `vbdf`: VF Enable and VF Memory Space Enable reach the PF; ARI
 * Capable Hierarchy stays the device's; the rest is dropped. VFs go on
 * only if NumVFs is 1 to TotalVFs, First VF Offset is not 0, VF Stride
 * is not 0 for more than one, every VF BAR array was placed in whole
 * 4 KB pages, every VF's RID stays on the PF's bus as the host and the VM
 * number it and is no other function's, and pci_pdevs has room. They are
 * recorded (pci_pdev.vf) and their BARs written back before VF Enable is
 * set, and `on` is published after it; cleared, `on` goes first. Caller
 * holds the vdev lock. While a VF is lent, VF Enable and VF Memory Space
 * Enable keep what the device has; a VF Enable cleared meanwhile takes
 * effect when the last one comes back. pci_vdev_write keeps the PF's
 * other resets (FLR, D3hot, AF FLR) from the device as long. */
void pci_sriov_ctl(struct pci_sriov *s, u16 vbdf, u32 want);
/* After a reset of the PF, VFs off: what the VM reads of its SR-IOV
 * capability and the reset cleared, back as the scan found or placed it,
 * in the order of Linux's sriov_restore_state -- ARI Capable Hierarchy
 * (First VF Offset and VF Stride follow it), then the VF BARs (the VM's
 * writes never reach them: they stay where placed, as the BARs do). Not
 * written: System Page Size (the reset leaves its default, 4 KB, the
 * only size the VM may write), NumVFs (the next VM's own; 0 after the
 * reset as at a boot), VF Enable and VF Memory Space Enable (off), the
 * rest read-only, HwInit or RW1C. */
void pci_sriov_restore(const struct pci_sriov *s);

/* The arch's configuration access: offsets up to 0xFFF (x86: 0x100 and
 * up through the MCFG's ECAM, all ones read and writes dropped without
 * one), size 1, 2 or 4, naturally aligned (the caller checks). */
u32  pci_cfg_read(u16 bdf, u32 off, u32 size);
void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val);
/* a dword of a memory BAR, at host-physical `pa` (an MSI-X table
 * or PBA). shortcut: through the hypervisor's identity map -- x86's first
 * 4 GB, arm64 EL2's first GB, where pci_place_bars puts every BAR (arm64's
 * window is held below it at build time, pt_pci.c); above 4 GB a read is
 * 0 and a write dropped. Map the page when a device with its MSI-X table
 * in a high BAR is passed through. */
u32  pci_bar_read32(u64 pa);
void pci_bar_write32(u64 pa, u32 val);
/* Walk the root bus and the buses behind its bridges into pci_pdevs. `number`
 * (a board no firmware set up): give an unnumbered bridge its
 * buses; else such a bridge is not walked (x86: firmware numbers them).
 * Leaves bus mastering off and INTx Disable on, but for bridges and
 * pci_pt_hyp's functions, and MSI and MSI-X off in every function it
 * reads, also with a full table. Boot pCPU, before any VM is created. */
void pci_scan(bool number);
/* For a board no firmware set up: give the memory BARs
 * addresses in [base, base + size) (32-bit BARs below 4 GB), largest
 * first, each aligned to its size and to a page, so no two BARs share a
 * page. One that does not fit keeps base 0 (PCI_PT_EUNSET). Bus
 * by bus from the root bus; each bridge gets a 1 MB-aligned memory window around
 * its subtree (below 4 GB), and its Memory Space and Bus Master on.
 * A function's decoding stays off. After pci_scan. */
void pci_place_bars(u64 base, u64 size);
/*
 * A tree the firmware placed (x86: SeaBIOS places no VF BAR): each PF's
 * VF BAR arrays, as pci_place_bars would, above everything already in its
 * bridge's memory window and inside it (below 4 GB), largest first, one
 * line logged each; a VF BAR array the firmware put wholly inside that
 * window is kept, one that does not fit stays 0. None if the scan's table
 * filled (logged): a function left out still decodes. After pci_scan.
 * shortcut: a PF on the root bus has no bridge window to read and gets
 * none (logged); read the host bridge's (ACPI _CRS) when a board puts one
 * there.
 */
void pci_place_vf_bars(void);

/* A BAR's size from the value read back after writing all ones (lo, and hi
 * for a 64-bit memory BAR). 0 if it is not implemented. */
u64  pci_bar_size(u32 lo, u32 hi, bool is64, bool io);

#define PCI_PT_ENODEV  (-1)   /* no such device */
#define PCI_PT_ETAKEN  (-2)   /* assigned twice */
#define PCI_PT_EOVERLAP (-3)  /* a BAR over the VM's RAM or a device window */
#define PCI_PT_ELATE   (-4)   /* a post-launched VM's static table: its RAM is not known yet */
#define PCI_PT_EUNSET  (-5)   /* a memory BAR never placed */
#define PCI_PT_EPAGE   (-6)   /* a memory BAR not whole 4 KB pages */
#define PCI_PT_EHYP    (-7)   /* the hypervisor's own (pci_pt_hyp) */
#define PCI_PT_ETOPO   (-8)   /* behind a bridge other than a forwarding root port */
#define PCI_PT_EVF     (-9)   /* a VF in a static configuration: VFs go only at run time */
/* The hypervisor keeps it: a host or ISA bridge (class 06: on x86 its
 * console UART, timers and interrupt controllers sit behind the ISA
 * bridge) or the IOMMU itself (0806). */
bool pci_pt_hyp(const struct pci_pdev *p);
#define PCI_PORT_ROOT 4U    /* Root Port */
#define PCI_PORT_UP   5U    /* a switch's upstream port */
#define PCI_PORT_DOWN 6U    /* a switch's downstream port */
/* `p` is on the root bus, or below a PCIe Root Port on it through PCIe ports
 * only -- each switch a downstream port under its upstream port -- every
 * one forwarding (Memory Space on). Behind a PCIe-to-PCI bridge its DMA
 * would carry the bridge's alias requester ID: not passed through. */
bool pci_pt_upstream_ok(const struct pci_pdev *p);
/* the BDF a VM sees `p` at: on bus 0, at its own slot if it is on the root
 * bus, else at the slot of the bridge right above it (a root port's, or a
 * switch's downstream port's), its own function: the VM needs no bridge to
 * find it. Its DMA and MSIs keep the host BDF. */
u16  pci_pt_vbdf(const struct pci_pdev *p);
/* Where a VM whose functions are held[0..n) (a NULL .p: a free entry)
 * sees `p`: pci_pt_vbdf, but a VF at function 0 -- Linux looks at no other
 * function of a slot without it -- of that slot or of the next one no
 * held function and no reserved one (bit i: slot i) takes, wrapping at
 * 32; -1 if none is free. A VF has no INTx, so its slot names nothing
 * else. The caller's rules for any other function stay its own. */
struct pci_vdev;
int  pci_pt_vbdf_free(const struct pci_vdev *held, u32 n, const struct pci_pdev *p, u32 reserved);
/* The requester IDs [*lo, *hi] that can reach `p`'s BARs past the IOMMU
 * (iommu_assign_group): `p` alone on the root bus or where every switch
 * downstream port under its Root Port has ACS on (pci_pdev.acs); else the
 * Root Port's whole subtree. shortcut: coarser than per downstream port;
 * split it when a board passes a switch's functions to several VMs. */
void pci_pt_group(const struct pci_pdev *p, u32 *lo, u32 *hi);
/* The root-bus slot and pin (1-4, returned) Interrupt Pin `pin` of `bdf`
 * arrives at, swizzled through each bridge above it; 0 if a bridge on the
 * way was not recorded. */
u32  pci_intx_route(u16 bdf, u32 pin, u32 *slot);
/* One boot-log entry, each line prefixed with `who`: the device, its BARs
 * and the VM it goes to. */
void pci_pt_log(const char *who, const struct pci_pdev *p, u32 vm_id);

/*
 * pci_vdev.c: what the VM a function is passed through to sees of
 * its configuration space, offsets below 0x100, at the function's own BDF.
 * Reads come from the device, except a BAR being sized (the guest wrote
 * all ones: it reads the size mask, as hardware answers) and the
 * expansion ROM BAR (0: no ROM). Writes reach the command register's
 * Memory Space, Bus Master and INTx Disable bits (INTx Disable, on in a
 * function no VM drives, reads 0 until the VM first writes Command after
 * it got or reset the function), and the capabilities (0x40 and up)
 * except the PCIe Device Control bits that reach beyond the function.
 * BARs never move (mapped GPA = HPA when the function is given): turning
 * Memory Space on writes them back, after a reset the guest started. The
 * rest of the header is dropped. `off` is naturally aligned for `size`
 * (1, 2 or 4) within one dword.
 *
 * ADR-0044: the MSI and MSI-X fields are the guest's own (a
 * shadow), never the device's: MSI Message Control (Enable only; Multiple
 * Message Capable and Enable read 0), Address and Data; MSI-X Message
 * Control's Enable and Function Mask (written to the device too; Table
 * Size reads at most PCI_VMSIX_MAX), and the MSI-X table, whose pages
 * (and the PBA's) are not mapped but trapped (pci_vdev_assign). An MSI
 * or MSI-X the scan did not record (pci_pdev.nullcap) reads ID and
 * Message Control 0 and its header takes no write: Enable stays off. The
 * device holds the hypervisor's message, written when a vector is first
 * bound (ptdev_msi_set); a vector the arch refuses stays masked (MSI: off).
 * A binding stands for a message the device holds: MSI's is its own
 * (PCI_MSI_IDX), and a reset the guest starts drops the bindings with
 * the shadow. MSI's Mask and Pending and the PBA read the device.
 */
/* ponytail: 32 MSI-X vectors per function (Linux's NVMe and virtio
 * drivers ask for what Table Size reads); allocate per vector, or raise
 * it, for a bigger device. */
#define PCI_VMSIX_MAX 32U
#define PCI_MSI_IDX   PCI_VMSIX_MAX     /* MSI's binding index, after MSI-X's */

struct pci_vmsix {
    u64 addr;
    u32 data;
    u32 ctl;        /* Vector Control: bit 0 Mask */
};

struct pci_vdev {
    const struct pci_pdev *p;
    struct vm *m;   /* the VM it is passed through to */
    /* the BDF its VM sees it at and names it by (the MSI
     * bindings' and the vITS's DeviceID): its host BDF, unless the arch
     * moves it after pci_vdev_assign (arm64: one behind a root port). */
    u16 vbdf;
    u16 intx;       /* the line its INTx was bound to (pt_pci_dev_intx), 0: none */
    u8  sizing;     /* bit i: BAR i was last written all ones */
    u8  vf_sizing;  /* the same for a PF's VF BAR i */
    u16 msi_ctl;    /* guest's MSI Message Control: bit 0 Enable */
    u16 msi_data;
    u64 msi_addr;
    u16 msix_ctl;   /* guest's MSI-X Message Control: bits 15 Enable, 14 Function Mask */
    /* what the guest's writes did to its memory space: left in D1-D3hot,
     * and the cpu_arch_now() before which a reset or D3hot exit it began
     * may leave it unanswered */
    bool pm_low;
    bool cmd_set;   /* it wrote Command since the last reset (cmd_view) */
    u64 ready_at;
    struct pci_vmsix msix[PCI_VMSIX_MAX];
    struct pci_vdev *held_next;     /* pci_vdev.c's list of assigned slots */
};
u32  pci_vdev_read(const struct pci_vdev *v, u32 off, u32 size);
void pci_vdev_write(struct pci_vdev *v, u32 off, u32 size, u32 val);
/* Give `p` to `m` in slot `v`: its memory BARs into m's second stage,
 * GPA = HPA, but for the pages of its MSI-X table and PBA, which go on
 * m's MMIO bus (trapped, pci_vdev.c's msix_mmio); the shadow starts as after reset.
 * -1 if either refuses, with what this call mapped and registered undone
 * and nothing else; -1 too, before anything, for a function left unreset
 * (pci_pdev.owed) that a reset tried now leaves so, unless `m` is the
 * static VM it was left by, for one no VM had yet that does not answer
 * after its first reset (pci_pdev.fw), and for one left with vectors
 * unmasked that no reset masks (pci_pdev.unmasked_left). The reset
 * busy-waits: about 100 ms, 1.8 s at most. m is not running. */
int  pci_vdev_assign(struct pci_vdev *v, struct vm *m, const struct pci_pdev *p);
/* [ipa, ipa + len) shares a byte with a memory BAR of a function assigned
 * to m, MSI-X pages included: the hypervisor's mapping, which only
 * pci_vdev_release undoes (MEM_REGION refuses it). m's assignments only
 * change under its lifecycle lock, which MEM_REGION holds. */
bool pci_vdev_bar_hit(const struct vm *m, u64 ipa, u64 len);
/*
 * A PF's extended space (offset 0x100 up, where the arch forwards it:
 * arm64's ECAM): only its SR-IOV capability, at its place, reached from a
 * header at 0x100 when it is not there itself, and ending the list. Its
 * VF BARs read what pci_place_bars wrote (a size mask while being sized)
 * and are never written; Function Dependency Link reads the PF's devfn
 * as the VM numbers it; System Page Size takes only 4 KB; NumVFs only
 * while VFs are off; SR-IOV Control goes to pci_sriov_ctl. Everything
 * else in the extended space reads all ones and drops writes.
 *
 * The VFs that PF has on, as its VM numbers them (its BDF plus First VF
 * Offset plus i times VF Stride): pci_vdev_vf finds one, pci_vdev_vf_read
 * reads it -- the PF's Vendor ID and the VF Device ID, BARs and ROM 0, no
 * extended space, the rest the VF's own -- and it takes no write. Linux
 * enumerates them so; they decode nothing and reach no memory in that VM.
 * A VF lent to another VM reads as absent there (ACRN's).
 */
const struct pci_pdev *pci_vdev_vf(const struct pci_vdev *v, u16 vbdf);
u32  pci_vdev_vf_read(const struct pci_pdev *vf, u32 off, u32 size);
/* VF `vf` lent to another VM (`lend`), or back to its PF's VM. Lending
 * takes a VF that is on, decoding (VF Memory Space Enable) and not lent,
 * of a PF in D0, and records its capabilities
 * (pci_scan_caps); -1 otherwise. A lent VF passed through reads its
 * Vendor and Device ID and its BARs from its record (the VF's own read
 * FFFFh and 0), and decodes while its PF's VF Memory Space Enable is set. */
int  pci_vf_lend(const struct pci_pdev *vf, bool lend);
/* Undo pci_vdev_assign; the slot is empty after. */
void pci_vdev_release(struct pci_vdev *v);
/* The same for a slot the last destroy left (its mappings went with the
 * tables): only its trapped pages leave m's bus. An empty slot: nothing. */
void pci_vdev_drop(struct pci_vdev *v);
/* No decoding, bus mastering, INTx, MSI (Mask Bits cleared) or MSI-X
 * (Function Mask on), every MSI binding of the function released (ptdev),
 * the shadow as after reset: vm_reset, vm_destroy, deassign. Then the
 * function is reset, so nothing its last guest set running (a DMA ring)
 * reaches the next one: a Function Level Reset (PCIe, else Advanced
 * Features) once its transactions drain, at least 100 ms and until it
 * answers again; then INTx Disable, the scanned Device Control (2), and,
 * but on a VF, the BARs, Interrupt Line and Cache Line Size, decoding
 * still off (a guest reads its BARs before it turns Memory Space on). A
 * function with neither reset is only quiesced (logged). One that does
 * not answer within about a second, a PF while a VF of it is lent, or one whose
 * last reset here ended less than nine of its durations ago (a guest
 * rebooting in a loop), stays unreset (pci_pdev.owed). A PF gets its
 * scanned ARI Capable Hierarchy back. First the vectors its guest left
 * unmasked are masked: in D0 (one left in D1-D3hot is put there), past a
 * reset or D3hot exit the guest began, decoding on. One that answers no
 * memory then has its table left alone; without a reset it goes to no VM
 * again. Busy-waits: about 100 ms a function, 1.9 s at most. */
void pci_vdev_quiesce(struct pci_vdev *v);

#endif
