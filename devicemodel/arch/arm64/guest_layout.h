/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0039: the ARM guest's IPA layout for VMs the DM launches, and the
 * device tree the DM builds for them. Every value the hypervisor also
 * defines (board.h, vm_configs[2]) is compared with it by
 * tests/host/stage2_build_test.c; the tree with guest/qemu_virt.dts by
 * tests/host/guest_fdt_compare.py, derived from the Service VM's DTB. */
#ifndef DM_GUEST_LAYOUT_H
#define DM_GUEST_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

#define GUEST_GICD_BASE      0x08000000ULL   /* hypervisor vGIC */
#define GUEST_GICD_SIZE      0x00010000ULL
#define GUEST_GICR_BASE      0x080A0000ULL
#define GUEST_GICR_STRIDE    0x00020000ULL   /* RD + SGI frame per vCPU */
/* HV-021: the hypervisor's vITS (board.h BOARD_GIC_ITS_BASE), QEMU virt's
 * ITS address; MSIs of the PCI bus go through it (msi-map: DeviceID =
 * the requester ID). */
#define GUEST_ITS_BASE       0x08080000ULL
#define GUEST_ITS_SIZE       0x00020000ULL
#define GUEST_UART_BASE      0x09000000ULL   /* hypervisor vuart (PL011) */
#define GUEST_UART_SPI       1U
/* DM-015/ARM: the DM's PL031, where QEMU virt puts its own; no interrupt
 * (no alarm). Past the vuart's page, so Stage-2 forwards it to the DM. */
#define GUEST_RTC_BASE       0x09010000ULL
/* DM-017: the hypervisor's SP805 watchdog, every VM the DM launches (a
 * real-time one too): never forwarded to the DM. Level-high in the tree as
 * the SP805's WDOGINT; delivered as an edge on each rise. */
#define GUEST_WDT_BASE       0x090C0000ULL
#define GUEST_WDT_SPI        10U
#define GUEST_VIRTIO_BASE    0x0B000000ULL   /* DM's slots, trapped and forwarded */
#define GUEST_VIRTIO_STRIDE  0x200ULL
#define GUEST_VIRTIO_SPI     65U             /* slot n -> SPI 65 + n */
/* DM-005: the DM's lines as HSM virq numbers (INTID = SPI + 32), one per
 * slot; above VM0's upcall line 96, below VIRQ_MAX. */
#define GUEST_VIRTIO_GSI     97U
#define GUEST_VIRTIO_SLOTS   32U
_Static_assert(GUEST_VIRTIO_GSI == GUEST_VIRTIO_SPI + 32U, "a line is its slot's SPI as an INTID");
_Static_assert(GUEST_RTC_BASE >= GUEST_UART_BASE + 0x1000ULL &&
               GUEST_RTC_BASE + 0x1000ULL <= GUEST_VIRTIO_BASE, "the RTC between the vuart and virtio");

#define GUEST_RAM_BASE       0x40000000ULL
#define GUEST_RAM_MAX        0x08000000ULL   /* the hypervisor's window */

/* DM-012/ARM: the DM's PCI bus 0 where QEMU virt (highmem-ecam off) puts
 * its own: the 32-bit MMIO window for BARs, then ECAM for bus 0 only (32
 * slots x 8 functions x 4 KB). No I/O window; MSI through the vITS
 * (HV-021). INTx pin p
 * (0 = INTA) of slot s is SPI GUEST_PCI_SPI + (s + p) % GUEST_PCI_SPIS,
 * QEMU's swizzle, as the device tree's interrupt-map says. */
#define GUEST_PCI_MMIO       0x10000000ULL
#define GUEST_PCI_MMIO_END   0x3F000000ULL
#define GUEST_PCI_ECAM       0x3F000000ULL
#define GUEST_PCI_ECAM_SIZE  0x00100000ULL
#define GUEST_PCI_SPI        3U
#define GUEST_PCI_SPIS       4U
/* pt INTx: the host's wiring is the same swizzle from the same SPI (QEMU
 * virt's interrupt-map; the board's BOARD_PCIE_INTX_SPI, which
 * stage2_build_test compares), so a passed-through function's INTx is the
 * same SPI in the guest as on the host. */
_Static_assert(GUEST_PCI_MMIO >= GUEST_VIRTIO_BASE + GUEST_VIRTIO_SLOTS * GUEST_VIRTIO_STRIDE &&
               GUEST_PCI_MMIO_END <= GUEST_PCI_ECAM &&
               GUEST_PCI_ECAM + GUEST_PCI_ECAM_SIZE <= GUEST_RAM_BASE,
               "PCI between the virtio slots and RAM, MMIO below ECAM");
_Static_assert(GUEST_PCI_SPI > GUEST_UART_SPI && GUEST_PCI_SPI + GUEST_PCI_SPIS <= GUEST_VIRTIO_SPI,
               "INTx SPIs between the vuart's and the virtio slots'");
_Static_assert(GUEST_WDT_BASE >= GUEST_RTC_BASE + 0x1000ULL &&
               GUEST_WDT_BASE + 0x1000ULL <= GUEST_VIRTIO_BASE &&
               GUEST_WDT_SPI >= GUEST_PCI_SPI + GUEST_PCI_SPIS && GUEST_WDT_SPI < GUEST_VIRTIO_SPI,
               "the watchdog clear of the RTC, the INTx lines and the virtio slots");

/* booting.rst: a 2 MB-aligned base plus text_offset (0 since Linux 5.8). */
#define GUEST_KERNEL_IPA     GUEST_RAM_BASE
#define GUEST_DTB_IPA        (GUEST_RAM_BASE + 0x02000000ULL)
#define GUEST_DTB_MAX        0x00200000ULL   /* Linux's limit */
#define GUEST_INITRD_IPA     (GUEST_RAM_BASE + 0x04000000ULL)

/* ponytail: two vCPUs, vm_configs[2].vcpu_pcpu; a runtime value once the
 * VM query or the DM's VM config (DM-003) carries it. */
#define GUEST_NR_VCPUS       2U

struct guest_dt {
    uint64_t ram_size;
    unsigned int nr_vcpus;
    const char *bootargs;
    uint64_t initrd_start, initrd_end;   /* both 0: no initrd */
    /* DM-005/ARM: bit i set -- a virtio-mmio device in slot i, at
     * GUEST_VIRTIO_BASE + i * GUEST_VIRTIO_STRIDE on SPI GUEST_VIRTIO_SPI + i
     * (the DM's line table, whose base is GUEST_VIRTIO_GSI). */
    uint64_t virtio_slots;
    /* DM-013: a real-time VM -- no node for the DM's RTC or PCI bus. */
    int rtvm;
    /* HV-037/ARM: a real-time VM given a PCI function (--pt BDF): a PCI
     * bus node all the same, the hypervisor's -- its ECAM trap answers
     * only for that function, its BARs sit GPA = HPA in the MMIO window,
     * where the hypervisor placed them (so the guest only claims them:
     * linux,pci-probe-only); INTx by the same interrupt-map, no MSI. */
    int pt_pci;
    /* DM-014/ARM: the Service VM's own tree (/sys/firmware/fdt); psci,
     * cpus, timer and the GIC come from it, nothing else does. */
    const void *host;
    size_t host_len;
};

/* Write the guest's flattened device tree into buf; its size, or 0 if
 * it does not fit or the host tree is malformed or lacks a node the guest
 * takes (nothing usable is left in buf then). */
size_t guest_fdt_build(void *buf, size_t cap, const struct guest_dt *dt);

#endif
