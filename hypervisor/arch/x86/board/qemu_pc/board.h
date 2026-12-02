/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BOARD_X86_QEMU_PC_H
#define BOARD_X86_QEMU_PC_H

/*
 * QEMU pc. The console is real (COM1); the VM layout below is still the
 * old stub's placeholders for the BOARD_* macros common/vm/vm_configs.c
 * reads -- no x86 VM runs until HV-054 defines one.
 */
#define BOARD_UART_BASE        0x000003F8UL   /* COM1 I/O port */
#define BOARD_PL011_IRQ        4U             /* COM1 IRQ */
#define BOARD_HSM_UPCALL_IRQ   0U             /* no io_req upcall until AMD-DM */

#define BOARD_SVM_ENTRY        0x00200000UL
#define BOARD_SVM_MEM_BASE     0x00200000UL
#define BOARD_SVM_MEM_SIZE     0x00200000UL
#define BOARD_SVM2_RAM_PA      0x40200000UL

#define BOARD_LINUX_RAM_IPA    0x00000000UL
#define BOARD_LINUX_RAM_PA     0x40000000UL
#define BOARD_LINUX_RAM_SIZE   0x10000000UL
#define BOARD_SERVICE_RAM_SIZE 0x10000000UL   /* ADR-0038 placeholders */
#define BOARD_DM_VM_RAM_SIZE   0x08000000UL
#define BOARD_LINUX_IMAGE_PA   0x40100000UL
#define BOARD_LINUX_DTB_IPA    0x00000000UL
#define BOARD_LINUX2_RAM_PA    0x80000000UL
#define BOARD_LINUX2_IMAGE_PA  0x80100000UL

#endif /* BOARD_X86_QEMU_PC_H */
