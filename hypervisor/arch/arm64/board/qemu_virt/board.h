/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BOARD_QEMU_VIRT_H
#define BOARD_QEMU_VIRT_H

/* PL011 base on QEMU virt machine. See qemu/hw/arm/virt.c. */
#define BOARD_UART_BASE  0x09000000UL
#define BOARD_DRAM_BASE  0x40000000UL

/* The device region, the same IPA in every VM (identity windows only) and
 * EL2's device map: QEMU virt's first GB. */
#define BOARD_DEV_BASE   0x00000000UL
#define BOARD_DEV_SIZE   0x40000000UL

/* MPIDR of pCPU `cpu`: QEMU numbers its cores in Aff0. */
#define BOARD_PCPU_MPIDR(cpu) ((u64)(cpu))

/* an smc from EL2 reaches firmware, so a guest's TEE call can be
 * forwarded. There is no EL3 here: with virtualization=on QEMU's own PSCI
 * model is the smc conduit (EL2 already uses it for CPU_ON / SYSTEM_OFF)
 * and answers every other ID NOT_SUPPORTED (target/arm/tcg/psci.c). Every
 * board states this; vmexit.c reads it unguarded. */
#define BOARD_SMC_FIRMWARE 1

/* M1: SVM interface contract — stable ABI between hypervisor and external SVM binary */
#define BOARD_SVM_ENTRY    0x40200000UL
#define BOARD_SVM_MEM_BASE 0x40200000UL
#define BOARD_SVM_MEM_SIZE 0x00200000UL   /* 2 MB */

/* M2.5: physical GICv3 + virtual timer. See qemu/hw/arm/virt.c. */
#define BOARD_GIC_DIST_BASE   0x08000000UL   /* GICD                  */
#define BOARD_GIC_RDIST_BASE  0x080A0000UL   /* GICR CPU0 RD_base     */
#define BOARD_GIC_ITS_BASE    0x08080000UL   /* ITS: the vITS frame */
#define BOARD_VTIMER_IRQ      27U            /* EL1 virtual timer PPI */
#define BOARD_VGIC_MAINT_IRQ  25U            /* GIC virtual-interface maintenance PPI */
#define BOARD_HYP_TIMER_IRQ   26U            /* EL2 physical timer (CNTHP) PPI */
#define BOARD_PMU_IRQ         23U            /* PMU overflow PPI */
#define BOARD_PL011_IRQ       33U            /* PL011 UART SPI (DTS interrupts=<0 1 4> → 32+1) */
/* Release build: the Service VM's own UART -- its page a Stage-2 device
 * window, its SPI passed through (vm_config field initializers). */
#define BOARD_RELEASE_CONSOLE .dev_win = { { BOARD_UART_BASE, 0x1000 } }, \
                              .arch.pt_spi = { BOARD_PL011_IRQ }
/* the io_req upcall the Service VM's HSM listens on (DTS
 * hsm node, interrupts=<0 64 1> → 32+64). An SPI no QEMU virt device
 * drives (UART 33, PCIe 35-38, GPIO 39, virtio-mmio 48-79). */
#define BOARD_HSM_UPCALL_IRQ  96U
/* An SPI no QEMU virt device drives and nothing claims: the line the
 * passthrough test guests bind, pend and read back (tests/arm64/irqinj). */
#define BOARD_TEST_SPI        100U
#define BOARD_SVM2_WAKE_PT    .arch.pt_spi = { BOARD_TEST_SPI }     /* svm_kick's VM1 */
/* the emulated SP805 watchdog of VM1 and VM2 (DTS watchdog node,
 * interrupts=<0 10 4> -> 32+10, level). A page no QEMU virt device uses,
 * between its secure GPIO (0x090b0000) and the io_req pages; an SPI no
 * QEMU virt device drives (UART1 40, ACPI GED 41, virtio-mmio from 48). */
#define BOARD_VWDT_BASE       0x090c0000UL
#define BOARD_VWDT_IRQ        42U

/* one 4 KB io_req page per VM, exposed to the Service VM only, at
 * BASE + id * 4 KB. Lives inside the unmapped PL011 2 MB hole and outside the
 * 4 KB vuart window; the rest of the hole stays unmapped. */
