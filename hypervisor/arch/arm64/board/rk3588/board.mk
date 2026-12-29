# SPDX-License-Identifier: BSD-3-Clause
# Firefly ROC-RK3588-RT. Its debug UART (UART2) is a Synopsys DW-APB 8250.
# its configuration access: pcie2x1l2's DesignWare root, no ECAM.
board-drivers := arch/arm64/guest/pci_dwc.o arch/arm64/board/rk3588/pcie_link.o
ifneq ($(filter -DCONFIG_DEBUG_UART=1,$(CONFIG_DEFS)),)
board-drivers += drivers/uart/dw8250.o
endif

# 4x Cortex-A76 + 4x Cortex-A55; MPIDR numbers them in Aff1 (board.h).
board-nr-cpus := 8

# UART2: head.S writes it before C runs (asm-visible), and the static
# Linux VMs' earlycon finds the vuart there.
board-guest-uart := 0xfeb50000
# pcie2x1l2's bus-range, 0x40-0x4F: its msi-map's RIDs 0x4000-0x4FFF.
# Its bus holds the root port and the RTL8125: a table of 8 is plenty.
# Both core types have LSE: no atomic is an exclusive loop, which one core can
# keep another in without bound.
board-cflags := -DCONFIG_NR_CPUS=$(board-nr-cpus) -DBOARD_EARLY_UART=$(board-guest-uart) \
                -DCONFIG_PCI_ROOT_BUS=0x40U -DCONFIG_PCI_LAST_BUS=0x4FU \
                -DCONFIG_PCI_PDEV_MAX=8U -march=armv8-a+lse

# The static Linux VMs' device tree.
board-guest-dts  := guest/arm64/rk3588.dts
