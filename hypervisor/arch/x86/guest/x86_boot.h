/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 Linux boot builder: lays out, in a VM's RAM, what the
 * 32-bit boot protocol (Documentation/arch/x86/boot.rst) needs -- the
 * protected-mode kernel at 16 MB, boot_params with e820 and the command
 * line, and HW-reduced ACPI tables (RSDP, XSDT, FADT, MADT, DSDT, and
 * an MCFG for a VM with an ECAM window). The
 * x86 counterpart of the arm64 guest DTB. Pure: it writes through a host
 * pointer to the VM's GPA 0, so the host tests run it on a buffer, and
 * the device model compiles it as it is: include nothing but
 * <types.h> here or in x86_boot.c.
 */
#ifndef HV_X86_BOOT_H
#define HV_X86_BOOT_H

#include <types.h>

#define X86_BOOT_KERNEL_GPA  0x01000000ULL   /* code32_start: the usual pref_address */
#define X86_BOOT_PARAMS_GPA  0x00010000ULL   /* boot_params (RSI) */
#define X86_BOOT_CMDLINE_GPA 0x00020000ULL
#define X86_BOOT_ACPI_GPA    0x000E0000ULL   /* RSDP first: Linux scans here */
#define X86_BOOT_CMDLINE_MAX 2048U
#define X86_BOOT_MAX_CPUS    23U             /* the MADT's 0x100-byte slot */
#define X86_BOOT_GSI_MAX     24U             /* the vIOAPIC's pins */
/* the FADT's SLEEP_CONTROL_REG, SLEEP_STATUS_REG the next port;
 * Linux's power-off writes SLP_EN | SLP_TYP 5 (the DSDT's \_S5) there. */
#define X86_BOOT_SLEEP_PORT  0x0600U
/* PCI INTx. Pin 0-3 (INTA-INTD) of slot s is GSI
 * X86_BOOT_PCI_GSI + (s + pin) % 4, level, active low -- PCI0's _PRT,
 * every slot. Above the ISA lines (COM1 is 4), below the HSM upcall (23). */
#define X86_BOOT_PCI_GSI     16U
#define X86_BOOT_PCI_GSIS    4U
#define X86_BOOT_PCI_SLOTS   32U
/* the hypervisor's i6300ESB (dm/vwdt.c) is slot 30 of a Linux
 * VM's PCI0, its INTA on a GSI of its own: the DM drives 16-19 for its
 * slots, and a line has one injector (virq.h). */
#define X86_BOOT_WDT_SLOT    30U
#define X86_BOOT_WDT_GSI     20U
static inline u32 x86_boot_intx_gsi(u32 slot, u32 pin)
{
    return slot == X86_BOOT_WDT_SLOT ? X86_BOOT_WDT_GSI :
           X86_BOOT_PCI_GSI + (slot + pin) % X86_BOOT_PCI_GSIS;
}
/* The PCI hole a Linux VM's PCI0 claims, past RAM up to the I/O APIC (the
 * DM's GUEST_PCI_MMIO for its VM, and the static VMs'). */
#define X86_BOOT_PCI_MMIO     0xC0000000ULL
#define X86_BOOT_PCI_MMIO_END 0xFEC00000ULL
/* A static Linux VM's ECAM window, bus 0 only (1 MB), just below its PCI
 * window: the MCFG names it and e820 reserves it (Linux uses an MCFG's
 * ECAM only if so), and the hypervisor answers it (vm_x86.c). Linux
 * reaches registers from 0x100 up only through it. */
#define X86_BOOT_ECAM_GPA     (X86_BOOT_PCI_MMIO - X86_BOOT_ECAM_SIZE)
#define X86_BOOT_ECAM_SIZE    0x100000ULL
/* Every Linux VM's line, the static ones' and the DM's default.
 * reboot=acpi: on HW-reduced ACPI with CONFIG_EFI Linux would reboot by
 * EFI (absent), then BIOS (real mode into empty RAM); this way it writes
 * the FADT's RESET_REG, port 0xCF9. */
#define X86_BOOT_CMDLINE_BASE "console=ttyS0 earlyprintk=serial,ttyS0,115200 tsc=reliable"
#define X86_BOOT_LINUX_CMDLINE X86_BOOT_CMDLINE_BASE " pci=off reboot=acpi"
/* the DM's VM has a PCI host bridge behind CF8 / CFC. */
#define X86_BOOT_PCI_CMDLINE   X86_BOOT_CMDLINE_BASE " reboot=acpi"
/* Where QEMU's loader stages the images in a Linux VM's RAM (the run
 * scripts add the VM's ram_pa); the initrd area is zero past the file,
 * which Linux's initramfs unpacker skips. */
#define X86_BOOT_BZIMAGE_GPA 0x04000000ULL   /* 64 MB */
#define X86_BOOT_INITRD_GPA  0x08000000ULL   /* 128 MB */
/* shortcut: a fixed 32 MB window -- a larger initramfs is cut short;
 * pass the real size when the loader can (L3's gate or a device model). */
#define X86_BOOT_INITRD_MAX  0x02000000ULL   /* 32 MB */

struct x86_boot_cfg {
    u64 ram_size;          /* RAM is GPA [0, ram_size) */
    u64 bzimage_gpa;       /* where the loader put the whole bzImage */
    u64 initrd_gpa;        /* initramfs, used in place ... */
    u64 initrd_size;       /* ... this many bytes (zero padding is fine) */
    u32 ncpus;             /* MADT local APICs, IDs 0..ncpus-1 (1..X86_BOOT_MAX_CPUS) */
    u64 tsc_khz;           /* appended as tsc_early_khz= */
    u32 vm_id;             /* appended as hv.vm= (which VM the guest is) */
    u32 upcall_gsi;        /* the DSDT's HSM device and its GSI; 0 = none */
    u64 pci_mmio_base;     /* the DSDT's PCI0 and its memory window ... */
    u64 pci_mmio_size;     /* ... past RAM, below the I/O APIC; 0 = no PCI0 */
    u64 ecam_gpa;          /* PCI0's bus-0 ECAM (X86_BOOT_ECAM_SIZE), between RAM
                            * and the PCI window, 1 MB aligned; 0 = none */
    u32 rtc;               /* the DSDT's CMOS RTC at 0x70 and the FADT's century; 0 = none */
    const char *cmdline;
};

/* 0, or negative with nothing written: -1 not a bzImage this loader can
 * place (protocol below 2.12, loads low, or neither relocatable nor built
 * for X86_BOOT_KERNEL_GPA), -2 does not fit (image, decompression area or
 * initrd past RAM, the decompression area over the initrd, the staged
 * image under the kernel's copy, ncpus or upcall_gsi out of range, a PCI
 * window over RAM or past the I/O APIC, an ECAM window without PCI0, not
 * between RAM and its window or not aligned), -3 command line
 * too long. The caller (svm.c) adds -4: the VM's layout is not this one.
 * Every value read from the image is bounded, so a guest-written image
 * (a destroyed and re-created VM) only spoils its own boot. */
int x86_boot_build(u8 *ram, const struct x86_boot_cfg *c);

#endif
