/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BOARD_X86_QEMU_PC_H
#define BOARD_X86_QEMU_PC_H

/*
 * QEMU pc. The console is real (COM1). The test-guest ("SVM") range is
 * real since HV-052: GPA 16 MB, at HPA 16 MB (VM0) and 0x40200000 (VM1),
 * clear of the hypervisor image at 1 MB. The Linux VMs (HV-054): 256 MB
 * at GPA 0, at HPA 1 GB (VM0) and 2 GB (VM1), entry at the kernel's
 * 16 MB load address and RSI = boot_params (arch/x86/guest/x86_boot.h,
 * which also fixes where the images are staged). The rest are
 * placeholders for the BOARD_* macros common/vm/vm_configs.c reads.
 */
#define BOARD_UART_BASE        0x000003F8UL   /* COM1 I/O port */
#define BOARD_PL011_IRQ        4U             /* COM1 IRQ */
#define BOARD_HSM_UPCALL_IRQ   23U            /* vIOAPIC GSI; the DSDT's HSM device */
/* DM-004/AMD: every VM's io_req page in the Service VM, NR_VMS pages from
 * here -- above its RAM, below the vIOAPIC; VM0 runs pci=off. */
#define BOARD_IO_REQ_IPA       0xFE000000UL

#define BOARD_SVM_ENTRY        0x01000000UL
#define BOARD_SVM_MEM_BASE     0x01000000UL
#define BOARD_SVM_MEM_SIZE     0x00200000UL
#define BOARD_SVM2_RAM_PA      0x40200000UL
#define BOARD_VIRTIO_MMIO_BASE 0x0A000000UL   /* placeholder: not mapped on x86 */

#define BOARD_LINUX_RAM_IPA    0x00000000UL
#define BOARD_LINUX_RAM_PA     0x40000000UL
#define BOARD_LINUX_RAM_SIZE   0x10000000UL
#define BOARD_SERVICE_RAM_SIZE 0x10000000UL   /* VM0's RAM (ADR-0038) */
#define BOARD_DM_VM_RAM_SIZE   0x08000000UL   /* VM2's window: the DM's guest_layout.h */
#define BOARD_DM_VM_ENTRY      0x01000000UL   /* VM2's kernel: X86_BOOT_KERNEL_GPA */
#define BOARD_LINUX_IMAGE_PA   0x41000000UL
#define BOARD_LINUX_DTB_IPA    0x00010000UL   /* boot_params */
#define BOARD_LINUX2_RAM_PA    0x80000000UL
#define BOARD_LINUX2_IMAGE_PA  0x81000000UL
/* HV-047: VM1's staged bzImage (+64 MB) and initramfs (+128 MB, at most
 * X86_BOOT_INITRD_MAX), kept for its reboots past its RAM, inside the
 * 4 GB identity map (head.S) and the gate's 3 GB of low RAM (QEMU pc). */
#define BOARD_LINUX2_BOOT_OFF     0x04000000UL
#define BOARD_LINUX2_BOOT_LEN     0x06000000UL
#define BOARD_LINUX2_BOOT_COPY_PA 0x90000000UL
/* shortcut: VM1's Linux on pCPU2/3, not sharing VM0's (arm64's 2x2-on-2),
 * and the post-launched VM2 on pCPU4/5 (arm64: 2/3). Two Linux VMs on one
 * pCPU make QEMU 9.2's multi-threaded TCG lose CPU0's SVM state: any
 * vCPU's FPU-state restore clears IGNNE in CPU0's hflags2 with a plain
 * read-modify-write, undoing CPU0's #VMEXIT clear of NPT, and the host
 * triple-faults (H-260, docs/debug/x86-mttcg-ignne-race.md). Fewer VM
 * switches only make the race rarer. Share again (VM1 {0, 1}, VM2 {2, 3},
 * the gate's topology lines) once the gate's QEMU carries the fix. */
#define BOARD_LINUX2_VCPU_PCPU {2, 3}
#define BOARD_DM_VM_VCPU_PCPU  {4, 5}
/* DM-017/AMD: VM1's and VM2's i6300ESB (dm/vwdt.c): BAR0 in the PCI hole's
 * last page, INTA on X86_BOOT_WDT_GSI (x86_guest_layout_test checks both). */
#define BOARD_VWDT_BASE        0xFEBFF000UL
#define BOARD_VWDT_IRQ         20U

/* q35's PCI INTx wiring, the only machine with an IOMMU here: pin p (0 =
 * INTA) of bus-0 slot s below 25 goes to PIRQ (s + p) % 4 + 4 (QEMU
 * lpc_ich9.c), I/O APIC GSI 16 + PIRQ. The DM's HOST_PCI_INTX_GSI is the
 * same (x86_guest_layout_test). */
#define BOARD_PCI_INTX_GSI(s, p) (20U + ((s) + (p)) % 4U)
/* XL-022 test profile (svm_x86_pt; QEMU q35, edu at slot 4): VM1 gets
 * the edu device, its INTx on the guest's GSI 16, host GSI 20. */
#ifdef CONFIG_X86_PT_TEST
#define BOARD_SVM2_PT          { { 0x20U, 16U, BOARD_PCI_INTX_GSI(4U, 0U) } }
#endif

#endif /* BOARD_X86_QEMU_PC_H */
