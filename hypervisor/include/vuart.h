/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_DM_VUART_H
#define HV_DM_VUART_H
#include <types.h>

struct vm;

/* Register the shared console UART window on the MMIO bus (call once). */
void vuart_bus_init(void);
/* Hypervisor RX path: push one received char into this VM's vuart and raise its
 * virtual RX interrupt if unmasked. With the ring full the byte is dropped
 * and counted (DM-011 / H-249): a VM that does not read its input must not
 * stop the console, or Ctrl-T could never be read again. */
void vuart_rx(struct vm *m, u8 ch);
/* Bytes dropped that way since boot. */
u64 vuart_rx_dropped(const struct vm *m);
/* DM-011: VM m becomes the console's focus (the shell leaves the front):
 * the part line it printed meanwhile goes out, then its bytes go straight
 * through. Call after the "[hv] console:" line or the shell's last line. */
void vuart_take_focus(struct vm *m);
/* Empty the input ring, the interrupt state and the part output line: the
 * VM was created, reset or destroyed (under its lifecycle lock). */
void vuart_reset(struct vm *m);
#endif