#define BOARD_IO_REQ_IPA      0x09100000UL
/* the SMMUv3 of `-M virt,iommu=smmuv3`, in front of the PCIe
 * root complex (StreamID = requester id). Only that machine has it: a build
 * with CONFIG_ARM_SMMUV3 needs it (an absent SMMU's registers abort). */
#define BOARD_SMMUV3_BASE      0x09050000UL
/* The PCIe ECAM below 4 GB (QEMU uses it with highmem-ecam=off; 16 buses)
 * and the 32-bit BAR window (virt.c VIRT_PCIE_ECAM, VIRT_PCIE_MMIO). No
 * firmware sets up the bus: the hypervisor places the BARs.
 * Only that machine has the low ECAM: the CONFIG_ARM_SMMUV3 build, the one
 * that scans it, needs it (an absent ECAM aborts, like an absent SMMU). */
#define BOARD_PCIE_ECAM        0x3f000000UL
#define BOARD_PCIE_ECAM_SIZE   0x01000000UL
#define BOARD_PCIE_MMIO        0x10000000UL
#define BOARD_PCIE_MMIO_SIZE   0x2eff0000UL
/* the ECAM a VM with a passed-through function sees (pt_pci.c traps it):
 * the host's, GPA = HPA. pt_pci_root_test moves it to tell the two apart. */
#ifndef BOARD_VPCI_ECAM
#define BOARD_VPCI_ECAM        BOARD_PCIE_ECAM
#define BOARD_VPCI_ECAM_SIZE   BOARD_PCIE_ECAM_SIZE
#endif
/* Its INTx: pin p (0 = INTA) of slot s is INTID BOARD_PCIE_INTX_SPI +
 * (s + p) % 4, level (virt.c create_pcie_irq_map); the DM's guest_pt_intx
 * binds the same (stage2_build_test). */
#define BOARD_PCIE_INTX_SPI    35U
/* The line Interrupt Pin `p` (1 = INTA) of bus-0 slot `s` raises. */
#define BOARD_PCIE_INTX(s, p)  (BOARD_PCIE_INTX_SPI + ((s) + (p) - 1U) % 4U)
#ifdef CONFIG_ARM_SMMUV3
/* make test-linux (LINUX_QEMU_ARGS): VM1 holds the igb PF behind root
 * port 00:05.0 (02:00.0); the DM lends its VFs to VM2. */
#define BOARD_LINUX2_PT        .arch.pt_bdf = { 0x200 }
/* and the Service VM the qemu-xhci behind root port 00:0d.0 (08:00.0). */
#define BOARD_SERVICE_PT       .arch.pt_bdf = { 0x800 }
#endif
#ifdef CONFIG_SVM_SMMU
/* SMMU test profile: VM1 is given the edu device at
 * 00:02.0 -- its configuration space through the trapped ECAM, its BAR
 * GPA = HPA, its DMA through the SMMU. VM0 gets a second edu at 00:03.0
 * raw -- its ECAM page and BAR window as device windows -- but no
 * StreamID: a DMA master no VM was given, which the SMMU must abort. */
#ifdef CONFIG_SVM_SMMU_BRIDGE
/* VM1's edu behind a root port (01:00.0); VM0's edu, the only
 * 1 MB BAR on bus 0, is placed first. */
#define BOARD_SVM2_SMMU_PT     .arch.pt_bdf = { 0x100 }
#define BOARD_SVM_SMMU_VM0_BAR BOARD_PCIE_MMIO
#elif defined(CONFIG_SVM_PTRESET)
/* VM1's static function is instead the link partner of the igb it is
 * given at run time (tests/svm/cases/ptreset.c). */
#define BOARD_SVM2_SMMU_PT     .arch.pt_bdf = { 0x28 }
#define BOARD_SVM_SMMU_VM0_BAR (BOARD_PCIE_MMIO + 0x100000)
#else
#define BOARD_SVM2_SMMU_PT     .arch.pt_bdf = { 0x10 }
#define BOARD_SVM_SMMU_VM0_BAR (BOARD_PCIE_MMIO + 0x100000)
#endif
#define BOARD_SVM_SMMU_UNASSIGNED \
    .dev_win = { { BOARD_PCIE_ECAM + (0x18UL << 12), 0x1000 }, \
                 { BOARD_SVM_SMMU_VM0_BAR, 0x100000 } }
