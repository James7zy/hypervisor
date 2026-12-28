/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_TEST_ARCH_PERCPU_H
#define HV_TEST_ARCH_PERCPU_H

/*
 * Host-test shim for <arch/percpu.h>. The data_abort test needs the arm64
 * struct arch_regs (from arm64's <arch/vm.h>) but not the TPIDR_EL2 inline
 * asm, which a host compiler cannot assemble. This directory is placed before
 * the arm64 include path, so only arch/percpu.h resolves here; arch/vm.h
 * still comes from arm64.
 */
/* HOST_PERCPU_TLS=_Thread_local: one per thread, for a test whose threads
 * are pCPUs, and which then defines it: the linker relaxes the address of a
 * weak thread-local to a lea, and the test for NULL reads stale flags. */
#ifdef HOST_PERCPU_TLS
extern HOST_PERCPU_TLS struct percpu *host_this_percpu;

static inline struct percpu *cpu_arch_this_percpu(void)
{
    return host_this_percpu;
}
#else
/* NULL unless the test defines host_this_percpu (weak: tests that never
 * ask for a current vCPU need not). */
extern struct percpu *host_this_percpu __attribute__((weak));

static inline struct percpu *cpu_arch_this_percpu(void)
{
    return (&host_this_percpu != NULL) ? host_this_percpu : NULL;
}
#endif

static inline void cpu_arch_set_this_percpu(struct percpu *pc)
{
    (void)pc;
}

#endif /* HV_TEST_ARCH_PERCPU_H */
