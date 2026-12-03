/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "pause_confirm" (HV-004 T3): external progress oracle for
 * HC_VM_QUERY bit33 (EXEC_QUIESCED).
 *
 * One binary for both VMs of the svm_dual profile; the role is discovered
 * through HC_VM_QUERY exactly like hcall.c. The non-Service VM spins forever
 * incrementing a counter in its own authorized RAM. The Service VM pauses
 * it, polls QUERY until bit33 goes high, publishes HOLD, keeps its own
 * counter advancing for a bounded window, then resumes and publishes
 * RESUMED.
 *
 * A QMP runner outside QEMU samples both counters through physical memory
 * reads at fixed backing PAs:
 *   before HOLD : target and Service counters both grow;
 *   during HOLD : target counter frozen, Service counter grows;
 *   after RESUME: target counter grows again.
 * That distinguishes a target-specific freeze from a whole-machine stop,
 * which serial-log silence alone cannot do.
 *
 * Counter page (fixed IPA in each VM's 2 MB Stage-2 RAM, far from the loaded
 * image at the base and the guest stack at the top):
 *   phase   @ IPA 0x40300000  (+0x00)  Service writes
 *   service @ IPA 0x40300000  (+0x08)  Service writes
 *   target  @ IPA 0x40300010  (+0x10)  target vCPU0 writes
 *   target2 @ IPA 0x40300000  (+0x18)  target secondary writes
 *                                       (PAUSE_CONFIRM_TWO variant only)
 * VM0 backs this page at PA 0x40300000, VM1 at PA 0xC0300000.
 *
 * Run: make test-qemu-pause-confirm   (external runner, not the expect-file
 * harness; the verdict comes from QMP physical reads, not serial output)
 */
#include "../svm_lib.h"

#include <hypercall.h>

#define PROBE_VMS 4
#define PSCI_CPU_ON_64 0xC4000003UL
#define PSCI_CPU_SUSPEND_32 0x84000001UL

#define COUNTER_IPA 0x40300000UL
#define PHASE_INIT     0UL
#define PHASE_RUNNING  1UL
#define PHASE_HOLD     2UL
#define PHASE_RESUMED  3UL
#define PHASE_FAIL     4UL

static int fails;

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

static void expect(int ok, const char *what)
{
    if (ok)
        return;
    fails++;
    svm_puts("PAUSE_CONFIRM: FAIL ");
    svm_puts(what);
    svm_puts("\n");
}

#ifdef PAUSE_CONFIRM_TIMER
/*
 * Timer/block/wake target (scene 2): each virtual-timer tick wakes WFI and
 * publishes progress. A pause that lets that wake bypass the entry gate
 * would keep changing the target counter during HOLD.
 */
void svm_irq_handler(void)
{
    unsigned long iar;
    unsigned long f;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    if ((iar & 0xFFFFFFUL) == 27UL) {
        __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
        __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(f / 50UL));
        __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(1UL));
        __asm__ volatile("isb");
    }
    __asm__ volatile("msr ICC_EOIR1_EL1, %0" :: "r"(iar));
    __asm__ volatile("msr ICC_DIR_EL1, %0"   :: "r"(iar));
    __asm__ volatile("isb");
}
#endif

#ifdef PAUSE_CONFIRM_TWO
/*
 * Two-vCPU target (scene 2): the target's secondary spins on its own counter
 * so the oracle can require BOTH target vCPUs to freeze during HOLD.
 */
static volatile unsigned long sec_flag;
static unsigned char sec_stack[0x4000] __attribute__((aligned(16), used));

static void sec_main(void) __attribute__((used));
static void sec_main(void)
{
    volatile unsigned long *tgt2 =
        (volatile unsigned long *)(COUNTER_IPA + 0x18UL);

    sec_flag = 1UL;
    for (;;)
        *tgt2 = *tgt2 + 1UL;
}

extern char pause_two_entry[];
__asm__(
    ".global pause_two_entry\n"
    "pause_two_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =sec_stack + 0x4000\n"
    "   mov sp, x0\n"
    "   b sec_main\n"
);
#endif

