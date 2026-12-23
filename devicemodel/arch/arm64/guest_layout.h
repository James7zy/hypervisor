/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0039: the ARM guest's IPA layout for VMs the DM launches, and the
 * device tree the DM builds for them. The hypervisor's devices (vGIC,
 * vuart, watchdog, vITS) are the board's: the DM reads them from the
 * Service VM's tree (fdt.c) and refuses one that lands in this layout.
 * Every value here the hypervisor also defines (vm_configs[2], board.h)
 * is compared with it by tests/host/stage2_build_test.c; the tree with
 * guest/arm64/qemu_virt.dts by tests/host/guest_fdt_compare.py. */
#ifndef DM_GUEST_LAYOUT_H
#define DM_GUEST_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

#define GUEST_GICR_STRIDE    0x00020000ULL   /* RD + SGI frame per vCPU */
/* the hypervisor's vITS frames; MSIs of the PCI bus go through it
 * (msi-map: DeviceID = the requester ID). */
#define GUEST_ITS_SIZE       0x00020000ULL
/* the DM's PL031, where QEMU virt puts its own; no interrupt
 * (no alarm). Stage-2 forwards it to the DM. */
#define GUEST_RTC_BASE       0x09010000ULL
#define GUEST_VIRTIO_BASE    0x0B000000ULL   /* DM's slots, trapped and forwarded */
#define GUEST_VIRTIO_STRIDE  0x200ULL
#define GUEST_VIRTIO_SPI     65U             /* slot n -> SPI 65 + n */
#define GUEST_PMU_PPI        7U              /* PMU overflow: PPI 7, INTID 23 (the hypervisor's BOARD_PMU_IRQ) */
/* the DM's lines as HSM virq numbers (INTID = SPI + 32), one per
 * slot; above VM0's upcall line 96, below VIRQ_MAX. */
#define GUEST_VIRTIO_GSI     97U
#define GUEST_VIRTIO_SLOTS   32U
_Static_assert(GUEST_VIRTIO_GSI == GUEST_VIRTIO_SPI + 32U, "a line is its slot's SPI as an INTID");
_Static_assert(GUEST_RTC_BASE + 0x1000ULL <= GUEST_VIRTIO_BASE, "the RTC below virtio");

#define GUEST_RAM_BASE       0x40000000ULL
#define GUEST_RAM_MAX        0x08000000ULL   /* the hypervisor's window */

/* the DM's PCI bus 0 where QEMU virt (highmem-ecam off) puts
 * its own: the 32-bit MMIO window for BARs, then ECAM for bus 0 only (32
 * slots x 8 functions x 4 KB). No I/O window; MSI through the vITS.
 * INTx pin p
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
_Static_assert(GUEST_PCI_SPI + GUEST_PCI_SPIS <= GUEST_VIRTIO_SPI, "INTx SPIs below the virtio slots'");

/* booting.rst: a 2 MB-aligned base plus text_offset (0 since Linux 5.8). */
#define GUEST_KERNEL_IPA     GUEST_RAM_BASE
#define GUEST_DTB_IPA        (GUEST_RAM_BASE + 0x02000000ULL)
#define GUEST_DTB_MAX        0x00200000ULL   /* Linux's limit */
#define GUEST_INITRD_IPA     (GUEST_RAM_BASE + 0x04000000ULL)

/* ponytail: two vCPUs, vm_configs[2].vcpu_pcpu; a runtime value once the
 * VM query or the DM's VM config carries it. */
#define GUEST_NR_VCPUS       2U

struct guest_dt {
    uint64_t ram_size;
    unsigned int nr_vcpus;
    const char *bootargs;
    uint64_t initrd_start, initrd_end;   /* both 0: no initrd */
    /* bit i set -- a virtio-mmio device in slot i, at
     * GUEST_VIRTIO_BASE + i * GUEST_VIRTIO_STRIDE on SPI GUEST_VIRTIO_SPI + i
     * (the DM's line table, whose base is GUEST_VIRTIO_GSI). */
    uint64_t virtio_slots;
    /* a real-time VM -- no node for the DM's RTC or PCI bus. */
    int rtvm;
    /* the PMU passed through (--pmu): a PMU node with its overflow
     * interrupt, which the hypervisor links to the physical one. */
    int pmu;
    /* an OP-TEE client (--tee): the firmware/optee node, smc the
     * conduit the hypervisor's mediator answers. */
    int tee;
    /* a real-time VM given a PCI function (--pt BDF): a PCI
     * bus node all the same, the hypervisor's -- its ECAM trap answers
     * only for that function, its BARs sit GPA = HPA in the MMIO window,
     * where the hypervisor placed them (so the guest only claims them:
     * linux,pci-probe-only); INTx by the same interrupt-map, no MSI. */
    int pt_pci;
    /* the Service VM's own tree (/sys/firmware/fdt); psci,
     * cpus, timer and the GIC come from it, nothing else does. */
    const void *host;
    size_t host_len;
};

/* Write the guest's flattened device tree into buf; its size, or 0 if
 * it does not fit or the host tree is malformed or lacks a node the guest
 * takes (nothing usable is left in buf then). */
size_t guest_fdt_build(void *buf, size_t cap, const struct guest_dt *dt);

#endif
