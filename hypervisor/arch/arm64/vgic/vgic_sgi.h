/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VGIC_SGI_H
#define HV_VGIC_SGI_H

#include <types.h>

/* Sender pCPU: decode a guest ICC_SGI1R_EL1 write, mark target vCPU bitmaps, kick. */
void vgic_sgi_trap(u64 sgi1r);

struct vcpu;
/* Drain `v`'s pending SGI bitmap into its LRs; `v` is this pCPU's cur_vcpu. */
void vgic_sgi_drain_vcpu(struct vcpu *v);

/* HV-018a: drop pending SGI bits the guest cleared via GICR_ICPENDR0. */
void vgic_sgi_clear_pending(struct vcpu *v, u16 mask);

#endif /* HV_VGIC_SGI_H */
