/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_PCI_H
#define X86_PCI_H

/*
 * the static VMs' passthrough tables checked against the host's
 * PCI functions (<pci.h>, found through configuration mechanism one,
 * ports 0xCF8/0xCFC, and the extended space through the MCFG's ECAM).
 * Vendor-neutral: AMD-Vi and VT-d both key their tables by this BDF.
 */
#include <pci.h>

struct vm_config;

/* The extended configuration space (0x100 and up) through the MCFG
 * `mcfg` (acpi_find, NULL if none): segment 0's ECAM, if its window ends
 * below 4 GB. 0, or -1 and pci_cfg_read reads that space as all ones.
 * Once, before pci_scan; the line it prints says which. */
int  x86_pci_ecam_init(const u8 *mcfg);

/* 0 if VM `id`'s passthrough table can be honoured against devs[]. BARs
 * are checked as mapped GPA = HPA: not over the VM's RAM, its
 * device windows or the APIC pages. */
int  pci_pt_check(const struct vm_config *cfgs, u32 nvms, u32 id,
                  const struct pci_pdev *devs, u32 ndev);
/* the same checks for `bdf` given to VM `id` at run time, and
 * no static table may name it (PCI_PT_ETAKEN). A post-launched VM
 * is checked against its configured RAM window. */
int  pci_pt_dyn_check(const struct vm_config *cfgs, u32 nvms, u32 id,
                      const struct pci_pdev *devs, u32 ndev, u16 bdf);

#endif
