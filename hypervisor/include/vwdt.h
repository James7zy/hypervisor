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
#ifdef CONFIG_VWDT_I6300ESB
/* DM-017/AMD: the i6300ESB function's configuration space (offsets below
 * 0x100), for the VM's configuration mechanism (arch/x86 vm_x86.c). `off`
 * is naturally aligned for `size` (1, 2 or 4). */
u32  vwdt_cfg_read(struct vm *m, u32 off, u32 size);
void vwdt_cfg_write(struct vm *m, u32 off, u32 size, u32 val);
#endif
#endif
