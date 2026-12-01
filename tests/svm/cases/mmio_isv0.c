/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "mmio_isv0" (HV-023a): exercise the ISV=0 MMIO path end to end.
 *
 * The vuart window is unmapped in Stage-2, so every access below faults to
 * EL2 with ESR_EL2.ISS.ISV=0 (writeback single-register forms and pair forms).
 * The hypervisor must fetch the faulting instruction, decode it, dispatch
 * each element on the MMIO bus and write the GPRs back. IFLS/IMSC are stored
 * by the vuart model, which makes the read-back values observable.
 *
 * A failure parks the vCPU, so the expected lines stop appearing; that is the
 * negative signal for this case.
 */
#include "../svm_lib.h"

#define VUART_BASE 0x09000000UL
#define VUART_IFLS (VUART_BASE + 0x034UL)
#define VUART_IMSC (VUART_BASE + 0x038UL)

static void bad(const char *what)
{
    svm_puts("SVM: ISV0 BAD ");
    svm_puts(what);
    svm_puts("\n");
    svm_done(1);
}

/* str w0, [x9], #4 with x9 = IFLS; returns the written-back base. */
static unsigned long post_store(void)
{
    unsigned long out;

    __asm__ volatile(
        "mov x9, %[b]\n"
        "mov w0, #0x12\n"
        "str w0, [x9], #4\n"
        "mov %[o], x9\n"
        : [o] "=r"(out)
        : [b] "r"(VUART_IFLS)
        : "x0", "x9", "memory");
    return out;
}

/* str w0, [x9, #-4]! with x9 = IFLS + 4; writes IFLS = 0. */
static unsigned long pre_store(void)
{
    unsigned long out;

    __asm__ volatile(
        "mov x9, %[b]\n"
        "mov w0, #0\n"
        "str w0, [x9, #-4]!\n"
        "mov %[o], x9\n"
        : [o] "=r"(out)
        : [b] "r"(VUART_IFLS + 4)
        : "x0", "x9", "memory");
    return out;
}

/* stp w0, w1, [x9, #4]! with x9 = IFLS - 4; writes IFLS=0x12, IMSC=0. */
static unsigned long pair_pre_store(void)
{
    unsigned long out;

    __asm__ volatile(
        "mov x9, %[b]\n"
        "mov w0, #0x12\n"
        "mov w1, #0\n"
        "stp w0, w1, [x9, #4]!\n"
        "mov %[o], x9\n"
        : [o] "=r"(out)
        : [b] "r"(VUART_IFLS - 4)
        : "x0", "x1", "x9", "memory");
    return out;
}

/* ldr w10, [x9], #4 with x9 = IFLS. */
static unsigned long post_load(unsigned long *val)
{
    unsigned long out, v;

    __asm__ volatile(
        "mov x9, %[b]\n"
        "ldr w10, [x9], #4\n"
        "mov %[v], x10\n"
        "mov %[o], x9\n"
        : [v] "=&r"(v), [o] "=&r"(out)
        : [b] "r"(VUART_IFLS)
        : "x9", "x10", "memory");
    *val = v;
    return out;
}

/* ldp w10, w11, [x9], #8 with x9 = IFLS. */
static unsigned long pair_post_load(unsigned long *a, unsigned long *b)
{
    unsigned long out, v0, v1;

    __asm__ volatile(
        "mov x9, %[base]\n"
        "ldp w10, w11, [x9], #8\n"
        "mov %[v0], x10\n"
        "mov %[v1], x11\n"
        "mov %[o], x9\n"
        : [v0] "=&r"(v0), [v1] "=&r"(v1), [o] "=&r"(out)
        : [base] "r"(VUART_IFLS)
        : "x9", "x10", "x11", "memory");
    *a = v0;
    *b = v1;
    return out;
}

/* ldp w10, w11, [x9, #4] with x9 = IFLS - 4; no writeback. */
static unsigned long pair_offset_load(unsigned long *a, unsigned long *b)
{
    unsigned long out, v0, v1;

    __asm__ volatile(
        "mov x9, %[base]\n"
        "ldp w10, w11, [x9, #4]\n"
        "mov %[v0], x10\n"
        "mov %[v1], x11\n"
        "mov %[o], x9\n"
        : [v0] "=&r"(v0), [v1] "=&r"(v1), [o] "=&r"(out)
        : [base] "r"(VUART_IFLS - 4)
        : "x9", "x10", "x11", "memory");
    *a = v0;
    *b = v1;
    return out;
}

/* ldpsw x10, x11, [x9], #8 with x9 = IFLS. */
static unsigned long ldpsw_post(unsigned long *a, unsigned long *b)
{
    unsigned long out, v0, v1;

    __asm__ volatile(
        "mov x9, %[base]\n"
        "ldpsw x10, x11, [x9], #8\n"
        "mov %[v0], x10\n"
        "mov %[v1], x11\n"
        "mov %[o], x9\n"
        : [v0] "=&r"(v0), [v1] "=&r"(v1), [o] "=&r"(out)
        : [base] "r"(VUART_IFLS)
        : "x9", "x10", "x11", "memory");
    *a = v0;
    *b = v1;
    return out;
}

void SVM_ENTRY _start(void)
{
    unsigned long base, a, b, v;

    *(volatile unsigned int *)VUART_IFLS = 0x12;

    base = post_store();
    if (base != VUART_IFLS + 4)
        bad("post-store wb");
    svm_puts("SVM: ISV0 post-index store ok\n");

    base = pre_store();
    if (base != VUART_IFLS)
        bad("pre-store wb");
    svm_puts("SVM: ISV0 pre-index store ok\n");

    *(volatile unsigned int *)VUART_IFLS = 0x12;
    base = pair_pre_store();
    if (base != VUART_IFLS || *(volatile unsigned int *)VUART_IFLS != 0x12)
        bad("pair store");
    svm_puts("SVM: ISV0 pair store ok\n");

    base = post_load(&v);
    if (base != VUART_IFLS + 4 || v != 0x12)
        bad("post-load");
    svm_puts("SVM: ISV0 post-index load ok\n");

    base = pair_post_load(&a, &b);
    if (base != VUART_IFLS + 8 || a != 0x12 || b != 0)
        bad("pair load");
    svm_puts("SVM: ISV0 pair load ok\n");

    base = pair_offset_load(&a, &b);
    if (base != VUART_IFLS - 4 || a != 0x12 || b != 0)
        bad("offset pair load");
    svm_puts("SVM: ISV0 offset pair load ok\n");

    *(volatile unsigned int *)VUART_IFLS = 0x80000012U;
    base = ldpsw_post(&a, &b);
    if (base != VUART_IFLS + 8 || a != 0xffffffff80000012UL || b != 0)
        bad("ldpsw");
    svm_puts("SVM: ISV0 ldpsw ok\n");

    svm_puts("SVM: ISV0 done\n");
    svm_done(0);
}
