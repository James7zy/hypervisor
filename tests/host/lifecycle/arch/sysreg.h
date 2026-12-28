/* SPDX-License-Identifier: BSD-3-Clause */
/* Host shim for lifecycle_model_test: the real <arch/sysreg.h>, with every
 * register access sent by name to the test's per-pCPU register file, and the
 * inline asm of the sources that include it (barriers, TLB and cache
 * maintenance) dropped: one thread, and no TLB is modelled. */
#include_next <arch/sysreg.h>

#ifndef HV_TEST_LIFECYCLE_SYSREG_H
#define HV_TEST_LIFECYCLE_SYSREG_H

u64  life_sr_read(const char *name, u32 *slot);
void life_sr_write(const char *name, u32 *slot, u64 v);

#undef SYSREG_READ
#undef SYSREG_WRITE
#define SYSREG_READ(reg) __extension__ ({ static u32 slot_; life_sr_read(#reg, &slot_); })
#define SYSREG_WRITE(reg, val) do { \
        static u32 slot_; \
        life_sr_write(#reg, &slot_, (u64)(val)); \
    } while (0)
/* `asm volatile("isb")`, `__asm__ volatile("..." ::: "memory")` */
#define asm
#define __asm__
#define volatile(...) ((void)0)

#endif /* HV_TEST_LIFECYCLE_SYSREG_H */