void SVM_ENTRY _start(void)
{
    volatile unsigned long *phase = (volatile unsigned long *)COUNTER_IPA;
    volatile unsigned long *svc = (volatile unsigned long *)(COUNTER_IPA + 8UL);
    unsigned long x1 = 0;
    unsigned long self = 0;
    unsigned long peer;
    int seen_self = 0;
    int seen_denied = 0;
    int is_service;
    int probe;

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
        /*
         * Target: run forever so the external oracle can see the counter
         * advance, freeze during PAUSE, and advance again after RESUME.
         */
        volatile unsigned long *tgt =
            (volatile unsigned long *)(COUNTER_IPA + 0x10UL);

#ifdef PAUSE_CONFIRM_TWO
        {
            unsigned long spins = 200000000UL;

            (void)svm_hvc4(PSCI_CPU_ON_64, 1UL,
                           (unsigned long)pause_two_entry, 0UL);
            while (sec_flag != 1UL && --spins)
                ;
        }
#endif

#ifdef PAUSE_CONFIRM_TIMER
        svm_gic_el1_init();
        {
            unsigned long f;

            __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
            __asm__ volatile("msr CNTV_TVAL_EL0, %0" :: "r"(f / 50UL));
            __asm__ volatile("msr CNTV_CTL_EL0, %0" :: "r"(1UL));
            __asm__ volatile("isb");
        }
        __asm__ volatile("msr daifclr, #2");
        for (;;) {
            /* BLOCKED between ticks: a wfi alone on its pCPU is not
             * trapped (HV-034), CPU_SUSPEND still blocks. */
            (void)svm_hvc4(PSCI_CPU_SUSPEND_32, 0UL, 0UL, 0UL);
            *tgt = *tgt + 1UL;
        }
#else
        for (;;)
            *tgt = *tgt + 1UL;
#endif
    }

    /* Service: drive one pause/hold/resume cycle, then keep breathing. */
    peer = 0UL;
    for (probe = 0; probe < PROBE_VMS; probe++) {
        if (probe == (int)self)
            continue;
        if ((long)hvc2(SVM_HC(HC_VM_QUERY), (unsigned long)probe, &x1) == 0L) {
            peer = (unsigned long)probe;
            break;
        }
    }

    /* Let the target reach its spin loop and take first samples; keep the
     * Service counter moving the whole time so the oracle sees both sides
     * alive before the pause. */
    {
        unsigned long until = now() + frq() * 3UL / 2UL;

        while (now() < until)
            *svc = *svc + 1UL;
    }
    *phase = PHASE_RUNNING;
    {
        unsigned long until = now() + frq() * 1UL;

        while (now() < until)
            *svc = *svc + 1UL;
    }

    {
#ifdef PAUSE_CONFIRM_FAULT
        /* Controlled red: self-pause is rejected (HC_EINVAL), so the guest
         * publishes PHASE_FAIL and the external oracle must fail. */
        long rc = (long)hvc2(SVM_HC(HC_VM_PAUSE), self, &x1);
#else
        long rc = (long)hvc2(SVM_HC(HC_VM_PAUSE), peer, &x1);
#endif
        unsigned long deadline;
        int quiesced = 0;

        expect(rc == 0L, "pause rc");
        if (rc != 0L) {
            /* The external oracle must fail too: publish it, then park. */
            *phase = PHASE_FAIL;
            for (;;)
                ;
        }
        deadline = now() + frq() * 2UL;
        while (now() < deadline) {
            rc = (long)hvc2(SVM_HC(HC_VM_QUERY), peer, &x1);
            if (rc == 0L && (x1 & HC_VM_QUERY_EXEC_QUIESCED) != 0UL) {
                quiesced = 1;
                break;
            }
        }
        expect(quiesced, "quiesced bit");
        if (!quiesced) {
            *phase = PHASE_FAIL;
            svm_done((unsigned long)fails);
        }
    }

    *phase = PHASE_HOLD;

    /* Keep the Service counter moving for the whole HOLD window. */
    {
        unsigned long until = now() + frq() * 2UL;

        while (now() < until)
            *svc = *svc + 1UL;
    }

    {
        long rc = (long)hvc2(SVM_HC(HC_VM_RESUME), peer, &x1);

        expect(rc == 0L, "resume rc");
        if (rc != 0L) {
            *phase = PHASE_FAIL;
            for (;;)
                ;
        }
    }
    *phase = PHASE_RESUMED;

    for (;;)
        *svc = *svc + 1UL;
}
