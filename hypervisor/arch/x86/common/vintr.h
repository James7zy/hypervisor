/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef X86_VINTR_H
#define X86_VINTR_H

/* vintr.c's interfaces to the rest of arch/x86/common (vmexit.c, vm_x86.c);
 * the backend's are in vendor.h. */
#include <types.h>
#include <mmio.h>
#include <vm.h>

/* After a vLAPIC register write: send its IPI, or broadcast a level EOI. */
void x86_apic_result(struct vcpu *v, int rc);
/* Arm v's hv_timer at its vLAPIC deadline, or take it off. */
void x86_lapic_timer_sync(struct vcpu *v);
/* v's own xAPIC page (VLAPIC_GPA): register access, and an IPI it sends. */
void x86_apic_access(struct vcpu *v, struct mmio_access *a);
/* The VM's I/O APIC page, on its MMIO bus (ctx: the VM). */
int x86_ioapic_mmio(struct mmio_access *a, void *ctx);

#endif
