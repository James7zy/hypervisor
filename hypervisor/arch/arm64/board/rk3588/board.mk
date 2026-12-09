# SPDX-License-Identifier: BSD-3-Clause
# Firefly ROC-RK3588-RT. Its debug UART (UART2) is a Synopsys DW-APB 8250.
board-drivers :=
ifneq ($(filter -DCONFIG_DEBUG_UART=1,$(CONFIG_DEFS)),)
board-drivers += drivers/uart/dw8250.o
endif

# 4x Cortex-A76 + 4x Cortex-A55; MPIDR numbers them in Aff1 (board.h).
board-nr-cpus := 8

# BOARD_EARLY_UART: the UART head.S writes before C runs (asm-visible).
board-cflags := -DCONFIG_NR_CPUS=$(board-nr-cpus) -DBOARD_EARLY_UART=0xfeb50000
