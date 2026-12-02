/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_PCI_H
#define X86_PCI_H

/*
 * XL-022: the host's PCI devices, as the hypervisor found them at boot
 * (configuration mechanism one, ports 0xCF8/0xCFC), and the static VMs'
 * passthrough tables checked against them. Vendor-neutral: AMD-Vi and
 * VT-d both key their tables by this BDF.
 */
#include <types.h>

struct vm_config;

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
    u8  pin;        /* interrupt pin, 0 = none */
    struct pci_bar bar[6];
};

extern struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
extern u32 pci_n_pdevs;

u32  pci_cfg_read(u16 bdf, u32 off, u32 size);
void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val);
/* Walk bus 0 and the buses behind its bridges into pci_pdevs. Boot pCPU,
 * before any VM is created. */
void pci_scan(void);

/* A BAR's size from the value read back after writing all ones (lo, and hi
 * for a 64-bit memory BAR). 0 if it is not implemented. */
u64  pci_bar_size(u32 lo, u32 hi, bool is64, bool io);

#define PCI_PT_ENODEV  (-1)   /* no such device */
#define PCI_PT_ETAKEN  (-2)   /* assigned twice */
#define PCI_PT_EOVERLAP (-3)  /* a BAR over the VM's RAM or a device window */
#define PCI_PT_ELATE   (-4)   /* a post-launched VM: its RAM is not known yet */
#define PCI_PT_EUNSET  (-5)   /* a memory BAR the firmware never placed */
#define PCI_PT_EPAGE   (-6)   /* a memory BAR not whole 4 KB pages */
/* 0 if VM `id`'s passthrough table can be honoured against devs[]. BARs
 * are checked as mapped GPA = HPA (HV-027): not over the VM's RAM, its
 * device windows or the APIC pages. */
int  pci_pt_check(const struct vm_config *cfgs, u32 nvms, u32 id,
                  const struct pci_pdev *devs, u32 ndev);
/* One boot-log entry: the device, its BARs and the VM it goes to. */
void pci_pt_log(const struct pci_pdev *p, u32 vm_id);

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
