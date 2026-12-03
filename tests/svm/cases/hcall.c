/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "hcall" (HV-005): the hypercall ABI seen from the guest side.
 *
 * ONE binary is loaded for both VMs of the svm_dual profile (SVM_BIN and
 * SVM_BIN2 point at the same .bin), so nothing here may be baked in per VM:
 * a guest cannot name itself (E2), and the only identity fact on offer is the
 * answer set of HC_VM_QUERY -- a plain guest may query exactly one vmid (its
 * own), the Service VM may query every existing one.
 *
 * Asserted per VM: HC_VERSION answers 1.2 (ABI v1, VM lifecycle); the self query reports
 * vmid/service/online as that VM's own; querying the other VM succeeds for
 * the Service VM and is refused with HC_EPERM for the guest; an unused id in
 * the vendor range answers HC_ENOSYS. HV-004 adds the pause/resume pair: the
 * guest is refused HC_VM_PAUSE, the Service VM pauses it (query bit 32 = 1),
 * resumes it, and reports the repeated resume as HC_EBUSY -- while the guest
 * watches its own counter and has to see a >1 s hole where the freeze was.
 * The verdict rides back in the HC_GUEST_DONE payload ("SVM HVC: done
 * (x1=0x...)"), so a silent mismatch fails the expect file even if every
 * printed line happens to appear.
 *
 * Run: make test-qemu-hcall   (included in the `test` aggregate)
 */
#include "../svm_lib.h"

#include <hypercall.h>

#define HC_UNUSED 0x8600FE00UL
#define SMCCC_CALL_COUNT 0x8600FF00UL
/* H-244: the pre-H-244 wire (owner 7) and the vendor range's Call UID. */
#define HC_OLD_VERSION   0x87000000UL
#define SMCCC_CALL_UID   0x8600FF01UL
#define PSCI_FEATURES    0x8400000AUL
#define SMCCC_VERSION_ID 0x80000000UL

/* One past any vmid these profiles configure: the discovery probe range. */
#define PROBE_VMS 4

static int fails;

static unsigned long now(void)
{
    unsigned long c;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

/* Counter frequency: ticks per second (one mrs, no libc). */
static unsigned long frq(void)
{
    unsigned long f;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return f;
}

/*
 * Issue one hypercall and keep BOTH halves of the answer: x0 is the return
 * code, x1 is the ABI's payload word (svm_hvc() drops x1, and every check
 * below needs it).
 */
static unsigned long hvc2(unsigned long id, unsigned long a1, unsigned long *x1)
{
    register unsigned long r0 __asm__("x0") = id;
    register unsigned long r1 __asm__("x1") = a1;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1) :: "memory");
    *x1 = r1;
    return r0;
}

/* Call UID answers in x0..x3 (DEN 0028 general service query). */
static void hvc_uid(unsigned long w[4])
{
    register unsigned long r0 __asm__("x0") = SMCCC_CALL_UID;
    register unsigned long r1 __asm__("x1") = 0;
    register unsigned long r2 __asm__("x2") = 0;
    register unsigned long r3 __asm__("x3") = 0;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory");
    w[0] = r0; w[1] = r1; w[2] = r2; w[3] = r3;
}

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

static void put_sdec(long v)
{
    if (v < 0L) {
        svm_puts("-");
        put_dec((unsigned long)-v);
        return;
    }
    put_dec((unsigned long)v);
}

/* Marker prefix: "HCALL: vm<self> " so each VM's lines are its own. */
static void mark(unsigned long self){
    svm_puts("HCALL: vm");
    put_dec(self);
    svm_puts(" ");
}

static void expect(int ok, const char *what)
{
    if (ok)
        return;
    fails++;
    svm_puts("HCALL: FAIL ");
    svm_puts(what);
    svm_puts("\n");
}

/* bit 32 of the query word: the target is paused (HV-004 F5). */
static unsigned long paused_bit(unsigned long x1)
{
    return (x1 & HC_VM_QUERY_PAUSED) != 0;
}

/* bit 33: execution quiesced -- every affinity pCPU acked the same epoch. */
static unsigned long quiesced_bit(unsigned long x1)
{
    return (x1 & HC_VM_QUERY_EXEC_QUIESCED) != 0;
}

/*
 * Guest output is byte-at-a-time, so two VMs printing at once interleave
 * mid-line and no expect line would match; a hypervisor printk in the middle
 * splits a guest line the same way. Stagger the printers: the pCPU boot
 * announcements are over within a few ms, the Service VM prints after them and
 * the guest well after that (both wait from guest entry, on separate pCPUs).
 */
