/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "glog": a guest repeating the calls and register accesses EL2
 * logs. Profile svm_xvm (VM0 vCPU0 and VM1 vCPU1 share pCPU0, VM1 vCPU0
 * on pCPU2). One source, built twice (-DXVM_ID=0/1).
 *
 * VM0 v0 makes each of seven accesses EL2 answers with a log line ROUNDS
 * times: an unknown HVC, an SMC it denies, an unknown PSCI function, a
 * trapped register it reads as zero (ERRIDR_EL1), one it is given an UNDEF
 * for (LORC_EL1, stepped over), an unknown ID register and HC_GUEST_DONE,
 * which returns. Each kind's first lines print, then only one in 1024:
 * the make target counts them, and each line names its VM.
 *
 * VM1 v1 spins on CNTVCT meanwhile, as setway_share's neighbour, and
 * prints its longest gap and the time it ran (informational, no check:
 * TCG's UART is not paced; on 115200 baud a line is about 5 ms of EL2).
 * After that window VM1 v0 makes each access once with its own IDs and
 * registers: VM0's flood must not have silenced VM1's lines.
 *
 * Run: make test-qemu-glog   (in the `test` aggregate)
 */
#include "../svm_lib.h"

#ifndef XVM_ID
#error "build with -DXVM_ID=0 or 1"
#endif

#define PSCI_CPU_ON_64  0xC4000003UL
#define ROUNDS          2048
#define WINDOW_MS       3000UL

static unsigned long now(void)
{
    unsigned long c;
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

static unsigned long ms(unsigned long n)
{
    unsigned long f;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return n * (f / 1000UL);
}

/* vCPU0's vectors: an UNDEF is stepped over (regtrap.c's). */
__asm__(
    "   .section .text.glvec, \"ax\"\n"
    "   .align 11\n"
    "gl_vectors:\n"
    "   .rept 4\n   .align 7\n   b .\n   .endr\n"
    "   .align 7\n   b gl_sync\n"                     /* 0x200 SPx Sync */
    "   .rept 11\n   .align 7\n   b .\n   .endr\n"
    "   .text\n"
    "gl_sync:\n"
    "   mrs x11, elr_el1\n   add x11, x11, #4\n   msr elr_el1, x11\n"
    "   eret\n");
extern char gl_vectors[];

/* One of each logged access: an unknown HVC (SiP, over the hvc conduit),
 * a denied SMC (SiP), an unknown PSCI function, ERRIDR_EL1 (RAZ), a LOR
 * register (UNDEF: LORC_EL1 for VM0, LOREA_EL1 for VM1) and an unknown ID
 * register (C0_C3_3 for VM0, C0_C3_7 for VM1). */
static void logged_accesses(unsigned long sip, unsigned long psci)
{
    unsigned long v;

    (void)svm_hvc(sip, 0);
    (void)svm_smc(sip, 0);
    (void)svm_hvc(psci, 0);
    __asm__ volatile("mrs %0, S3_0_C5_C3_0" : "=r"(v) :: "memory");
#if XVM_ID == 0
    __asm__ volatile("mrs %0, S3_0_C10_C4_3" : "=r"(v) :: "x11", "memory");
    __asm__ volatile("mrs %0, S3_0_C0_C3_3" : "=r"(v) :: "memory");
#else
    __asm__ volatile("mrs %0, S3_0_C10_C4_1" : "=r"(v) :: "x11", "memory");
    __asm__ volatile("mrs %0, S3_0_C0_C3_7" : "=r"(v) :: "memory");
#endif
}

#if XVM_ID == 0
/* VM0 vCPU0 (pCPU0, shared with VM1 v1): the guest that floods. */
void SVM_ENTRY _start(void)
{
    unsigned long t = now();

    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(gl_vectors));
    while (now() < t + ms(100))
        ;                                   /* VM1 v1 is on pCPU0 by now */
    for (int i = 0; i < ROUNDS; i++) {
        logged_accesses(0x82000010UL, 0x8400001EUL);
        (void)svm_hvc(SVM_HC(HC_GUEST_DONE), 0x77UL);   /* it returns */
    }
    svm_puts("GLOG0: flood done\n");
    for (;;)
        __asm__ volatile("wfi");             /* BLOCKED: pCPU0 is VM1's */
}
#else
static volatile unsigned char v1_stack[0x4000] __attribute__((aligned(16), used));
static volatile int window_done;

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

static void secondary_main(void) __attribute__((used, noreturn));

extern char glog_secondary_entry[];
__asm__(
    ".global glog_secondary_entry\n"
    "glog_secondary_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =v1_stack + 0x4000\n"
    "   mov sp, x0\n"
    "   b secondary_main\n"
);

/* VM1 vCPU1 (pCPU0, shared with VM0 v0): the neighbour. */
static void secondary_main(void)
{
    unsigned long last, t, d, gap = 0, ran = 0;
    unsigned long end = now() + ms(WINDOW_MS);

    svm_puts("GLOG1: start\n");
    for (last = now(); (t = now()) < end; last = t) {
        d = t - last;
        if (d > gap)
            gap = d;
        if (d < ms(1))
            ran += d;               /* VM1 v1 was on pCPU0 throughout d */
    }
    svm_puts("GLOG1: longest gap ");
    put_dec(gap / ms(1));
    svm_puts(" ms, ran ");
    put_dec(ran / ms(1));
    svm_puts(" of ");
    put_dec(WINDOW_MS);
    svm_puts(" ms\n");
    __atomic_store_n(&window_done, 1, __ATOMIC_RELEASE);
    for (;;)
        __asm__ volatile("wfi");
}

/* VM1 vCPU0 (pCPU2): brings v1 up on pCPU0, then logs its own lines. */
void SVM_ENTRY _start(void)
{
    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(gl_vectors));
    if (svm_hvc4(PSCI_CPU_ON_64, 1UL, (unsigned long)glog_secondary_entry, 0UL) != 0)
        svm_puts("GLOG1: CPU_ON FAILED\n");
    while (!__atomic_load_n(&window_done, __ATOMIC_ACQUIRE))
        ;
    logged_accesses(0x82000011UL, 0x8400001FUL);
    svm_done(0);
}
#endif
