/* SPDX-License-Identifier: BSD-3-Clause */
/* gic_v3_test's stand-ins for the board's GIC frames, the CPU interface
 * registers and the barriers; included ahead of gic_v3.c. */
#include <board.h>
#include <arch/sysreg.h>

/* aligned: else the compiler announces their registers as byte ranges */
extern unsigned char fake_gicd[] __attribute__((aligned(65536)));
extern unsigned char fake_gicr[] __attribute__((aligned(65536)));
#undef BOARD_GIC_DIST_BASE
#undef BOARD_GIC_RDIST_BASE
#define BOARD_GIC_DIST_BASE  ((unsigned long)fake_gicd)
#define BOARD_GIC_RDIST_BASE ((unsigned long)fake_gicr)

#undef SYSREG_READ
#undef SYSREG_WRITE
#define SYSREG_READ(reg)       0ULL
#define SYSREG_WRITE(reg, val) ((void)(val))
/* `asm volatile("isb")`; a `volatile u32 *` has no parenthesis after it */
#define asm
#define volatile(...) ((void)0)
