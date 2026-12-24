/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "mmio_fwd": VM0 acts as the Service VM and completes
 * VM1's forwarded MMIO requests; VM1 performs a read and a write to an
 * unregistered IPA and must be blocked until HC_IO_REQ_DONE releases it.
 *
 * ONE binary runs on both VMs (self discovered through HC_VM_QUERY), like the
 * "hcall" and "ioreq" cases. The read returns a magic the service writes;
 * the write carries a magic the service verifies.
 *
 * Then each access carries its own width: VM1 loads byte, halfword and word
 * forms (LDRB/LDRSB/LDRH/LDRSH/LDR/LDRSW into W and X) and the service
 * answers every one with the same 64-bit value, which VM1 must see cut to
 * the access and sign- or zero-extended into its register; VM1's STRB,
 * STRH and STR W of one X register reach the service with only the
 * access's bytes.
 *
 * Run: make test-qemu-mmio-fwd   (included in the `test` aggregate)
 */
#include "../svm_lib.h"

#include <hypercall.h>
#include <io_req.h>

#define PROBE_VMS 4
#define FWD_IPA   0x09010000UL
#define FWD_READ  0xCAFEF00DUL
#define FWD_WRITE 0xA5A5C3C3UL
#define FWD_WIDE  0xDEADBEEF80008180UL   /* the answer to every narrow load */
#define FWD_SRC   0xAAAABBBBCCCCDD5AUL   /* the register every narrow store stores */

/* requests 2.. in order: the narrow loads, then the narrow stores */
static const struct { u32 dir; u64 size; } fwd_req[] = {
    { ACRN_IOREQ_DIR_READ, 1 }, { ACRN_IOREQ_DIR_READ, 1 }, { ACRN_IOREQ_DIR_READ, 1 },
    { ACRN_IOREQ_DIR_READ, 2 }, { ACRN_IOREQ_DIR_READ, 2 },
    { ACRN_IOREQ_DIR_READ, 4 }, { ACRN_IOREQ_DIR_READ, 4 },
    { ACRN_IOREQ_DIR_WRITE, 1 }, { ACRN_IOREQ_DIR_WRITE, 2 }, { ACRN_IOREQ_DIR_WRITE, 4 },
};
#define FWD_NREQ (2 + (int)(sizeof(fwd_req) / sizeof(fwd_req[0])))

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

static void mark(unsigned long self)
{
    svm_puts("FWD: vm");
    put_dec(self);
    svm_puts(" ");
}

static void expect(int ok, const char *what)
{
    if (ok)
        return;
    fails++;
    svm_puts("FWD: FAIL ");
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

static unsigned long hvc3(unsigned long id, unsigned long a1, unsigned long a2,
                          unsigned long *x1)
{
    register unsigned long r0 __asm__("x0") = id;
    register unsigned long r1 __asm__("x1") = a1;
    register unsigned long r2 __asm__("x2") = a2;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2) :: "memory");
    *x1 = r1;
    return r0;
}

static void wait_ms(unsigned long n)
{
    unsigned long until = now() + n * (frq() / 1000UL);

    while (now() < until)
        ;
}

static u32 load_acquire(volatile u32 *p)
{
    u32 v = *p;

    __asm__ volatile("dmb ish" ::: "memory");
    return v;
}

