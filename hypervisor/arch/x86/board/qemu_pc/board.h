/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BOARD_X86_QEMU_PC_H
#define BOARD_X86_QEMU_PC_H

/*
 * QEMU pc. The console is real (COM1). The test-guest ("SVM") range is
 * real: GPA 16 MB, at HPA 16 MB (VM0) and 0x40200000 (VM1),
 * clear of the hypervisor image at 1 MB. The Linux VMs: 256 MB
 * at GPA 0, at HPA 1 GB (VM0) and 2 GB (VM1), entry at the kernel's
 * 16 MB load address and RSI = boot_params (arch/x86/guest/x86_boot.h,
 * which also fixes where the images are staged). The rest are
 * placeholders for the BOARD_* macros common/vm/vm_configs.c reads.
 */
#define BOARD_UART_BASE        0x000003F8UL   /* COM1 I/O port */
#define BOARD_PL011_IRQ        4U             /* COM1 IRQ */
#define BOARD_HSM_UPCALL_IRQ   23U            /* vIOAPIC GSI; the DSDT's HSM device */
/* every VM's io_req page in the Service VM, NR_VMS pages from
 * here -- above its RAM, below the vIOAPIC; VM0 runs pci=off. */
#define BOARD_IO_REQ_IPA       0xFE000000UL

#define BOARD_SVM_ENTRY        0x01000000UL
#if defined(CONFIG_SVM_KICK) || defined(CONFIG_SVM_X86_STORM)
/* tests/x86/guest/kick.c and storm.c start their APs: a SIPI names a page below 1 MB */
#define BOARD_SVM_MEM_BASE     0x00000000UL
#define BOARD_SVM_RAM_PA       0x60000000UL
#define BOARD_SVM_MEM_SIZE     0x01200000UL
#else
#define BOARD_SVM_MEM_BASE     0x01000000UL
#define BOARD_SVM_MEM_SIZE     0x00200000UL
#endif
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
/* VM1's staged bzImage (+64 MB) and initramfs (+128 MB, at most
 * X86_BOOT_INITRD_MAX), kept for its reboots past its RAM, inside the
 * 4 GB identity map (head.S) and the gate's 3 GB of low RAM (QEMU pc). */
#define BOARD_LINUX2_BOOT_OFF     0x04000000UL
#define BOARD_LINUX2_BOOT_LEN     0x06000000UL
#define BOARD_LINUX2_BOOT_COPY_PA 0x90000000UL
/* arm64's 2x2-on-2: VM1 shares VM0's pCPU0/1, the post-launched VM2 has
 * 2/3. Under a stock QEMU 9.2 multi-threaded TCG, two Linux VMs on one
 * pCPU lose CPU0's SVM state (an FPU-state restore clears IGNNE in CPU0's
 * hflags2 with a plain read-modify-write, undoing #VMEXIT's NPT clear) and
 * the host triple-faults; only a QEMU with the fix in
 * docs/debug/x86-mttcg-ignne-race.md runs the x86 Linux gates reliably
 * (the gate host's), not a local stock-QEMU fallback. */
#define BOARD_DM_VM_VCPU_PCPU  {2, 3}
/* VM1's and VM2's i6300ESB (dm/vwdt.c): BAR0 in the PCI hole's
 * last page, INTA on X86_BOOT_WDT_GSI (x86_guest_layout_test checks both). */
#define BOARD_VWDT_BASE        0xFEBFF000UL
#define BOARD_VWDT_IRQ         20U

/* q35's PCI INTx wiring, the only machine with an IOMMU here: pin p (0 =
 * INTA) of bus-0 slot s below 25 goes to PIRQ (s + p) % 4 + 4 (QEMU
 * lpc_ich9.c), I/O APIC GSI 16 + PIRQ. The DM's HOST_PCI_INTX_GSI is the
 * same (x86_guest_layout_test). */
#define BOARD_PCI_INTX_GSI(s, p) (20U + ((s) + (p)) % 4U)
/* Passthrough test profile (svm_x86_pt; QEMU q35, edu at slot 4): VM1 gets
 * the edu device, its INTx on the guest's GSI 16, host GSI 20. */
#ifdef CONFIG_X86_PT_TEST
#define BOARD_SVM2_PT          { { 0x20U, 16U, BOARD_PCI_INTX_GSI(4U, 0U) } }
#endif
/* tests/x86/guest/storm.c (svm_x86_storm, the same machine): VM0 has the
 * edu device. */
#ifdef CONFIG_SVM_X86_STORM
#define BOARD_SVM_PT           { { 0x20U, 16U, BOARD_PCI_INTX_GSI(4U, 0U) } }
#endif
/* make test-x86-dm (X86_PF_HOLDER=1, its q35 machine: igb behind root
 * port 0:9.0): VM1 holds the igb PF (2:0.0), seen at 0:9.0, on MSI only.
 * Only that build: where no igb is, VM1's table is refused and it stays
 * down (pci_pt_check). */
#ifdef CONFIG_X86_PF_HOLDER
#define BOARD_LINUX2_PT        .arch.pt = { { 0x200U, 0U, 0U } }
#endif

#endif /* BOARD_X86_QEMU_PC_H */
