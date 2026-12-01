/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "pause_smp" (HV-004 T3 scenario 3): two Service vCPUs with the
 * pause/query/resume path on the shared-core profile.
 *
 * Run on svm_xvm2, where both VMs share pCPU0/1. Service vCPU0 brings up its
 * own vCPU1 (PSCI CPU_ON), joins on the secondary flag, then pauses the
 * target, observes bit33, checks its own online count is 2, resumes, and
 * checks the reject paths (repeat resume -> EBUSY, repeat CPU_ON ->
 * ALREADY_ON). The target just parks in WFI, so neither target vCPU is
 * RUNNING: the confirmation must still come from both affinity pCPUs via
 * the shared safe points.
 *
 * Deterministic CPU_ON/pause interleavings are covered by
 * tests/host/pause_confirmation_test.c; this is the functional smoke test
 * on real QEMU, not a race oracle.
 *
 * Run: make test-qemu-pause-smp   (included in the `test` aggregate)
 */
#include "../svm_lib.h"

#include <hypercall.h>

#define PSCI_CPU_ON_64        0xC4000003UL
#define PSCI_RET_ALREADY_ON   (~3UL)
#define PROBE_VMS 4

static int fails;
static volatile unsigned long sec_flag;

static void put_dec(unsigned long v)
{
    char buf[21];
    unsigned int i = sizeof(buf) - 1U;

    buf[i] = '\0';
    do {
        buf[--i] = (char)('0' + (unsigned int)(v % 10UL));
        v /= 10UL;
    } while (v != 0UL);
    svm_puts(&buf[i]);
}

static unsigned long now(void)
{
    unsigned long c;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

static unsigned long frq(void)
{
    unsigned long f;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return f;
}

static unsigned long hvc2(unsigned long id, unsigned long a1, unsigned long *x1)
{
    register unsigned long r0 __asm__("x0") = id;
    register unsigned long r1 __asm__("x1") = a1;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1) :: "memory");
    *x1 = r1;
    return r0;
}

static void check(int cond, const char *what)
{
    if (!cond) {
        fails++;
        svm_puts("PAUSE_SMP: FAIL ");
        svm_puts(what);
        svm_puts("\n");
    }
}

/* Secondary entry: set the join flag, then sleep. */
static void sec_main(void) __attribute__((used));
static void sec_main(void)
{
    sec_flag = 1;
    for (;;)
        __asm__ volatile("wfi");
}

static unsigned char sec_stack[0x4000] __attribute__((aligned(16), used));

extern char pause_smp_entry[];
__asm__(
    ".global pause_smp_entry\n"
    "pause_smp_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =sec_stack + 0x4000\n"
    "   mov sp, x0\n"
    "   b sec_main\n"
);

void SVM_ENTRY _start(void)
{
    unsigned long x1 = 0;
    unsigned long self = 0;
    unsigned long peer = 1;
    int seen_self = 0;
    int seen_denied = 0;
    int is_service;
    int probe;
    unsigned long spins;

    for (probe = 0; probe < PROBE_VMS; probe++) {
        long rc = (long)hvc2(SVM_HC(HC_VM_QUERY), (unsigned long)probe, &x1);

        if (rc == HC_ENODEV)
            break;
        if (rc == HC_EPERM) {
            seen_denied = 1;
            continue;
        }
        if (rc == 0L && !seen_self) {
            seen_self = 1;
            self = (unsigned long)probe;
        }
    }
    is_service = !seen_denied;

    if (!is_service) {
        for (;;)
            __asm__ volatile("wfi");
    }

    for (probe = 0; probe < PROBE_VMS; probe++) {
        if (probe == (int)self)
            continue;
        if ((long)hvc2(SVM_HC(HC_VM_QUERY), (unsigned long)probe, &x1) == 0L) {
            peer = (unsigned long)probe;
            break;
        }
    }

    /* Bring up the Service's own secondary BEFORE pausing the target. */
    check(svm_hvc4(PSCI_CPU_ON_64, 1UL,
                   (unsigned long)pause_smp_entry, 0xCAFEUL) == 0UL,
          "cpu_on service vcpu1");
    spins = 200000000UL;
    while (sec_flag != 1UL && --spins)
        ;
    check(sec_flag == 1UL, "service vcpu1 alive");

    {
        long rc = (long)hvc2(SVM_HC(HC_VM_PAUSE), peer, &x1);
        unsigned long deadline;
        int quiesced = 0;

        check(rc == 0L, "pause rc");
        deadline = now() + frq() * 2UL;
        while (now() < deadline) {
            rc = (long)hvc2(SVM_HC(HC_VM_QUERY), peer, &x1);
            if (rc == 0L && (x1 & HC_VM_QUERY_EXEC_QUIESCED) != 0UL) {
                quiesced = 1;
                break;
            }
        }
        check(quiesced, "quiesced bit");
    }

    /* Both Service vCPUs must be online while the target is paused. */
    {
        long rc = (long)hvc2(SVM_HC(HC_VM_QUERY), self, &x1);

        check(rc == 0L, "self query rc");
        svm_puts("PAUSE_SMP: service online=");
        put_dec((x1 >> 17) & 0x7FFFUL);
        svm_puts("\n");
        check(((x1 >> 17) & 0x7FFFUL) == 2UL, "service online 2");
    }

    {
        long rc = (long)hvc2(SVM_HC(HC_VM_RESUME), peer, &x1);

        check(rc == 0L, "resume rc");
        rc = (long)hvc2(SVM_HC(HC_VM_RESUME), peer, &x1);
        check(rc == HC_EBUSY, "repeat resume busy");
    }

    /* The secondary stays up across the pause: a second CPU_ON is refused. */
    check(svm_hvc4(PSCI_CPU_ON_64, 1UL,
                   (unsigned long)pause_smp_entry, 0UL) == PSCI_RET_ALREADY_ON,
          "cpu_on again already_on");

    svm_puts(fails == 0 ? "PAUSE_SMP: done\n" : "PAUSE_SMP: FAILED\n");
    svm_done((unsigned long)fails);
}
