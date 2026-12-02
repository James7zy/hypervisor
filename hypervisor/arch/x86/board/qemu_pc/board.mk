# SPDX-License-Identifier: BSD-3-Clause
# QEMU pc. The console driver (16550, port I/O) is arch/x86/common's.
board-drivers :=

board-nr-cpus := 4

# Same contract as every board (see arm64 qemu_virt/board.mk).
board-cflags := -DCONFIG_NR_CPUS=$(board-nr-cpus)
