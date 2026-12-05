/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_PCI_H
#define X86_PCI_H

/*
 * XL-022: the static VMs' passthrough tables checked against the host's
 * PCI functions (<pci.h>, found through configuration mechanism one,
 * ports 0xCF8/0xCFC). Vendor-neutral: AMD-Vi and VT-d both key their
 * tables by this BDF.
 */
#include <pci.h>

struct vm_config;

/* 0 if VM `id`'s passthrough table can be honoured against devs[]. BARs
 * are checked as mapped GPA = HPA (HV-027): not over the VM's RAM, its
 * device windows or the APIC pages. */
int  pci_pt_check(const struct vm_config *cfgs, u32 nvms, u32 id,
                  const struct pci_pdev *devs, u32 ndev);
/* HSM-009: the same checks for `bdf` given to VM `id` at run time, and
 * no static table may name it (PCI_PT_ETAKEN). A post-launched VM (HV-037)
 * is checked against its configured RAM window. */
int  pci_pt_dyn_check(const struct vm_config *cfgs, u32 nvms, u32 id,
                      const struct pci_pdev *devs, u32 ndev, u16 bdf);

#endif
