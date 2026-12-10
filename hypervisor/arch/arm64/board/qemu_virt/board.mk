# SPDX-License-Identifier: BSD-3-Clause
# Device drivers this board's hardware needs (paths relative to hypervisor/).
# the release build has no UART driver, so a stray uart_* call
# fails to link instead of touching the Service VM's UART.
# its configuration access: the generic ECAM.
board-drivers := arch/arm64/guest/pci_ecam.o
ifneq ($(filter -DCONFIG_DEBUG_UART=1,$(CONFIG_DEFS)),)
board-drivers += drivers/uart/pl011.o
endif

# Physical core count: the single source for both the build (NR_CPUS) and
# QEMU's -smp (the Makefile exports it to scripts/run-qemu.sh as HV_NR_CPUS).
board-nr-cpus := 4

# Board facts the generic code needs as compile-time constants (C and asm);
# BOARD_EARLY_UART is the UART head.S writes before C runs.
# CONFIG_, not BOARD_: generic code reads it, and BOARD_* is arch-private
# (ADR-0015). It is not a .config option.
board-cflags := -DCONFIG_NR_CPUS=$(board-nr-cpus) -DBOARD_EARLY_UART=0x09000000
