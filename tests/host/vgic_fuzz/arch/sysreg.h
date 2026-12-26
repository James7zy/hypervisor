/* SPDX-License-Identifier: BSD-3-Clause */
/* Host shim for vgic_fuzz_test: the real <arch/sysreg.h>, with its
 * register accesses sent to the test's per-pCPU register file instead of
 * mrs/msr, and the barriers vgic.c issues itself dropped (one thread, so
 * nothing to order). Placed first on that test's include path only. */
#include_next <arch/sysreg.h>

#ifndef HV_TEST_VGIC_FUZZ_SYSREG_H
#define HV_TEST_VGIC_FUZZ_SYSREG_H

enum fz_sysreg {
    FZ_SR_ICH_VTR_EL2, FZ_SR_ICC_SRE_EL2, FZ_SR_ICH_HCR_EL2, FZ_SR_ICH_VMCR_EL2,
    FZ_SR_ICH_LR0_EL2, FZ_SR_ICH_LR1_EL2, FZ_SR_ICH_LR2_EL2, FZ_SR_ICH_LR3_EL2,
    FZ_SR_ICH_AP0R0_EL2, FZ_SR_ICH_AP0R1_EL2, FZ_SR_ICH_AP0R2_EL2, FZ_SR_ICH_AP0R3_EL2,
    FZ_SR_ICH_AP1R0_EL2, FZ_SR_ICH_AP1R1_EL2, FZ_SR_ICH_AP1R2_EL2, FZ_SR_ICH_AP1R3_EL2,
    FZ_SR_NR
};

u64  fz_sysreg_read(enum fz_sysreg r);
void fz_sysreg_write(enum fz_sysreg r, u64 v);

#undef SYSREG_READ
#undef SYSREG_WRITE
#define SYSREG_READ(reg)       fz_sysreg_read(FZ_SR_##reg)
#define SYSREG_WRITE(reg, val) fz_sysreg_write(FZ_SR_##reg, (u64)(val))
/* `asm volatile("isb")` and `asm volatile("dsb ish" ::: "memory")` */
#define asm
#define volatile(...) ((void)0)

#endif /* HV_TEST_VGIC_FUZZ_SYSREG_H */
