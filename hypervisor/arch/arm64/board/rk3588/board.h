/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BOARD_RK3588_H
#define BOARD_RK3588_H

/*
 * Firefly ROC-RK3588-RT, 8 GB. Addresses from the board's own device tree
 * (rk3588-firefly-roc-rk3588-rt.dtb) unless noted. The vendor U-Boot runs
 * at EL2 and enters this image with booti (head.S carries the Image header).
 */

/* UART2, the debug console: Synopsys DW-APB 8250, 32-bit registers 4 bytes
 * apart, 1500000 8N1 as U-Boot left it (drivers/uart/dw8250.c). */
#define BOARD_UART_BASE  0xFEB50000UL
#define BOARD_DRAM_BASE  0x00000000UL

/* Rockchip BL31 v1.51 at EL3, with OP-TEE 3.13 behind its SPD. */
#define BOARD_SMC_FIRMWARE 1

/* The device region, the same IPA in every VM (identity windows only):
 * RK3588's peripheral space. Everything below it is DRAM. */
#define BOARD_DEV_BASE   0xF0000000UL
#define BOARD_DEV_SIZE   0x10000000UL

/* MPIDR of pCPU `cpu`: cpu@N has reg = N << 8 (Aff1); Aff0 is 0. */
#define BOARD_PCPU_MPIDR(cpu) ((u64)(cpu) << 8)

/* The test-guest contract (tests/svm/svm.lds), in DRAM no firmware uses. */
#define BOARD_SVM_ENTRY    0x40200000UL
#define BOARD_SVM_MEM_BASE 0x40200000UL
#define BOARD_SVM_MEM_SIZE 0x00200000UL   /* 2 MB */

/* GIC-600: GICD, 8 redistributors of 128 KB, ITS -- one 2 MB block. */
#define BOARD_GIC_DIST_BASE   0xFE600000UL
#define BOARD_GIC_RDIST_BASE  0xFE680000UL
#define BOARD_GIC_ITS_BASE    0xFE640000UL
#define BOARD_VTIMER_IRQ      27U
#define BOARD_VGIC_MAINT_IRQ  25U
#define BOARD_HYP_TIMER_IRQ   26U
#define BOARD_PMU_IRQ         23U            /* PMU overflow PPI */
/* UART2's INTID (DT interrupts = <0 0x14d 4> -> 32 + 333). The name is the
 * vuart's: a guest sees the console at BOARD_UART_BASE as an emulated PL011
 * on this INTID, as on QEMU. */
#define BOARD_PL011_IRQ       365U
#define BOARD_RELEASE_CONSOLE .dev_win = { { BOARD_UART_BASE, 0x1000 } }, \
                              .arch.pt_spi = { BOARD_PL011_IRQ }
/* An SPI no device drives (the DT's highest is 468). */
#define BOARD_HSM_UPCALL_IRQ  480U
/* Another SPI no device drives and nothing claims: the line the
 * passthrough test guests bind, pend and read back (tests/arm64/irqinj). */
#define BOARD_TEST_SPI        476U

/* Guest-only pages: never in a Stage-2, they fault into their emulation.
 * In 0xFB200000-0xFC000000, where the DT describes no device (the USB
 * controllers start at 0xFC000000). */
#define BOARD_IO_REQ_IPA      0xFB300000UL

/* mmu600_pcie, in front of the PCIe controllers (its registers clock
 * from aclk_mmu_pcie, the controllers' master clock's parent, in PD_PCIE:
 * both on before pcie_link.c touches the controller). */
#define BOARD_SMMUV3_BASE      0xFC900000UL

/* What the Service VM may hand a VM at run time: nothing yet. What EL2 keeps:
 * the console UART, the GIC's 2 MB window, the SMMU and the PCIe controller. */
#define BOARD_PT_MMIO_DEVS     { { 0, 0 } }
#define BOARD_HYP_MMIO         { { BOARD_UART_BASE, 0x1000 }, \
                                 { BOARD_GIC_DIST_BASE, 0x200000 }, \
                                 { BOARD_SMMUV3_BASE, 0x200000 }, \
                                 { BOARD_PCIE_CFG, 0x100000 }, \
                                 { BOARD_PCIE_DBI, 0x400000 } }
/* Firmware memory no VM may map: what the vendor U-Boot leaves out of its
 * DRAM banks ("Adding bank: 0x00200000-0x08400000", "0x09400000-0xf0000000"
 * in its log): BL31 below 2 MB, OP-TEE at 0x8400000 (TEEOS 2 MB + TA 12 MB +
 * SHM 2 MB). */
