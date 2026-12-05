/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_PCI_H
#define HV_PCI_H

/*
 * The host's PCI functions as the hypervisor found them at boot (XL-022),
 * and a passed-through function's configuration space as its VM sees it
 * (HV-027). Arch-neutral since HV-037/ARM: the arch supplies the
 * configuration access (x86: ports 0xCF8/0xCFC; arm64: the ECAM) and the
 * trap that brings a VM's access here.
 */
#include <types.h>

#define PCI_BDF(b, d, f)  ((u16)(((b) << 8) | ((d) << 3) | (f)))
/* shortcut: a fixed table; devices past it are not recorded (the scan says
 * so once; a VM naming one is refused, ENODEV). Grow it, or allocate, for
 * a board with more. */
#define PCI_PDEV_MAX      32U

struct pci_bar {
    u64  base;
    u64  size;      /* 0: not implemented */
    bool io;
    bool is64;      /* a 64-bit memory BAR: the next slot is its upper half */
};

struct pci_pdev {
    u16 bdf;
    u16 vendor, device;
    u16 cls;        /* base class << 8 | subclass */
    u8  pin;        /* interrupt pin, 0 = none */
    struct pci_bar bar[6];
};

extern struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
extern u32 pci_n_pdevs;

/* The arch's configuration access: offsets below 0x100, size 1, 2 or 4,
 * naturally aligned (the caller checks). */
u32  pci_cfg_read(u16 bdf, u32 off, u32 size);
void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val);
/* Walk bus 0 and the buses behind its bridges into pci_pdevs. Boot pCPU,
 * before any VM is created. */
void pci_scan(void);
/* HV-037/ARM, for a board no firmware set up: give bus 0's memory BARs
 * addresses in [base, base + size) (32-bit BARs below 4 GB), largest
 * first, each aligned to its size and to a page, so no two BARs share a
 * page. One that does not fit keeps base 0 (PCI_PT_EUNSET). Decoding stays
 * off. After pci_scan. */
void pci_place_bars(u64 base, u64 size);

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
/* The hypervisor keeps it: a host or ISA bridge (class 06: on x86 its
 * console UART, timers and interrupt controllers sit behind the ISA
 * bridge) or the IOMMU itself (0806). */
bool pci_pt_hyp(const struct pci_pdev *p);
/* One boot-log entry, each line prefixed with `who`: the device, its BARs
 * and the VM it goes to. */
void pci_pt_log(const char *who, const struct pci_pdev *p, u32 vm_id);

/*
 * HV-027 (pci_vdev.c): what the VM a function is passed through to sees of
 * its configuration space, offsets below 0x100, at the function's own BDF.
 * Reads come from the device, except a BAR being sized (the guest wrote
 * all ones: it reads the size mask, as hardware answers) and the
 * expansion ROM BAR (0: no ROM). Writes reach the command register's
 * Memory Space, Bus Master and INTx Disable bits, and the capabilities
 * (0x40 and up) except the PCIe Device Control bits that reach beyond
 * the function (an MSI the guest enables is aborted by the IOMMU,
 * ADR-0043). BARs never move (mapped GPA = HPA when the VM is created):
 * turning Memory Space on writes them back, after a reset the guest
 * started. The rest of the header is dropped. `off` is naturally aligned for
 * `size` (1, 2 or 4) within one dword.
 */
struct pci_vdev {
    const struct pci_pdev *p;
    u8 sizing;      /* bit i: BAR i was last written all ones */
};
u32  pci_vdev_read(const struct pci_vdev *v, u32 off, u32 size);
void pci_vdev_write(struct pci_vdev *v, u32 off, u32 size, u32 val);

#endif
