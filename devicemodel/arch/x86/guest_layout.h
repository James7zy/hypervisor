/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-004/AMD: the x86 guest's GPA layout for VMs the DM launches, the
 * counterpart of arch/arm64/guest_layout.h. The low fixed places follow
 * ADR-0042 (hypervisor/arch/x86/guest/x86_boot.h); every value the
 * hypervisor also defines is compared with it by
 * tests/host/x86_guest_layout_test.c, which also runs x86_boot_build on
 * this layout to check the e820 it writes. */
#ifndef DM_GUEST_LAYOUT_H
#define DM_GUEST_LAYOUT_H

#define GUEST_RAM_BASE       0x00000000ULL
#define GUEST_RAM_MAX        0x08000000ULL   /* the hypervisor's window (vm_configs[2]) */
#define GUEST_LOW_RAM_END    0x0009FC00ULL   /* e820: RAM below, the BIOS hole above */
#define GUEST_HIGH_RAM       0x00100000ULL   /* e820: RAM again from 1 MB */
#define GUEST_BOOT_PARAMS    0x00010000ULL   /* RSI at entry */
#define GUEST_CMDLINE        0x00020000ULL
#define GUEST_ACPI           0x000E0000ULL   /* RSDP first, in the hole */
#define GUEST_KERNEL         0x01000000ULL   /* 16 MB: the bzImage's pref_address */
/* Where the DM stages the images before x86_boot_build places them. */
#define GUEST_BZIMAGE        0x04000000ULL   /* 64 MB, above the kernel's working area */
#define GUEST_BZIMAGE_MAX    0x02000000ULL
#define GUEST_INITRD         0x06000000ULL   /* 96 MB, up to the end of RAM */
#define GUEST_INITRD_MAX     (GUEST_RAM_MAX - GUEST_INITRD)
/* virtio-pci BARs (DM-006/AMD), up to the hypervisor's vIOAPIC; e820
 * leaves it out, as it does everything past RAM. */
#define GUEST_PCI_MMIO       0xC0000000ULL
#define GUEST_PCI_MMIO_END   0xFEC00000ULL
/* PCI0's _PRT (DM-005/AMD): pin p of slot s is GSI base + (s + p) % count. */
#define GUEST_PCI_GSI        16U
#define GUEST_PCI_GSIS       4U
/* DM-017/AMD: slot 30 is the hypervisor's i6300ESB, INTA on its own GSI;
 * the hypervisor answers its configuration space and BAR (at the hole's
 * last page) before anything reaches us.
 * ponytail: our devices take slots from 1 up and never get near 30; the
 * BARs from GUEST_PCI_MMIO up never near the last page. Refuse the slot and
 * end the BAR range below the page when a VM can have that many devices. */
#define GUEST_WDT_SLOT       30U
#define GUEST_WDT_GSI        20U
/* pt INTx: the host's own wiring, which the DM cannot read (the Service VM
 * runs pci=off, its DSDT is the hypervisor's): q35 routes INTA of slot s
 * below 25 to PIRQ E-H, the I/O APIC's GSI 20 + s % 4 (QEMU lpc_ich9.c).
 * The board's BOARD_PCI_INTX_GSI, which x86_guest_layout_test compares. */
#define HOST_PCI_INTX_GSI    20U
#define HOST_PCI_INTX_SLOTS  25U

/* ponytail: two vCPUs, vm_configs[2].vcpu_pcpu; a runtime value once the
 * VM query or the DM's VM config carries it. */
#define GUEST_NR_VCPUS       2U

#endif