#define BOARD_FW_CARVEOUT      { { 0x00000000UL, 0x00200000UL }, \
                                 { 0x08400000UL, 0x01000000UL } }

/* An SGI in 0-7: with the GIC's Secure state in use (DS = 0), firmware
 * conventionally keeps 8-15 Secure (TF-A's RK3588 port takes 14).
 * gic_rdist_check halts if this one is not ours. */
#define BOARD_KICK_SGI        7U

/* pcie2x1l2: no ECAM (a DesignWare root, pci_dwc.c); its BAR window is
 * the DT ranges' 32-bit memory. The boot brings the link up
 * (pcie_link.c); without CONFIG_ARM_SMMUV3 it only lists the bus, so
 * nothing is assigned. A VM with a passed-through function sees an ECAM
 * where the DM's layout has its own (GUEST_PCI_ECAM, bus 0 only), and the BAR window
 * GPA = HPA (the Service VM's hsm node names it to the DM). */
#define BOARD_PCIE_ECAM        0x00000000UL
#define BOARD_PCIE_ECAM_SIZE   0x00000000UL
#define BOARD_PCIE_MMIO        0xF4200000UL
#define BOARD_PCIE_MMIO_SIZE   0x00E00000UL
#define BOARD_VPCI_ECAM        0x3F000000UL
#define BOARD_VPCI_ECAM_SIZE   0x00100000UL
#define BOARD_PCIE_INTX(s, p)  0U       /* none: no INTx to pass through */
#ifdef CONFIG_ARM_SMMUV3
/* HV_GUEST=linux_smmu: VM1 holds the RTL8125 (41:00.0, behind root port
 * 40:00.0), its DMA through mmu600_pcie, its MSIs through the vITS. */
#define BOARD_LINUX2_PT        .arch.pt_bdf = { 0x4100 }
#endif
/* pcie2x1l2 (pci_dwc.c): its DBI (the root port's header, the iATU at
 * +0x300000; el2_mmu.c maps both) and its config window, in the device region. */
#define BOARD_PCIE_DBI         0xA41000000UL
#define BOARD_PCIE_CFG         0xF4000000UL

/*
 * Linux VMs: the QEMU virt layout, all in DRAM below the device region
 * (guest/arm64/rk3588.dts). U-Boot loads each VM's Image, DTB and initramfs at
 * its RAM PA + 0x80000, + 0x2000000 and + 0x4000000.
 * shortcut: the Image stays at + 0x80000, not 2 MB aligned (Linux warns
 * "Kernel image misaligned"); move it to + 0 with the board boot script
 * at the next board run.
 */
#define BOARD_MEM_SCRATCH_IPA     0x50000000UL
#define BOARD_LINUX_RAM_IPA       0x40000000UL
#define BOARD_LINUX_RAM_PA        0x80000000UL
#define BOARD_LINUX_RAM_SIZE      0x10000000UL
#define BOARD_SERVICE_RAM_SIZE    0x30000000UL
#define BOARD_DM_VM_RAM_SIZE      0x08000000UL
#define BOARD_LINUX_IMAGE_PA      0x80080000UL
#define BOARD_LINUX_DTB_IPA       0x42000000UL
#define BOARD_LINUX_DTB_PA        0x82000000UL
#define BOARD_LINUX2_RAM_PA       0xC0000000UL
#define BOARD_LINUX2_IMAGE_PA     0xC0080000UL
#define BOARD_LINUX2_DTB_PA       0xC2000000UL
#define BOARD_LINUX2_BOOT_OFF     0x00000000UL
#define BOARD_LINUX2_BOOT_LEN     0x05000000UL
#define BOARD_LINUX2_BOOT_COPY_PA 0xD0000000UL
#define BOARD_GIC_ITS_MEM_PA      0xD5000000UL
/* the Stage-2 table pool (mmu/stage2.c), out of the image: the 2 MB
 * block after the ITS tables', in no VM's RAM. */
#define BOARD_S2_POOL_PA          0xD5200000UL
/* the SMMU's tables and queues (iommu/smmuv3.c), the next 2 MB block,
 * non-cacheable at EL2 like the ITS's. */
#define BOARD_SMMU_MEM_PA         0xD5400000UL
#define BOARD_PEER_RAM_IPA        0x100000000UL
#define BOARD_SVM2_RAM_PA         0xC0200000UL

#endif /* BOARD_RK3588_H */
