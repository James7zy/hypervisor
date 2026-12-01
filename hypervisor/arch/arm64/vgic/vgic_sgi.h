/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VGIC_SGI_H
#define HV_VGIC_SGI_H

#include <types.h>

/* Sender pCPU: decode a guest ICC_SGI1R_EL1 write, mark target vCPU bitmaps, kick. */
void vgic_sgi_trap(u64 sgi1r);

struct vcpu;
/* HV-042/ARM: take `v`'s pending SGI bits that are also in `enabled`
 * (cleared under sgi_lock) for vgic_flush, and put back the ones it could
 * not place. Disabled bits never leave the set, so a concurrent enable that
 * reads sgi_pending still sees them. */
u16  vgic_sgi_take(struct vcpu *v, u16 enabled);
void vgic_sgi_putback(struct vcpu *v, u16 bits);

/* HV-018a: drop pending SGI bits the guest cleared via GICR_ICPENDR0. */
void vgic_sgi_clear_pending(struct vcpu *v, u16 mask);

#endif /* HV_VGIC_SGI_H */
