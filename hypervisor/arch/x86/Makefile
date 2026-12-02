# SPDX-License-Identifier: BSD-3-Clause
# x86 (ADR-0032): arch/x86/common is the vendor-neutral layer (boot, IDT,
# 16550, ACPI, LAPIC, SMP, port I/O forwarding). stub/hooks.c still supplies every hook not implemented yet, so the
# link keeps failing on a hook nobody wrote (ADR-0015). `make test-x86` runs
# the image on QEMU; `make test-x86-stub` builds it as part of `make test`.
# arch/x86/$(X86) is the virtualization backend (ADR-0032): svm (AMD)
# today; vmx (Intel) is a later port.
X86 ?= svm
ifneq ($(X86),svm)
$(error X86=$(X86) is not implemented (only svm))
endif

arch-objs := \
    arch/x86/common/head.o \
    arch/x86/common/entry.o \
    arch/x86/common/cpu.o \
    arch/x86/common/uart_16550.o \
    arch/x86/common/acpi.o \
    arch/x86/common/lapic.o \
    arch/x86/common/smp.o \
    arch/x86/common/instr_emul.o \
    arch/x86/common/guest_fetch.o \
    arch/x86/common/vlapic.o \
    arch/x86/common/vioapic.o \
    arch/x86/common/pio_fwd.o \
    arch/x86/guest/x86_boot.o \
    arch/x86/$(X86)/svm.o \
    arch/x86/$(X86)/npt.o \
    arch/x86/$(X86)/svm_run.o \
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
