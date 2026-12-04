/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_DM_VWDT_H
#define HV_DM_VWDT_H
#include <types.h>

struct vm;

/* DM-017: put every VM's watchdog (vwdt_base != 0) on its MMIO bus and
 * claim its line (once, at boot). */
void vwdt_init(void);
/* Back to its reset state, counter stopped: the VM was created, reset or
 * destroyed (under its lifecycle lock). */
void vwdt_reset(struct vm *m);
#endif