static void wait_ms(unsigned long n)
{
    unsigned long until = now() + n * (frq() / 1000UL);

    while (now() < until)
        ;
}

void SVM_ENTRY _start(void)
{
    unsigned long x1 = 0;
    unsigned long self = 0;
    unsigned long peer;
    int seen_self = 0;
    int seen_denied = 0;
    int is_service;
    long rc;
    int probe;

    /*
     * Who am I? Probe every configured vmid: a refusal (HC_EPERM) proves the
     * caller is not the Service VM, an answer (and the end of the range at
     * HC_ENODEV) proves which ids the caller is allowed to see. A guest's
     * answer set is exactly itself; the Service VM's is everything, and E3
     * puts it at vmid 0.
     */
    for (probe = 0; probe < PROBE_VMS; probe++) {
        rc = (long)hvc2(SVM_HC(HC_VM_QUERY), (unsigned long)probe, &x1);
        if (rc == HC_ENODEV)
            break;
        if (rc == HC_EPERM) {
            seen_denied = 1;
            continue;
        }
        expect(rc == 0L, "probe rc");
        if (rc == 0L) {
            expect((x1 & 0xFFFFUL) == (unsigned long)probe, "probe vmid");
            if (!seen_self) {
                seen_self = 1;
                self = (unsigned long)probe;
            }
        }
    }
    is_service = !seen_denied;
    expect(seen_self, "no self");
    expect(!is_service || self == 0UL, "service vmid");

    wait_ms(is_service ? 100UL : 800UL);

    /* HC_VERSION: any VM, no arguments, x1 = major<<16 | minor. */
    mark(self);
    svm_puts("version ");
    rc = (long)hvc2(SVM_HC(HC_VERSION), 0UL, &x1);
    if (rc == 0L) {
        put_dec((x1 >> 16) & 0xFFFFUL);
        svm_puts(".");
        put_dec(x1 & 0xFFFFUL);
        svm_puts("\n");
    } else {
        svm_puts("rc=");
        put_sdec(rc);
        svm_puts("\n");
    }
    expect(rc == 0L, "version rc");
    expect((x1 >> 16) == 1UL, "version major");
    expect((x1 & 0xFFFFUL) == 3UL, "version minor");

    /* Own word: vmid | is-service << 16 | online vCPUs << 17. */
    mark(self);
    rc = (long)hvc2(SVM_HC(HC_VM_QUERY), self, &x1);
    svm_puts("self vmid=");
    put_dec(x1 & 0xFFFFUL);
    svm_puts(" service=");
    put_dec((x1 >> 16) & 1UL);
    svm_puts(" online=");
    put_dec((x1 >> 17) & 0x7FFFUL);
    svm_puts("\n");
    expect(rc == 0L, "self rc");
    expect((x1 & 0xFFFFUL) == self, "self vmid");
    expect(((x1 >> 16) & 1UL) == (is_service ? 1UL : 0UL), "self service bit");
    expect(((x1 >> 17) & 0x7FFFUL) >= 1UL, "self online");

    /* The other VM: allowed for the Service VM, refused for a guest, and the
     * refusal must not depend on anything the guest puts in x1. */
    peer = (self == 0UL) ? 1UL : 0UL;
    mark(self);
    svm_puts("query peer rc=");
    rc = (long)hvc2(SVM_HC(HC_VM_QUERY), peer, &x1);
    put_sdec(rc);
    svm_puts("\n");
    expect(rc == (is_service ? 0L : HC_EPERM), "peer rc");
    if (rc == 0L)
        expect((x1 & 0xFFFFUL) == peer, "peer vmid");

    /* An id in the vendor range that no call implements. */
    mark(self);
    svm_puts("unused rc=");
    rc = (long)hvc2(HC_UNUSED, 0UL, &x1);
    put_sdec(rc);
    svm_puts("\n");
    expect(rc == HC_ENOSYS, "unused rc");

    /* H-244: the old owner-7 wire is gone, the Call UID names this
     * hypervisor, and PSCI_FEATURES advertises SMCCC_VERSION (SMCCC 1.1). */
    {
        unsigned long w[4];

        expect(hvc2(HC_OLD_VERSION, 0UL, &x1) == ~0UL, "old range rc");
        expect(hvc2(SMCCC_CALL_COUNT, 0UL, &x1) == ~0UL, "query block rc");
        hvc_uid(w);
        expect(w[0] == 0xc543d5a4UL && w[1] == 0xd54c61ccUL &&
               w[2] == 0x833f6c87UL && w[3] == 0x3b8e9876UL, "call uid");
        expect(hvc2(PSCI_FEATURES, SMCCC_VERSION_ID, &x1) == 0UL,
               "psci features smccc");
    }

    /*
     * HV-004: pause and resume, the two halves exclusive by role (same image
     * on both VMs). The guest asks first and must be refused -- before the
     * Service VM's freeze can hide the answer -- then watches its own time
     * base while the Service VM freezes it for 2 s. Both timelines are fixed
     * offsets from guest entry (~0.2 s apart on QEMU), and the freeze window
     * never overlaps the other VM's prints: the console is shared byte by byte.
     */
    if (!is_service) {
        /* Pausing someone else is the Service VM's privilege alone (F4). */
        mark(self);
        svm_puts("pause peer rc=");
        rc = (long)hvc2(SVM_HC(HC_VM_PAUSE), peer, &x1);
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == HC_EPERM, "pause peer rc");

        /*
         * CNTVCT keeps counting while we are not scheduled, so the sample
         * pair that straddles the freeze jumps by the whole pause. Seeing that
         * hole is what proves the pause reached the hardware rather than just
         * setting a flag. Give up after 5 s: a pause that never arrives must
         * fail the scenario, not hang it.
         */
        unsigned long freq = frq();
        unsigned long start = now();
        unsigned long last = start;
        unsigned long hole = 0UL;

        while (now() - start < freq * 5UL) {
            unsigned long c = now();

            if (c - last > freq) {
                hole = c - last;
                break;
            }
            last = c;
        }
        expect(hole != 0UL, "observed pause");
        if (hole != 0UL) {
            /* Stay quiet while the Service VM types its post-resume lines. */
            wait_ms(500UL);
            mark(self);
            svm_puts("observed pause\n");
        }
    } else {
        /* Let the guest finish its own lines before the Service VM's. */
        wait_ms(2400UL);

        mark(self);
        svm_puts("pause rc=");
        rc = (long)hvc2(SVM_HC(HC_VM_PAUSE), peer, &x1);
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == 0L, "pause rc");

        mark(self);
        svm_puts("peer paused=");
        rc = (long)hvc2(SVM_HC(HC_VM_QUERY), peer, &x1);
        put_dec(paused_bit(x1));
        svm_puts(" online=");
        put_dec((x1 >> 17) & 0x7FFFUL);
        svm_puts("\n");
        expect(rc == 0L, "paused query rc");
        expect(paused_bit(x1) == 1UL, "peer paused bit");

        /*
         * bit33 (EXEC_QUIESCED) is what the confirmation adds over the plain
         * pause flag: it only goes high once BOTH affinity pCPUs acked the
         * same epoch -- the running target at its safe point, AND the
         * never-run OFF secondary on its own pCPU through the no-timer idle
         * path. Poll with a budget so a missing ack fails the scenario
         * instead of hanging it.
         */
        {
            unsigned long deadline = now() + frq() * 2UL;
            unsigned long quiesced = 0UL;

            while (now() < deadline) {
                rc = (long)hvc2(SVM_HC(HC_VM_QUERY), peer, &x1);
                if (rc == 0L && quiesced_bit(x1)) {
                    quiesced = 1UL;
                    break;
                }
            }
            mark(self);
            svm_puts("peer quiesced=");
            put_dec(quiesced);
            svm_puts("\n");
            expect(quiesced == 1UL, "peer quiesced bit");
        }

        wait_ms(2000UL);   /* the freeze the guest has to notice */

        mark(self);
        svm_puts("resume rc=");
        rc = (long)hvc2(SVM_HC(HC_VM_RESUME), peer, &x1);
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == 0L, "resume rc");

        mark(self);
        svm_puts("peer paused after resume=");
        rc = (long)hvc2(SVM_HC(HC_VM_QUERY), peer, &x1);
        put_dec(paused_bit(x1));
        svm_puts(" quiesced=");
        put_dec(quiesced_bit(x1));
        svm_puts("\n");
        expect(rc == 0L && paused_bit(x1) == 0UL, "peer resumed");
        /* RESUME revokes the confirmation immediately: bit33 cannot outlive it. */
        expect(quiesced_bit(x1) == 0UL, "peer unquiesced after resume");

        /* Already resumed: EBUSY (-5), not a silent OK. */
        mark(self);
        svm_puts("repeat resume rc=");
        rc = (long)hvc2(SVM_HC(HC_VM_RESUME), peer, &x1);
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == HC_EBUSY, "repeat resume rc");
    }

    /* The verdict is checked as text, so a surviving mismatch cannot hide:
     * expect lines are (x1=0x0) for VM0 and (x1=0x100) for VM1. */
    svm_done(0x100UL * self + (unsigned long)fails);
}
