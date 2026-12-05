# SPDX-License-Identifier: BSD-3-Clause
# x86 (ADR-0032): arch/x86/common is the vendor-neutral layer (boot, IDT,
# 16550, ACPI, LAPIC, SMP, the exits' emulation, the vLAPIC / vIOAPIC
# plumbing, I/O forwarding). Every hook is implemented (HV-019/AMD emptied
# stub/hooks.c), so a new hook nobody wrote for x86 fails the link (ADR-0015). `make test-x86` runs
# the image on QEMU; `make test-x86-stub` builds it as part of `make test`.
# arch/x86/$(X86) is the virtualization backend (ADR-0032): svm (AMD) or
# vmx (Intel, HV-058). A backend provides the first half of common/vendor.h
# and the vcpu_arch_* / vm_arch_* hooks; the seam table is in
# docs/reference/x86/architecture-x86.md.
X86 ?= svm
ifeq ($(X86),svm)
virt-objs := svm.o npt.o svm_run.o amdvi_tbl.o amd_iommu.o
else ifeq ($(X86),vmx)
# svm/npt.c is the walker the NPT and the EPT share (HV-046/Intel); ept.c
# is the EPT's leaf format; vtd.c the VT-d backend, its tables npt.c's too.
virt-objs := vmx.o vmx_run.o vmx_regs.o vmx_irq.o ept.o ../svm/npt.o vtd_tbl.o vtd.o
else
$(error X86=$(X86) is not a backend (svm or vmx))
endif

arch-objs := \
    arch/x86/common/head.o \
    arch/x86/common/entry.o \
    arch/x86/common/cpu.o \
    arch/x86/common/mmu.o \
    arch/x86/common/x86_pt.o \
    arch/x86/common/uart_16550.o \
    arch/x86/common/acpi.o \
    arch/x86/common/lapic.o \
    arch/x86/common/smp.o \
    arch/x86/common/instr_emul.o \
    arch/x86/common/guest_fetch.o \
    arch/x86/common/vlapic.o \
    arch/x86/common/vioapic.o \
    arch/x86/common/io_fwd.o \
    arch/x86/common/vmexit.o \
    arch/x86/common/vintr.o \
    arch/x86/common/vm_x86.o \
    arch/x86/common/pci.o \
    arch/x86/common/ioapic.o \
    arch/x86/guest/x86_boot.o \
    $(addprefix arch/x86/$(X86)/,$(virt-objs)) \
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
