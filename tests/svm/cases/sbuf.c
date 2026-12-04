/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "sbuf" (HV-032): the Service VM registers trace and log buffers
 * with HC_SETUP_SBUF and consumes them, the test stand-in for HSM-011's
 * collector.
 *
 * ONE binary for both VMs of svm_dual (as hcall): HC_VM_QUERY of vmid 0
 * answers only the Service VM. VM0 (on pCPU0) lays out ACRN shared_bufs in
 * its own RAM and checks, in order:
 *   - registration refused: a GPA past its RAM, an unaligned GPA, a pCPU or
 *     id out of range, a bad magic, a wrong ele_size, a buffer over 128 KB;
 *   - pCPU0's trace: 5 rounds of 20 HC_VERSION calls, drained after each
 *     (no console output meanwhile: every character is an exit, traced too):
 *     every entry is pCPU0's, a known id, its timestamp not below the one
 *     before; exactly 100 VMCALL entries for vmid 0 and HC_VERSION; the ring
 *     (64 entries) wrapped;
 *   - overwrite mode: 100 calls undrained count overruns and move head;
 *   - full without overwrite: dropped entries come back in the word that
 *     dropping the registration returns;
 *   - a tail the consumer corrupts stops the producer: nothing written
 *     after it (tail, head and the bytes past the ring unchanged), the word
 *     says stopped;
 *   - pCPU0's log: the registration's own message is its first entry, in
 *     ACRN's "[<us>us][cpu=0][sev=5][seq=<n>]:" format.
 * VM1 is refused with HC_EPERM.
 *
 * Run: make test-qemu-sbuf   (included in the `test` aggregate)
 */
#include "../svm_lib.h"

#include <hypercall.h>
#include <sbuf.h>
#include <trace.h>

#define PAGE     4096UL
#define T_NUM    64U
#define L_NUM    32U
#define T_END    (SBUF_HEAD_SIZE + T_NUM * SBUF_TRACE_ELE)
#define CANARY   0xA5U
#define EC_HVC64 0x16UL

/* Page 0: the trace buffer, then canary bytes to the page's end. Page 1:
 * the log buffer. Both in this VM's own RAM, page-aligned. Accessed
 * through volatile only: a vectorised loop would trap (FP/SIMD is off). */
static unsigned char area_[2 * PAGE] __attribute__((aligned(4096)));
#define area ((volatile unsigned char *)area_)
#define TB ((volatile struct shared_buf *)area)
#define LB ((volatile struct shared_buf *)(area + PAGE))

static int fails;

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

static void report(const char *what, long rc)
{
    svm_puts("SBUF: ");
    svm_puts(what);
    svm_puts(" rc=");
    if (rc < 0) {
        svm_puts("-");
        rc = -rc;
    }
    put_dec((unsigned long)rc);
    svm_puts("\n");
}

static void verdict(int ok, const char *what)
{
    svm_puts(ok ? "SBUF: vm0 " : "SBUF: FAIL vm0 ");
    svm_puts(what);
    svm_puts("\n");
    fails += !ok;
}

/* HC_SETUP_SBUF; x1 (the replaced registration's word) into *word. */
static long setup(unsigned long pcpu, unsigned long id, unsigned long gpa,
                  unsigned long *word)
{
    register unsigned long r0 __asm__("x0") = SVM_HC(HC_SETUP_SBUF);
    register unsigned long r1 __asm__("x1") = pcpu;
    register unsigned long r2 __asm__("x2") = id;
    register unsigned long r3 __asm__("x3") = gpa;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory");
    *word = r1;
    return (long)r0;
}

static void calls(unsigned int n)
{
    while (n-- != 0U)
        (void)svm_hvc(SVM_HC(HC_VERSION), 0);
}

static void init(volatile struct shared_buf *b, unsigned int num,
                 unsigned int ele)
{
    b->magic = SBUF_MAGIC;
    b->ele_num = num;
    b->ele_size = ele;
    b->head = 0;
    b->tail = 0;
    b->flags = 0;
    b->overrun_cnt = 0;
    b->size = num * ele;
}

/* Drain the trace buffer, checking each entry; returns entries read. */
static unsigned long last_tsc, vmcalls, hvc_exits;
static int bad_entry;

static unsigned int drain(void)
{
    unsigned int n = 0;

    while (TB->head != TB->tail) {
        const volatile struct trace_entry *e =
            (const volatile struct trace_entry *)(area + SBUF_HEAD_SIZE + TB->head);
        unsigned long id = e->id;

        if (e->cpu != 0U || e->n_data != 2U || e->tsc < last_tsc ||
            (id != TRACE_VM_EXIT && id != TRACE_VMEXIT_VMCALL &&
             id != TRACE_VMEXIT_EXTERNAL_INTERRUPT && id != TRACE_SCHED_NEXT))
            bad_entry = 1;
        last_tsc = e->tsc;
        if (id == TRACE_VMEXIT_VMCALL && e->e == 0UL && e->f == HC_VERSION)
            vmcalls++;
        if (id == TRACE_VM_EXIT && (e->e >> 26) == EC_HVC64)
            hvc_exits++;
        TB->head = TB->head + SBUF_TRACE_ELE == TB->size ? 0U :
                   TB->head + SBUF_TRACE_ELE;
        n++;
    }
    return n;
}