static void store_release(volatile u32 *p, u32 v)
{
    __asm__ volatile("dmb ish" ::: "memory");
    *p = v;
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

static void service_loop(unsigned long self)
{
    unsigned long ipa = 0, x1 = 0;
    struct io_req_page *page;
    struct acrn_io_request *slot;
    unsigned long start = now();
    unsigned long budget = 5UL * frq();
    int handled = 0;

    long rc = (long)hvc2(SVM_HC(HC_IO_REQ_PAGE), 1UL, &ipa);
    mark(self);
    svm_puts(rc == 0L && ipa != 0UL ? "page ok\n" : "page BAD\n");
    expect(rc == 0L && ipa != 0UL, "page ipa");
    if (rc != 0L || ipa == 0UL) {
        svm_done(1);
    }
    page = (struct io_req_page *)(unsigned long)ipa;
    slot = &page->slot[0];

    mark(self);
    svm_puts("handler start\n");

    while (handled < FWD_NREQ && now() - start < budget) {
        if (load_acquire(&slot->processed) != ACRN_IOREQ_STATE_PENDING)
            continue;

        u32 dir = slot->reqs.mmio.direction;
        u64 addr = slot->reqs.mmio.address;
        u64 size = slot->reqs.mmio.size;

        if (handled == 0) {
            expect(dir == ACRN_IOREQ_DIR_READ && addr == FWD_IPA && size == 4,
                   "req0");
            slot->reqs.mmio.value = FWD_READ;
            mark(self);
            svm_puts("read req\n");
        } else if (handled == 1) {
            expect(dir == ACRN_IOREQ_DIR_WRITE && addr == FWD_IPA && size == 4 &&
                   slot->reqs.mmio.value == FWD_WRITE, "req1");
            mark(self);
            svm_puts("write req\n");
        } else {
            int i = handled - 2;

            expect(dir == fwd_req[i].dir && addr == FWD_IPA && size == fwd_req[i].size,
                   "narrow req");
            if (dir == ACRN_IOREQ_DIR_READ) {
                slot->reqs.mmio.value = FWD_WIDE;
            } else {
                u64 want = FWD_SRC & ((1UL << (8U * size)) - 1UL);

                expect(slot->reqs.mmio.value == want, "narrow store value");
                if (handled == FWD_NREQ - 1 && fails == 0) {
                    mark(self);
                    svm_puts("narrow stores ok\n");
                }
            }
        }
        store_release(&slot->processed, ACRN_IOREQ_STATE_COMPLETE);

        /* The target may still be RUNNING for a few instructions after the
         * publish; HC_EBUSY is the documented retry. */
        for (int i = 0; i < 1000; i++) {
            rc = (long)hvc3(SVM_HC(HC_IO_REQ_DONE), 1UL, 0UL, &x1);
            if (rc != HC_EBUSY)
                break;
        }
        expect(rc == 0L, "done rc");
        if (rc != 0L)
            break;
        handled++;
    }

    mark(self);
    if (handled == FWD_NREQ) {
        svm_puts("handled all\n");
        svm_done((unsigned long)(fails ? 1 : 0));
    }
    svm_puts("timeout\n");
    svm_done(1);
}

static void guest_loop(unsigned long self)
{
    volatile u32 *p = (volatile u32 *)(unsigned long)FWD_IPA;
    u32 v = *p;   /* blocks until the service completes the read */

    mark(self);
    if (v == (u32)FWD_READ)
        svm_puts("read ok\n");
    else {
        fails++;
        svm_puts("read BAD\n");
    }
    expect(v == (u32)FWD_READ, "read value");

    *p = (u32)FWD_WRITE;   /* blocks until the service completes the write */

    /* each blocks until the service answers it with FWD_WIDE */
    unsigned long v8 = 0x5555UL, v8s = 0x5555UL, v8sx = 0x5555UL, v16 = 0x5555UL,
                  v16sx = 0x5555UL, v32 = 0x5555UL, v32sx = 0x5555UL;

    __asm__ volatile("ldrb  %w0, [%1]" : "+r"(v8)    : "r"(p) : "memory");
    __asm__ volatile("ldrsb %w0, [%1]" : "+r"(v8s)   : "r"(p) : "memory");
    __asm__ volatile("ldrsb %x0, [%1]" : "+r"(v8sx)  : "r"(p) : "memory");
    __asm__ volatile("ldrh  %w0, [%1]" : "+r"(v16)   : "r"(p) : "memory");
    __asm__ volatile("ldrsh %x0, [%1]" : "+r"(v16sx) : "r"(p) : "memory");
    __asm__ volatile("ldr   %w0, [%1]" : "+r"(v32)   : "r"(p) : "memory");
    __asm__ volatile("ldrsw %x0, [%1]" : "+r"(v32sx) : "r"(p) : "memory");
    expect(v8 == 0x80UL && v8s == 0xFFFFFF80UL && v8sx == 0xFFFFFFFFFFFFFF80UL,
           "byte loads");
    expect(v16 == 0x8180UL && v16sx == 0xFFFFFFFFFFFF8180UL, "halfword loads");
    expect(v32 == 0x80008180UL && v32sx == 0xFFFFFFFF80008180UL, "word loads");
    if (fails == 0) {
        mark(self);
        svm_puts("narrow loads ok\n");
    }

    __asm__ volatile("strb %w0, [%1]" :: "r"(FWD_SRC), "r"(p) : "memory");
    __asm__ volatile("strh %w0, [%1]" :: "r"(FWD_SRC), "r"(p) : "memory");
    __asm__ volatile("str  %w0, [%1]" :: "r"(FWD_SRC), "r"(p) : "memory");

    /* Let the service finish its "handled 2" line: both vCPUs share the
     * console byte by byte and the wake races that printk. */
    wait_ms(300UL);
    mark(self);
    svm_puts("write done\n");

    svm_done(0x100UL | (unsigned long)(fails ? 1 : 0));
}

void SVM_ENTRY _start(void)
{
    unsigned long self = self_vmid();

    if (self == ~0UL) {
        svm_puts("FWD: no self\n");
        svm_done(1);
    }
    if (self == 0UL) {
        wait_ms(100UL);
        service_loop(self);
    }
    wait_ms(800UL);
    guest_loop(self);
}
