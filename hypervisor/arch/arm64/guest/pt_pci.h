/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_PT_PCI_H
#define ARM64_PT_PCI_H

struct vm;

/* HV-037/ARM (pt_pci.c). Boot pCPU, before any VM is created: enumerate
 * the board's PCIe bus 0 and place its BARs. Only on a board whose ECAM
 * is there (cpu.c: the CONFIG_ARM_SMMUV3 build). */
void pt_pci_init(void);
/* vm_arch_create: give `m` its configured PCI functions (arch.pt_bdf).
 * -1 if one cannot be honoured; the caller's undo releases the IOMMU and
 * the Stage-2 (the BAR mappings with it). */
int  pt_pci_vm_assign(struct vm *m);
/* vm_arch_devices_init: the trapped ECAM window of each VM given a PCI
 * function. */
void pt_pci_devices_init(void);

#endif
