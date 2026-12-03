/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "bench_ctxsw" (XL-016): vCPU switch time on a shared pCPU, by
 * ping-pong. On svm_ctxsw both vCPUs of VM0 sit on pCPU0; each stamps
 * CNTVCT and executes WFI, which traps and yields (the other vCPU is
 * queued); the other vCPU returns from its own WFI and takes now - stamp:
 * one switch, trap to resume. Same VM, so CNTVCT is one clock for both;
 * the switch path is the cross-VM one too (vm.c rewrites VTTBR either way).
 * A time-slice preemption between stamp and WFI gives one outlier.
 *
 * Run: make bench   (NOT in `make test`: timing is no pass/fail on TCG)
 */
#include "../svm_lib.h"

#define PSCI_CPU_ON_64 0xC4000003UL
#define WARM 100UL
#define N    2000UL

static unsigned long samples[N];
static volatile unsigned long stamp, k;

static unsigned long now(void)
{
    unsigned long c;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

/* Both vCPUs run this; they never run at once, so k needs no atomics. */
static void pingpong(void)
{
    while (k < WARM + N) {
        stamp = now();
        __asm__ volatile("wfi" ::: "memory");    /* yield to the peer */
        unsigned long d = now() - stamp;         /* the peer's stamp */

        if (k >= WARM && k < WARM + N)
            samples[k - WARM] = d;
        k++;
    }
}

static volatile unsigned char vcpu1_stack[0x1000] __attribute__((aligned(16), used));

static void vcpu1_main(void) __attribute__((used));
static void vcpu1_main(void)
{
    pingpong();
    for (;;)
        __asm__ volatile("wfi");   /* vCPU0 reports */
}

__asm__(
    ".global bench_secondary_entry\n"
    "bench_secondary_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =vcpu1_stack + 0x1000\n"
    "   mov sp, x0\n"
    "   b vcpu1_main\n"
);
extern char bench_secondary_entry[];

void SVM_ENTRY _start(void)
{
    if (svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)bench_secondary_entry, 0UL) != 0UL) {
        svm_puts("PERF: CPU_ON failed\n");
        svm_done(1);
    }
    pingpong();
    svm_perf_report("ctxsw", samples, N);
    svm_done(0);
}