#endif

/* VM1's device-model addresses (arch.fwd_win): the HSM's io_req probe
 * (HV_HSM_IO_TEST_IPA, 4 bytes, guest/hsm/hsm_uapi.h -- a guest header
 * the hypervisor does not include) and the two virtio-mmio slots of
 * guest/arm64/qemu_virt.dts (devicemodel/arch/arm64/guest_layout.h);
 * stage2_build_test checks both. */
#define BOARD_VM1_FWD_WIN \
    .arch.fwd_win = { { 0x09010000UL, 4U }, { 0x0b000000UL, 0x400U } }

/* QEMU virt's 32 virtio-mmio transports (0x200 each, 4 pages). The
 * survivor profile authorizes one page per VM. */
#define BOARD_VIRTIO_MMIO_BASE 0x0a000000UL
/* QEMU virt's PL061 GPIO (no DMA), a dev_win initializer for
 * VM1 of the svm_xvm2 profile. It shares the PL011 2 MB block with the
 * vuart page and the io_req pages, clear of both. */
#define BOARD_PL061            { 0x09030000UL, 0x1000 }
#define BOARD_SVM2_PT_MMIO     BOARD_PL061
/* the platform devices the Service VM may give a VM at run
 * time (HC_DEV_ASSIGN names one by its base): no DMA, clear of the GIC
 * window, the vuart page and the io_req pages (as dev_config_valid asks
 * of a dev_win). And what the hypervisor keeps, refused with EPERM: the
 * console UART, the GIC's 2 MB window (GICD, GICR, ITS), the SMMUv3. */
#define BOARD_PT_MMIO_DEVS     { BOARD_PL061 }
#define BOARD_HYP_MMIO         { { BOARD_UART_BASE, 0x1000 }, \
                                 { BOARD_GIC_DIST_BASE, 0x200000 }, \
                                 { BOARD_SMMUV3_BASE, 0x20000 } }
/* Physical memory the firmware keeps (TF-A BL31, a TEE: the host DT's
 * /reserved-memory no-map regions), never in a VM's Stage-2
 * (mmu/fw_carveout.h). QEMU virt runs no EL3 firmware: none. The
 * carveout test profile pretends VM1's RAM and the secure UART page
 * (virt.c VIRT_SECURE_UART, the secure world's) are firmware's. */
#ifdef CONFIG_SVM_CARVEOUT
#define BOARD_FW_CARVEOUT      { { BOARD_SVM2_RAM_PA, BOARD_SVM_MEM_SIZE }, \
                                 { 0x09040000UL, 0x1000 } }
#else
#define BOARD_FW_CARVEOUT      { { 0, 0 } }
#endif

/* scratch IPA the Linux gate maps into VM1 to prove dynamic
 * Stage-2 maintenance. Outside the device region (0x00000000-0x3FFFFFFF)
 * and the RAM window (0x40000000+). */
#define BOARD_MEM_SCRATCH_IPA 0x50000000UL

/* Cross-core "kick" SGI that forces a target pCPU into EL2 to drain the
 * shared SGI-pending bitmap. One in 0-7: under TF-A (QEMU secure=on, as on
 * real boards) 8-15 are Secure and a kick there is lost -- gic_rdist_check
 * halts on it. Guests never see it: their SGIs are virtual. */
#define BOARD_KICK_SGI        7U

/*
 * M3.0: Linux UP guest. Guest RAM is a dedicated PA region that does NOT
 * overlap the hv image (which loads at PA 0x40080000). Stage-2 maps the
 * guest RAM IPA window to this PA. PL011 (0x09000000) is identity-mapped
 * Device-nGnRE by the existing stage-2 device block — no new mapping.
 *
 * QEMU `-device loader,addr=` takes PHYSICAL addresses; the .dts /memory
 * node and the boot-protocol register state use the IPA values.
 *
 * M5: PL011 (0x09000000) is NO LONGER identity-mapped passthrough — EL2 owns
 * the physical UART exclusively and punches this IPA out of Stage-2 so guest
 * accesses trap to the emulated vuart (hypervisor/dm/vuart.c). See ADR-0014.
 */
