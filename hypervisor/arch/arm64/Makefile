# SPDX-License-Identifier: BSD-3-Clause
arch-objs := \
    arch/arm64/boot/head.o \
    arch/arm64/boot/vectors.o \
    arch/arm64/cpu/cpu.o \
    arch/arm64/cpu/secondary.o \
    arch/arm64/cpu/psci.o \
    arch/arm64/guest/vm.o \
    arch/arm64/guest/pt_mmio.o \
    arch/arm64/guest/pt_pci.o \
    arch/arm64/board/$(BOARD)/board.o \
    arch/arm64/mmu/el2_mmu.o \
    arch/arm64/mmu/el2_pt.o \
    arch/arm64/mmu/stage2.o \
    arch/arm64/mmu/stage2_build.o \
    arch/arm64/mmu/s2_table.o \
    arch/arm64/guest/fp.o \
    arch/arm64/vmexit/vmexit.o \
    arch/arm64/vmexit/vmexit_asm.o \
    arch/arm64/vmexit/data_abort.o \
    arch/arm64/vmexit/data_abort_mmio.o \
    arch/arm64/vmexit/insn_decode.o \
    arch/arm64/vmexit/exit_reason.o \
    arch/arm64/vmexit/id_filter.o \
    arch/arm64/vmexit/vdebug.o \
    arch/arm64/vmexit/setway.o \
    arch/arm64/vmexit/vpsci.o \
    arch/arm64/vmexit/smc_route.o \
    arch/arm64/vmexit/optee_med.o \
    arch/arm64/vgic/vgic.o \
    arch/arm64/vgic/vgic_sgi.o \
    arch/arm64/vgic/vgic_lr_place.o \
    arch/arm64/vgic/vgic_v3_mmio.o \
    arch/arm64/vgic/vgic_its.o \
    arch/arm64/irq/gic_v3.o \
    arch/arm64/irq/irq_handler.o \
    arch/arm64/irq/irq_handler_asm.o \
    arch/arm64/timer/vtimer.o

# the SMMUv3 driver replaces vm.c's "no IOMMU" hooks.
ifneq ($(filter -DCONFIG_ARM_SMMUV3=1,$(CFLAGS) $(CONFIG_DEFS)),)
arch-objs += arch/arm64/iommu/smmuv3.o arch/arm64/iommu/smmuv3_tbl.o
# and the physical ITS its MSIs go through.
arch-objs += arch/arm64/irq/gic_its.o arch/arm64/irq/gic_its_tbl.o
endif

arch-includes := \
    -Ihypervisor/arch/arm64/board/$(BOARD) \
    -Ihypervisor/arch/arm64/include \
    -Ihypervisor/arch/arm64/mmu \
    -Ihypervisor/arch/arm64/irq \
    -Ihypervisor/arch/arm64/vgic \
    -Ihypervisor/arch/arm64/vmexit \
    -Ihypervisor/arch/arm64/timer

# AArch64-only codegen: no FP/SIMD (no FP state is saved), no unaligned
# accesses (Device memory and MMU-off boot faults on them).
# Atomic state transitions must be inline (LL/SC, or LSE if board.mk has it),
# not libgcc outline helpers.
arch-cflags := -mgeneral-regs-only -mstrict-align -mno-outline-atomics

arch-ldscript := hypervisor/arch/arm64/board/$(BOARD)/linker.lds

include hypervisor/arch/arm64/board/$(BOARD)/board.mk
