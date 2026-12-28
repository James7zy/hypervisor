/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Shared runtime for the bare-metal SVM test guests (tests/svm/cases/<case>.c).
 *
 * Every case is linked with svm_lib.c + svm_vectors.S + svm.lds into its own
 * build/svm/svm-<case>.bin, loaded at IPA 0x40200000. One binary per case,
 * because HC_GUEST_DONE ends the QEMU run and the dual-VM scenario needs two
 * distinguishable images.
 *
 * A case provides _start (placed in .text.start so it sits at the load
 * address) and, if it takes interrupts, svm_irq_handler().
 */
#ifndef SVM_LIB_H
#define SVM_LIB_H

#include <hypercall.h>

/* ADR-0034: <hypercall.h> holds bare call numbers; an arm64 guest
 * puts one on the wire as an SMCCC vendor HVC, 0x86000000 | number. */
#define SVM_HC(nr) (0x86000000UL | (unsigned long)(nr))
#define PSCI_VERSION  0x84000000UL

#define SVM_ENTRY __attribute__((section(".text.start")))

/* Write to the PL011 at 0x09000000 (trapped to the hypervisor's vuart). */
void svm_puts(const char *s);

/* Issue HVC #0 with x0/x1; returns the x0 the hypervisor hands back. */
unsigned long svm_hvc(unsigned long x0, unsigned long x1);

/* Same, with all four argument registers (PSCI calls use x1..x3). */
unsigned long svm_hvc4(unsigned long x0, unsigned long x1,
                       unsigned long x2, unsigned long x3);

/* SMC #0 with x0/x1, for the smc conduit; returns the x0 back. */
unsigned long svm_smc(unsigned long x0, unsigned long x1);

/* HC_GUEST_DONE with x1 = result; the hypervisor ends the test here. */
void svm_done(unsigned long result) __attribute__((noreturn));

/* Point VBAR_EL1 at svm_vectors and enable the EL1 ICC_* interface with
 * Group-1 IRQs, this vCPU's SGIs and its vtimer PPI 27 (_timer_off: PPI 27
 * stays disabled, as it resets). PSTATE.I stays masked; the case unmasks
 * when ready. */
void svm_gic_el1_init(void);
void svm_gic_el1_init_timer_off(void);
/* Hand a shared pCPU to the vCPU queued on it (svm_lib.c). */
void svm_yield(void);

/* sort the n CNTVCT-tick samples in place and print one line
 * "PERF <name> n=<n> min=<t> median=<t> p99=<t> freq=<CNTFRQ>" for
 * tests/checks/check_perf_output.sh. */
void svm_perf_report(const char *name, unsigned long *s, unsigned long n);

/* Called from svm_vectors.S on a virtual IRQ. Weak default parks. */
void svm_irq_handler(void);

#endif /* SVM_LIB_H */
