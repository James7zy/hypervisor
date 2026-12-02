# SPDX-License-Identifier: BSD-3-Clause
# x86 (ADR-0032): arch/x86/common is the vendor-neutral layer (boot, IDT,
# 16550, ACPI, LAPIC, SMP). stub/hooks.c still supplies every hook not implemented yet, so the
# link keeps failing on a hook nobody wrote (ADR-0015). `make test-x86` runs
# the image on QEMU; `make test-x86-stub` builds it as part of `make test`.
arch-objs := \
    arch/x86/common/head.o \
    arch/x86/common/entry.o \
    arch/x86/common/cpu.o \
    arch/x86/common/uart_16550.o \
    arch/x86/common/acpi.o \
    arch/x86/common/lapic.o \
    arch/x86/common/smp.o \
    arch/x86/stub/hooks.o \
    arch/x86/board/$(BOARD)/board.o

arch-includes := \
    -Ihypervisor/arch/x86/board/$(BOARD) \
    -Ihypervisor/arch/x86/include

# Kernel-style codegen: no FP/SSE (same rule as arm64), no red zone (an
# interrupt on the hypervisor stack would clobber it), no PIE (host gcc
# defaults to it; we link with a fixed address).
arch-cflags := -mgeneral-regs-only -mno-red-zone -fno-pie

arch-ldscript := hypervisor/arch/x86/board/$(BOARD)/linker.lds

include hypervisor/arch/x86/board/$(BOARD)/board.mk
