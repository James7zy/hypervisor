/* SPDX-License-Identifier: BSD-3-Clause */
/* Force-included before the driver sources of smmuv3_order_test: a barrier
 * of smmuv3.c becomes a call of the model. The headers come first, their
 * own asm and `volatile` untouched. */
#include <types.h>
#include <printk.h>
#include <iommu.h>
#include <vm.h>
#include <vm_config.h>
#include <cpu.h>
#include <percpu.h>
#include <pgpool.h>
#include <hv_timer.h>
#include <board.h>

void order_barrier(const char *text);
/* `__asm__ volatile("dsb st" ...)`; a `volatile u32 *` has no parenthesis after it */
#define __asm__
#define volatile(...) order_barrier(#__VA_ARGS__)
