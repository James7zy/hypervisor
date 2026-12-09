/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_PT_PCI_H
#define ARM64_PT_PCI_H

#include <types.h>

struct vm;

/* HV-037/ARM (pt_pci.c). Boot pCPU, before any VM is created: enumerate
 * the board's PCIe buses (HV-064: numbering the bridges) and place the BARs. Only on a board whose ECAM
 * is there (cpu.c: the CONFIG_ARM_SMMUV3 build). */
void pt_pci_init(void);
/* vm_arch_create: give `m` its configured PCI functions (arch.pt_bdf).
 * -1 if one cannot be honoured; the caller's undo releases the IOMMU and
 * the Stage-2 (the BAR mappings with it). */
int  pt_pci_vm_assign(struct vm *m);
/* vm_arch_devices_init: the trapped ECAM window of each VM given a PCI
 * function. */
void pt_pci_devices_init(void);
/* HV-037/ARM, under the target's vm_lc_lock, the target CREATED (vm.h
 * vm_arch_dev_*): a PCI function by its BDF, VM_DEV_* codes. */
int  pt_pci_dev_assign(struct vm *m, u32 bdf);
int  pt_pci_dev_deassign(struct vm *m, u32 bdf);
/* HV-064/ARM-b: the host BDF of the function `m` sees at `vbdf` (the
 * ITS's DeviceID for the vITS's), or -1 if m holds none there. Under
 * ptdev_lock (vm_arch_msi_bind): the slots only change while m is CREATED,
 * when no MSI of m is bound. */
int  pt_pci_host_bdf(const struct vm *m, u16 vbdf);
/* vm_arch_dev_quiesce: each function of `m` stops decoding and mastering. */
void pt_pci_vm_quiesce(struct vm *m);
/* vm_arch_destroy: a window registered at run time goes. */
void pt_pci_vm_release(struct vm *m);

#endif
