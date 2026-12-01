/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "ioreq" (HV-025b): the Service VM sees every VM's io_req shared
 * page at the GPA returned by HC_IO_REQ_PAGE; a plain guest is refused.
 *
 * The hypervisor initializes every page to all-FREE before the guest starts,
 * so reading FREE slots through the returned IPA proves the mapping points at
 * that page; a write/read proves it is RW. ONE binary runs on both VMs of the
 * dual profile: each VM discovers itself through HC_VM_QUERY, exactly like the
 * "hcall" case.
 *
 * Run: make test-qemu-ioreq   (included in the `test` aggregate)
 */
#include "../svm_lib.h"

#include <hypercall.h>
#include <io_req.h>

/* One past any vmid these profiles configure: the discovery probe range. */
#define PROBE_VMS 4

#define IOREQ_SLOT_WORDS (sizeof(struct acrn_io_request) / 4U)
#define IOREQ_PROCESSED_WORD \
    (__builtin_offsetof(struct acrn_io_request, processed) / 4U)
#define IOREQ_MMIO_ADDRESS_OFF \
    __builtin_offsetof(struct acrn_io_request, reqs) + \
    __builtin_offsetof(struct acrn_mmio_request, address)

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

static void mark(unsigned long self)
{
    svm_puts("IOREQ: vm");
    put_dec(self);
    svm_puts(" ");
}

static void expect(int ok, const char *what)
{
    if (ok)
        return;
    fails++;
    svm_puts("IOREQ: FAIL ");
    svm_puts(what);
    svm_puts("\n");
}

static unsigned long hvc2(unsigned long id, unsigned long a1, unsigned long *x1)
{
    register unsigned long r0 __asm__("x0") = id;
    register unsigned long r1 __asm__("x1") = a1;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1) :: "memory");
    *x1 = r1;
    return r0;
}

/* Stagger the two VMs' byte-at-a-time console output (same reason as hcall) */
static void wait_ms(unsigned long n)
{
    unsigned long until = now() + n * (frq() / 1000UL);

    while (now() < until)
        ;
}

static unsigned long self_vmid(void)
{
    unsigned long x1 = 0;
    int probe;

    for (probe = 0; probe < PROBE_VMS; probe++) {
        long rc = (long)hvc2(SVM_HC(HC_VM_QUERY), (unsigned long)probe, &x1);

        if (rc == HC_ENODEV)
            break;
        if (rc == 0L)
            return x1 & 0xFFFFUL;
    }
    return ~0UL;
}

void SVM_ENTRY _start(void)
{
    unsigned long self = self_vmid();
    unsigned long x1 = 0;
    long rc;

    if (self == ~0UL) {
        svm_puts("IOREQ: no self\n");
        svm_done(1);
    }

    const int is_service = (self == 0UL);
    wait_ms(is_service ? 100UL : 800UL);

    if (is_service) {
        unsigned long ipa0 = 0, ipa1 = 0;
        volatile u32 *p;
        volatile u64 *addr;
        int all_free = 1;
        u64 probe;

        rc = (long)hvc2(SVM_HC(HC_IO_REQ_PAGE), 0UL, &ipa0);
        mark(self);
        svm_puts("page0 rc=");
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == 0L, "page0 rc");

        rc = (long)hvc2(SVM_HC(HC_IO_REQ_PAGE), 1UL, &ipa1);
        mark(self);
        svm_puts("page1 rc=");
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == 0L, "page1 rc");

        mark(self);
        svm_puts("stride ");
        if (ipa0 != 0UL && ipa1 == ipa0 + 0x1000UL) {
            svm_puts("ok\n");
        } else {
            fails++;
            svm_puts("BAD\n");
        }

        p = (volatile u32 *)(unsigned long)ipa0;
        for (unsigned long slot = 0; slot < 16UL; slot++)
            if (p[slot * IOREQ_SLOT_WORDS + IOREQ_PROCESSED_WORD] != 3U)
                all_free = 0;
        mark(self);
        if (all_free)
            svm_puts("slots free\n");
        else {
            fails++;
            svm_puts("slots BAD\n");
        }
        expect(all_free, "slots free");

        addr = (volatile u64 *)(unsigned long)(ipa0 + IOREQ_MMIO_ADDRESS_OFF);
        *addr = 0x1122334455667788UL;
        probe = *addr;
        *addr = 0;
        mark(self);
        if (probe == 0x1122334455667788UL)
            svm_puts("rw ok\n");
        else {
            fails++;
            svm_puts("rw BAD\n");
        }
        expect(probe == 0x1122334455667788UL, "rw ok");

        rc = (long)hvc2(SVM_HC(HC_IO_REQ_PAGE), (unsigned long)PROBE_VMS, &x1);
        mark(self);
        svm_puts("bad vmid rc=");
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == HC_ENODEV, "bad vmid rc");
    } else {
        /* A plain guest must not learn any io_req page GPA. */
        rc = (long)hvc2(SVM_HC(HC_IO_REQ_PAGE), 0UL, &x1);
        mark(self);
        svm_puts("page0 rc=");
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == HC_EPERM, "guest page0 rc");

        rc = (long)hvc2(SVM_HC(HC_IO_REQ_PAGE), 1UL, &x1);
        mark(self);
        svm_puts("page1 rc=");
        put_sdec(rc);
        svm_puts("\n");
        expect(rc == HC_EPERM, "guest page1 rc");
    }

    svm_done((is_service ? 0UL : 0x100UL) | (unsigned long)(fails ? 1 : 0));
}
