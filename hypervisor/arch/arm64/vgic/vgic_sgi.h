/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_VGIC_SGI_H
#define HV_VGIC_SGI_H

#include <types.h>

/* Sender pCPU: decode a guest ICC_SGI1R_EL1 write (g1), or an ICC_SGI0R_EL1
 * or ICC_ASGI1R_EL1 one (!g1), mark target vCPU bitmaps, kick. */
void vgic_sgi_trap(u64 sgi1r, bool g1);

struct vcpu;
/* take `v`'s pending SGI (and hand-pended PPI) bits that are also in `enabled`
 * (cleared under its spi_lock) for vgic_flush, and put back the ones it could
 * not place. Disabled bits never leave the set, so a concurrent enable that
 * reads sgi_pending still sees them. */
u32  vgic_sgi_take(struct vcpu *v, u32 enabled);
void vgic_sgi_putback(struct vcpu *v, u32 bits);
/* vgic_flush: listed or taken copies back to the queue, but not those a
 * clear asked of v's list names (lr_clr), looked at under spi_lock: ICPENDR0
 * records the clear before it clears the queue. */
void vgic_sgi_return(struct vcpu *v, u32 bits);

/* drop pending SGI bits the guest cleared via GICR_ICPENDR0. */
void vgic_sgi_clear_pending(struct vcpu *v, u32 mask);

#endif /* HV_VGIC_SGI_H */