#define BOARD_LINUX_RAM_IPA   0x40000000UL  /* guest sees RAM base here     */
#define BOARD_LINUX_RAM_PA    0x80000000UL  /* backing physical RAM        */
#define BOARD_LINUX_RAM_SIZE  0x10000000UL  /* 256 MB                       */
/* ADR-0038: the Service VM (VM0) is 768 MB -- PA 0x80000000-0xB0000000,
 * clear of VM1 at 0xC0000000 -- so its device model can give post-launched
 * VMs their RAM; a post-launched VM's RAM window is 128 MB. */
#define BOARD_SERVICE_RAM_SIZE 0x30000000UL
#define BOARD_DM_VM_RAM_SIZE   0x08000000UL
/* the Image at RAM_PA + 0: 2 MB aligned, text_offset 0 (booting.rst) */
#define BOARD_LINUX_IMAGE_PA  0x80000000UL
#define BOARD_LINUX_DTB_IPA   0x42000000UL  /* guest sees DTB here          */
#define BOARD_LINUX_DTB_PA    0x82000000UL  /* RAM_PA + 0x02000000          */

/*
 * M5 slice 3: VM1's backing PA. Same unified guest address map as VM0 (guest
 * IPA BOARD_LINUX_RAM_IPA / BOARD_LINUX_DTB_IPA are shared by both VMs — one
 * guest DTB compiled once, loaded twice); only the *_PA (Stage-2 output / QEMU
 * loader) addresses differ, in a separate physical RAM region.
 */
#define BOARD_LINUX2_RAM_PA    0xC0000000UL  /* VM1 backing                 */
#define BOARD_LINUX2_IMAGE_PA  0xC0000000UL  /* RAM_PA + 0, as VM0's       */
#define BOARD_LINUX2_DTB_PA    0xC2000000UL  /* RAM_PA + 0x02000000          */
/* VM1's boot image -- Image, DTB, initramfs at +0x4000000
 * (scripts/run-qemu.sh) -- kept for its reboots in memory no VM maps, past
 * VM1's RAM and identity-mapped by EL2 (el2_mmu.c: 2 MB aligned).
 * shortcut: an initramfs over 16 MB is cut at the window's end; widen
 * BOARD_LINUX2_BOOT_LEN when it grows. */
#define BOARD_LINUX2_BOOT_OFF     0x00000000UL
#define BOARD_LINUX2_BOOT_LEN     0x05000000UL
#define BOARD_LINUX2_BOOT_COPY_PA 0xD0000000UL
/* the physical ITS's tables (irq/gic_its.c), hypervisor memory
 * no VM maps, after the boot copy: one 2 MB block EL2 identity-maps. */
#define BOARD_GIC_ITS_MEM_PA      0xD5000000UL
/* the Stage-2 table pool (mmu/stage2.c), hypervisor memory no VM
 * maps, out of the EL2 image: one 2 MB block EL2 identity-maps, the last
 * below VM0's RAM (0x80000000), above the SVM test guest's (0x40200000). */
#define BOARD_S2_POOL_PA          0x7FE00000UL
/* the SMMU's tables and queues (iommu/smmuv3.c), hypervisor memory no VM
 * maps: the 2 MB block below the Stage-2 pool's, non-cacheable at EL2. */
#define BOARD_SMMU_MEM_PA         0x7FC00000UL
/* ADR-0036: where VM0 (Service VM) sees VM1's RAM. Above VM0's own
 * RAM and the 1 GB device region, inside the 39-bit IPA space. The Service
 * VM's device tree (guest/arm64/qemu_virt.dts, hsm node) repeats it. */
#define BOARD_PEER_RAM_IPA     0x100000000UL

/* M5 slice 3: dual-SVM scenario, VM1's bare-metal test binary. Guest IPA
 * stays BOARD_SVM_MEM_BASE (identical to VM0's — unified address map); only
 * the backing PA differs. Stage-2 maps exactly BOARD_SVM_MEM_SIZE bytes. */
#define BOARD_SVM2_RAM_PA      0xC0200000UL


#endif /* BOARD_QEMU_VIRT_H */
