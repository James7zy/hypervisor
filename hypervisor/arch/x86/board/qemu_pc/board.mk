# SPDX-License-Identifier: BSD-3-Clause
# QEMU pc. The console driver (16550, port I/O) is arch/x86/common's.
board-drivers :=

# Six since XL-020: the post-launched VM2 gets pCPU4/5 of its own (board.h).
# Every x86 run passes -smp 6: vm_run powers on all of them and reports any
# missing pCPU as a failure. Back to 4 (and -smp 4) with board.h's shortcut.
board-nr-cpus := 6

# Same contract as every board (see arm64 qemu_virt/board.mk).
board-cflags := -DCONFIG_NR_CPUS=$(board-nr-cpus)