static int canary_ok(void)
{
    for (unsigned long i = T_END; i < PAGE; i++)
        if (area[i] != CANARY)
            return 0;
    return 1;
}

/* The log's first message, entries joined up to the NUL. */
static int log_ok(void)
{
    static const char want_pfx[] = "][cpu=0][sev=5][seq=";
    static const char want_msg[] = "[hv] sbuf: pCPU0 log buffer at 0x";
    const volatile char *m = (const volatile char *)(area + PAGE + SBUF_HEAD_SIZE);
    unsigned long len = 0, i, j;
    int pfx = 0, msg = 0;

    while (len < LB->tail && m[len] != '\0')
        len++;
    for (i = 0; i < len; i++) {
        for (j = 0; want_pfx[j] != '\0' && i + j < len && m[i + j] == want_pfx[j]; j++)
            ;
        pfx |= want_pfx[j] == '\0';
        for (j = 0; want_msg[j] != '\0' && i + j < len && m[i + j] == want_msg[j]; j++)
            ;
        msg |= want_msg[j] == '\0';
    }
    return m[0] == '[' && pfx && msg;
}

/* VM1 reports first: the two consoles' lines would interleave. */
static void wait_300ms(void)
{
    unsigned long f, t0, t;

    __asm__ volatile("mrs %0, CNTFRQ_EL0\n\tisb\n\tmrs %1, CNTVCT_EL0" : "=r"(f), "=r"(t0));
    do
        __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(t) :: "memory");
    while (t - t0 < f * 3UL / 10UL);
}

static void service(void)
{
    unsigned long w = 0, gpa = (unsigned long)area, total = 0, head;

    wait_300ms();

    init(TB, T_NUM, SBUF_TRACE_ELE);
    for (unsigned long i = T_END; i < PAGE; i++)
        area[i] = CANARY;

    report("vm0 outside ram", setup(0, SBUF_TRACE, 0x40400000UL, &w));
    report("vm0 unaligned", setup(0, SBUF_TRACE, gpa + SBUF_HEAD_SIZE, &w));
    report("vm0 bad pcpu", setup(64, SBUF_TRACE, gpa, &w));
    report("vm0 bad id", setup(0, SBUF_IDS, gpa, &w));
    TB->magic = 0;
    report("vm0 bad magic", setup(0, SBUF_TRACE, gpa, &w));
    TB->magic = SBUF_MAGIC;
    TB->ele_size = SBUF_LOG_ELE;
    report("vm0 bad ele_size", setup(0, SBUF_TRACE, gpa, &w));
    init(TB, 5000U, SBUF_TRACE_ELE);
    report("vm0 too big", setup(0, SBUF_TRACE, gpa, &w));
    init(TB, T_NUM, SBUF_TRACE_ELE);

    fails += setup(0, SBUF_TRACE, gpa, &w) != 0L || w != 0UL;
    for (int r = 0; r < 5; r++) {
        calls(20);
        total += drain();
    }
    verdict(!bad_entry && vmcalls == 100UL && hvc_exits >= 100UL,
            "trace entries valid");
    verdict(total > T_NUM, "ring wrapped");

    /* Overwrite: the hypervisor drops the oldest and moves head itself. */
    head = TB->head;
    TB->flags = SBUF_OVERWRITE_EN | SBUF_OVERRUN_CNT_EN;
    calls(100);
    TB->flags = 0;
    verdict(TB->overrun_cnt > 0U && TB->head != head &&
            (TB->tail + SBUF_TRACE_ELE) % TB->size == TB->head, "overwrite counted");
    (void)drain();

    /* Full, no overwrite: the new entries are dropped and counted. */
    calls(100);
    fails += setup(0, SBUF_TRACE, 0, &w) != 0L;
    verdict((w & 0xFFFFFFFFUL) >= 100UL && (w & HC_SBUF_STOPPED) == 0UL,
            "full drops counted");
    (void)drain();

    /* A consumer that corrupts tail stops the producer for good. */
    fails += setup(0, SBUF_TRACE, gpa, &w) != 0L || w != 0UL;
    head = TB->head;
    TB->tail = T_NUM * SBUF_TRACE_ELE + SBUF_TRACE_ELE;
    calls(5);
    fails += setup(0, SBUF_TRACE, 0, &w) != 0L;
    verdict(TB->tail == T_NUM * SBUF_TRACE_ELE + SBUF_TRACE_ELE &&
            TB->head == head && canary_ok() && (w & HC_SBUF_STOPPED) != 0UL &&
            (w & 0xFFFFFFFFUL) >= 5UL, "corrupt tail stopped the producer");

    /* The log: the registration message itself is the first entry. */
    init(LB, L_NUM, SBUF_LOG_ELE);
    fails += setup(0, SBUF_LOG, gpa + PAGE, &w) != 0L;
    verdict(log_ok(), "log entry in ACRN format");
    fails += setup(0, SBUF_LOG, 0, &w) != 0L;
    svm_done((unsigned long)fails);
}

void SVM_ENTRY _start(void)
{
    unsigned long w;

    /* Only the Service VM may query vmid 0 (itself); a guest is refused. */
    if (svm_hvc(SVM_HC(HC_VM_QUERY), 0) == 0UL)
        service();
    report("vm1 call", setup(1, SBUF_TRACE, (unsigned long)area, &w));
    svm_done(0x100UL);
}
