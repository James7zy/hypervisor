/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "mmio_isv0_mmu" (H-176, HV-023a verification gap): run the ISV=0
 * non-identity fetch path with the guest Stage-1 MMU on.
 *
 * The guest builds a 4 KB-granule Stage-1 table with three 1 GB blocks:
 *   VA 0x00000000 -> IPA 0x00000000  Device      (svm_puts reaches the vuart)
 *   VA 0x40000000 -> IPA 0x40000000  Normal exec (code + stack, identity)
 *   VA 0x80000000 -> IPA 0x00000000  Device      (the VA != IPA window)
 * It then turns the MMU on and accesses the vuart IFLS through VA 0x89000034,
 * which Stage-1 maps to IPA 0x09000034. The vuart is unmapped in Stage-2, so
 * the access faults to EL2 with ISV=0 and the hypervisor must fetch+decode the
 * post-index instruction, dispatch at the IPA and write the base register
 * back. A failure parks the vCPU, so the expected lines stop appearing.
 */
#include "../svm_lib.h"

#define VUART_IFLS_VA 0x89000034UL   /* VA of vuart IFLS via the Device block */

/* VMSAv8-64 L1 block descriptor fields (same encoding as EL2's el2_mmu.c). */
#define S1_BLOCK        0x1ULL
#define S1_ATTRIDX(i)   ((u64)(i) << 2)
#define S1_AF           (1ULL << 10)
#define S1_SH_ISH       (3ULL << 8)
#define S1_SH_OSH       (2ULL << 8)
#define S1_XN           (1ULL << 54)

/* MAIR_EL1: index 0 Device-nGnRE, index 1 Normal WB RA/WA. */
#define MAIR_EL1_VALUE  (0x04ULL | (0xFFULL << 8))
/* TCR_EL1 (non-VHE): T0SZ=25, IRGN0/ORGN0=WBWA, SH0=ISH, TG0=4K, IPS=40-bit,
 * EPD1 (disable TTBR1 walk — we only use TTBR0). */
#define TCR_EL1_VALUE   (25ULL | (1ULL << 8) | (1ULL << 10) | (3ULL << 12) | \
                         (2ULL << 32) | (1ULL << 23))

static u64 l1_table[512] __attribute__((aligned(4096)));

static void build_page_tables(void)
{
    /* VA 0x00000000 -> IPA 0x00000000, Device: svm_puts still reaches the
     * vuart (UART_BASE 0x09000000) after the MMU is on. */
    l1_table[0] = 0x00000000ULL | S1_BLOCK | S1_ATTRIDX(0) | S1_AF |
                  S1_SH_OSH | S1_XN;
    /* VA 0x40000000 -> IPA 0x40000000, Normal, executable: code + stack. */
    l1_table[1] = 0x40000000ULL | S1_BLOCK | S1_ATTRIDX(1) | S1_AF |
                  S1_SH_ISH;
    /* VA 0x80000000 -> IPA 0x00000000, Device: the non-identity window under
     * test (VA 0x89000034 -> IPA 0x09000034). */
    l1_table[2] = 0x00000000ULL | S1_BLOCK | S1_ATTRIDX(0) | S1_AF |
                  S1_SH_OSH | S1_XN;
    /* l1_table[3..511] stays 0: invalid. */
}

static void mmu_enable(void)
{
    __asm__ volatile(
        "msr mair_el1, %0\n"
        "msr tcr_el1,  %1\n"
        "msr ttbr0_el1, %2\n"
        "isb\n"
        "tlbi vmalle1\n"
        "dsb nsh\n"
        "isb\n"
        :
        : "r"((u64)MAIR_EL1_VALUE), "r"((u64)TCR_EL1_VALUE),
          "r"((u64)(uintptr_t)l1_table)
        : "memory");

    u64 sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= 1ULL;   /* SCTLR_EL1.M */
    __asm__ volatile("msr sctlr_el1, %0\nisb\n" :: "r"(sctlr) : "memory");
}

static void bad(const char *what)
{
    svm_puts("SVM: ISV0 MMU BAD ");
    svm_puts(what);
    svm_puts("\n");
    svm_done(1);
}

/* str w0, [x9], #4 with x9 = VUART_IFLS_VA; returns the written-back base. */
static unsigned long post_store(void)
{
    unsigned long out;

    __asm__ volatile(
        "mov x9, %[b]\n"
        "mov w0, #0x12\n"
        "str w0, [x9], #4\n"
        "mov %[o], x9\n"
        : [o] "=r"(out)
        : [b] "r"(VUART_IFLS_VA)
        : "x0", "x9", "memory");
    return out;
}

/* ldr w10, [x9], #4 with x9 = VUART_IFLS_VA. */
static unsigned long post_load(unsigned long *val)
{
    unsigned long out, v;

    __asm__ volatile(
        "mov x9, %[b]\n"
        "ldr w10, [x9], #4\n"
        "mov %[v], x10\n"
        "mov %[o], x9\n"
        : [v] "=&r"(v), [o] "=&r"(out)
        : [b] "r"(VUART_IFLS_VA)
        : "x9", "x10", "memory");
    *val = v;
    return out;
}

void SVM_ENTRY _start(void)
{
    unsigned long base, v, sctlr;

    build_page_tables();
    mmu_enable();

    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    if (!(sctlr & 1ULL)) {
        svm_puts("SVM: ISV0 MMU NOT ON\n");
        svm_done(1);
    }
    svm_puts("SVM: ISV0 MMU on\n");

    base = post_store();
    if (base != VUART_IFLS_VA + 4)
        bad("mmu post-store wb");
    svm_puts("SVM: ISV0 mmu post-index store ok\n");

    base = post_load(&v);
    if (base != VUART_IFLS_VA + 4 || v != 0x12)
        bad("mmu post-load");
    svm_puts("SVM: ISV0 mmu post-index load ok\n");

    svm_puts("SVM: ISV0 mmu done\n");
    svm_done(0);
}
