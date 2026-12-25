/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "undef": a trapped system register the guest is told it does
 * not have takes an Undefined Instruction exception at its own EL1, as on
 * a CPU without it. PMCR_EL0 (MDCR_EL2.TPM traps it; the ID filter hides
 * the PMU) is the register, cortex-a72 the CPU.
 *
 *  1. read from EL1h: the Current EL SPx sync vector (VBAR+0x200), ESR EC 0
 *     with IL set, ELR at the mrs, SPSR the PSTATE before it (here Z set,
 *     IRQs masked), and DAIF all masked in the handler.
 *  2. write from EL1t (SP_EL0): the Current EL SP0 vector (VBAR+0x000).
 *  3. a debug register vdebug does not shadow (DBGCLAIMCLR_EL1) still reads
 *     zero, no exception: the debug space exists on every CPU.
 *
 * An access nothing backs (IPA 0x80000000: past the RAM window, no device)
 * takes a synchronous external abort at the guest's EL1, as on a bus with
 * nothing there, and the vCPU runs on:
 *  4. a load: the SPx sync vector, ESR EC 0x25 with IL set, DFSC 0x10 and
 *     WnR clear, FAR_EL1 the address, ELR_EL1 at the ldr;
 *  5. a store: the same with WnR set;
 *  6. a branch there: EC 0x21, IFSC 0x10, FAR_EL1 and ELR_EL1 the address
 *     (the handler returns to the link register);
 *  7. a load past the 39-bit IPA space (0x8000000000, inside cortex-a72's
 *     44-bit PARange): Stage-2 reports a level 0 translation fault, and the
 *     guest takes the same abort.
 *
 * Its EL0 runs AArch32 code (cortex-a72 has AArch32 at EL0), whose exits
 * EL2 takes like any other; each run ends in an SVC (or an exception) at
 * EL1's Lower EL AArch32 sync vector (VBAR+0x600):
 *  8. a 16-bit T32 load from the vUART (ESR IL clear): EL2 steps over 2
 *     bytes, so the next instruction runs;
 *  9. a 32-bit T32 load in an ITE EQ block, Z set: EL2 steps over it and
 *     advances ITSTATE, so the else instruction is skipped and the block
 *     ends at it;
 * 10. an A32 LDM from the vUART (ISV clear; its word is also an A64
 *     LDRSW post-index from the same address): not decoded as A64, the
 *     program takes the synchronous external abort, its registers intact;
 * 11. an A32 MRCNE of DBGDRAR, Z set: condition-failed, a no-op (QEMU
 *     never traps one; a CPU that does, EL2 steps over it);
 * 12. A32 and T32 MRCs of the IMPLEMENTATION DEFINED CP15 space (CRn
 *     9-11): HCR_EL2.TIDCP may trap them to EL2 from EL0 (EC 0x03; QEMU
 *     does not without FEAT_TIDCP1), which then gives the same result the
 *     CPU does: an Undefined Instruction exception at EL1 if the condition
 *     passes (also in an IT block), a no-op if not;
 * 13. an A32 MRC of DBGDRAR (MDSCR_EL1.TDCC clear, so MDCR_EL2.TDRA traps
 *     it, EC 0x05): EL2 emulates no AArch32 register, so the program takes
 *     an Undefined Instruction exception at EL1.
 *
 * Back at EL1, an emulated access carries its own width, on the vUART's
 * IBRD (EL2 keeps all 32 bits a store gives it):
 * 14. with 0x8180 in it, LDRB/LDRH read 0x80/0x8180 and LDRSB/LDRSH sign-
 *     extend into a W or an X register;
 * 15. with 0x80000001 in it, LDRSW sign-extends into an X register;
 * 16. STRB/STRH of an X register (also as a writeback form, ISV clear)
 *     store only the access's bytes.
 */
#include "../svm_lib.h"

volatile unsigned long ud_hits[2], ud_esr, ud_elr, ud_spsr, ud_daif, ud_far;
volatile unsigned long a32_hits, a32_esr, a32_elr, a32_spsr, a32_far;
unsigned long a32_ctx[14];                       /* x19..x30, sp, the r[] */
/* r0-r3 in and out. Volatile: word stores, as CPACR_EL1 leaves FP off. */
static volatile unsigned int r[4];
static volatile unsigned char sp0_stack[0x1000] __attribute__((aligned(16)));

__asm__(
    "   .section .text.udvec, \"ax\"\n"
    "   .align 11\n"
    "ud_vectors:\n"
    "   .align 7\n   mov x9, #0\n   b ud_sync\n"      /* 0x000 SP0 Sync */
    "   .rept 3\n   .align 7\n   b .\n   .endr\n"
    "   .align 7\n   mov x9, #1\n   b ud_sync\n"      /* 0x200 SPx Sync */
    "   .rept 7\n   .align 7\n   b .\n   .endr\n"
    "   .align 7\n   b a32_sync\n"                    /* 0x600 Lower AArch32 Sync */
    "   .rept 3\n   .align 7\n   b .\n   .endr\n"
    "   .text\n"
    "ud_sync:\n"                                      /* x9, x10, x11 scratch */
    "   adrp x10, ud_hits\n   add x10, x10, :lo12:ud_hits\n"
    "   ldr x11, [x10, x9, lsl #3]\n   add x11, x11, #1\n   str x11, [x10, x9, lsl #3]\n"
    "   mrs x11, esr_el1\n   adrp x10, ud_esr\n   str x11, [x10, :lo12:ud_esr]\n"
    "   mrs x11, elr_el1\n   adrp x10, ud_elr\n   str x11, [x10, :lo12:ud_elr]\n"
    "   mrs x11, spsr_el1\n  adrp x10, ud_spsr\n  str x11, [x10, :lo12:ud_spsr]\n"
    "   mrs x11, daif\n      adrp x10, ud_daif\n  str x11, [x10, :lo12:ud_daif]\n"
    "   mrs x11, far_el1\n   adrp x10, ud_far\n   str x11, [x10, :lo12:ud_far]\n"
    "   mrs x11, esr_el1\n   lsr x11, x11, #26\n  cmp x11, #0x21\n   b.ne 1f\n"
    "   msr elr_el1, x30\n   eret\n"                /* an instruction abort: back to the caller */
    "1: mrs x11, elr_el1\n   add x11, x11, #4\n   msr elr_el1, x11\n"
    "   eret\n"
    /* a32_run(pc, spsr, r): erets to EL0 at pc with r[0..3] in r0-r3; the
     * EL0 exception at VBAR+0x600 writes r0-r3 back and returns from it. */
    "   .globl a32_run\n"
    "a32_run:\n"
    "   adrp x9, a32_ctx\n   add x9, x9, :lo12:a32_ctx\n"
    "   stp x19, x20, [x9, #0]\n   stp x21, x22, [x9, #16]\n"
    "   stp x23, x24, [x9, #32]\n  stp x25, x26, [x9, #48]\n"
    "   stp x27, x28, [x9, #64]\n  stp x29, x30, [x9, #80]\n"
    "   mov x10, sp\n   stp x10, x2, [x9, #96]\n"
    "   msr elr_el1, x0\n   msr spsr_el1, x1\n"
    "   ldp w0, w1, [x2]\n   ldp w2, w3, [x2, #8]\n"
    "   eret\n"
    "a32_sync:\n"                     /* the upper halves are UNKNOWN: w0-w3 */
    "   adrp x9, a32_ctx\n   add x9, x9, :lo12:a32_ctx\n"
    "   ldr x10, [x9, #104]\n   stp w0, w1, [x10]\n   stp w2, w3, [x10, #8]\n"
    "   adrp x10, a32_hits\n   ldr x11, [x10, :lo12:a32_hits]\n   add x11, x11, #1\n"
    "   str x11, [x10, :lo12:a32_hits]\n"
    "   mrs x11, esr_el1\n   adrp x10, a32_esr\n   str x11, [x10, :lo12:a32_esr]\n"
    "   mrs x11, elr_el1\n   adrp x10, a32_elr\n   str x11, [x10, :lo12:a32_elr]\n"
    "   mrs x11, spsr_el1\n  adrp x10, a32_spsr\n  str x11, [x10, :lo12:a32_spsr]\n"
    "   mrs x11, far_el1\n   adrp x10, a32_far\n   str x11, [x10, :lo12:a32_far]\n"
    "   ldp x19, x20, [x9, #0]\n   ldp x21, x22, [x9, #16]\n"
    "   ldp x23, x24, [x9, #32]\n  ldp x25, x26, [x9, #48]\n"
    "   ldp x27, x28, [x9, #64]\n  ldp x29, x30, [x9, #80]\n"
    "   ldr x10, [x9, #96]\n   mov sp, x10\n"
    "   ret\n"
    /* The EL0 programs, hand-assembled (an A64 toolchain has no A32/T32). */
    "   .balign 4\n"
    "a32_mrc_ne:\n"
    "   .inst 0x1e111e10\n"           /* mrcne p14, 0, r1, c1, c0, 0     */
    "   .inst 0xef000000\n"           /* svc   #0                        */
    "a32_ldm:\n"
    "   .inst 0xb8900422\n"           /* ldmialt r0, {r1, r5, r10}       */
    "   .inst 0xef000000\n"           /* svc   #0                        */
    "a32_mrc:\n"
    "   .inst 0xee111e10\n"           /* mrc   p14, 0, r1, c1, c0, 0     */
    "   .inst 0xef000000\n"           /* svc   #0                        */
    "a32_impdef:\n"
    "   .inst 0xee191f10\n"           /* mrc   p15, 0, r1, c9, c0, 0     */
    "   .inst 0xef000000\n"           /* svc   #0                        */
    "a32_impdef_ne:\n"
    "   .inst 0x1e3b1f50\n"           /* mrcne p15, 1, r1, c11, c0, 2    */
    "   .inst 0xef000000\n"           /* svc   #0                        */
    "t32_ldr16:\n"
    "   .hword 0x6981\n"              /* ldr   r1, [r0, #24]             */
    "   .hword 0x2201\n"              /* movs  r2, #1                    */
    "   .hword 0xdf00\n"              /* svc   #0                        */
    "t32_it:\n"
    "   .hword 0xbf0c\n"              /* ite   eq                        */
    "   .hword 0xf8d0, 0x1018\n"      /* ldreq.w r1, [r0, #24]           */
    "   .hword 0x2202\n"              /* movne r2, #2                    */
    "   .hword 0xdf00\n"              /* svc   #0                        */
    "   .hword 0xdf01\n"              /* svc   #1: ITSTATE left stale    */
    "t32_impdef:\n"
    "   .hword 0xbf08\n"              /* it    eq                        */
    "   .hword 0xee1a, 0x1f10\n"      /* mrceq p15, 0, r1, c10, c0, 0    */
    "   .hword 0xdf00\n"              /* svc   #0                        */
    "   .balign 4\n");
extern char ud_vectors[], a32_mrc_ne[], a32_ldm[], a32_mrc[], t32_ldr16[], t32_it[];
extern char a32_impdef[], a32_impdef_ne[], t32_impdef[];
void a32_run(const void *pc, unsigned long spsr, volatile unsigned int *r);

#define VUART     0x09000000UL     /* the vUART (svm_lib.c's UART_BASE) */
#define UARTFR    (VUART + 0x18UL) /* its flag register */
#define UARTIBRD  (VUART + 0x24UL) /* a register that keeps what is stored */
#define A32_USR   0x1D0UL          /* AArch32 User, A/I/F masked */
#define T32_USR   0x1F0UL
#define PSR_N     (1UL << 31)
#define PSR_Z     (1UL << 30)
#define SVC32(il, imm) ((0x11UL << 26) | ((il) << 25) | (imm))

static void check(int cond, const char *what)
{
    svm_puts(cond ? what : "UNDEF: CHECK FAILED\n");
}

void SVM_ENTRY _start(void)
{
    unsigned long at, at2, val = 0x55UL;

    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(ud_vectors));

    /* 1. EL1h read, Z set and IRQs masked going in */
    __asm__ volatile("msr daifclr, #8\n\tmsr daifset, #2\n\t"
                     "cmp xzr, xzr\n\t"                 /* Z = 1 */
                     "adr %0, 1f\n"
                     "1:\tmrs %1, pmcr_el0"
                     : "=&r"(at), "+r"(val) :: "x9", "x10", "x11", "cc", "memory");
    check(ud_hits[1] == 1UL && ud_hits[0] == 0UL,
          "UNDEF: EL1h read took the SPx sync vector\n");
    check(ud_esr == (1UL << 25), "UNDEF: ESR_EL1 EC 0 (unknown), IL set, ISS 0\n");
    check(ud_elr == at, "UNDEF: ELR_EL1 at the mrs\n");
    check((ud_spsr & 0x1FUL) == 0x5UL && (ud_spsr & (1UL << 30)) != 0UL &&
          (ud_spsr & 0x80UL) != 0UL && (ud_spsr & 0x200UL) == 0UL,
          "UNDEF: SPSR_EL1 the PSTATE before (EL1h, Z, I masked, D clear)\n");
    check(ud_daif == 0x3C0UL, "UNDEF: handler runs with DAIF masked\n");
    check(val == 0x55UL, "UNDEF: the destination register is untouched\n");

    /* 2. EL1t write */
    __asm__ volatile("msr sp_el0, %1\n\t"
                     "msr spsel, #0\n\t"
                     "adr %0, 2f\n"
                     "2:\tmsr pmcr_el0, xzr\n\t"
                     "msr spsel, #1"
                     : "=&r"(at2) : "r"(sp0_stack + sizeof(sp0_stack))
                     : "x9", "x10", "x11", "memory");
    check(ud_hits[0] == 1UL && ud_hits[1] == 1UL,
          "UNDEF: EL1t write took the SP0 sync vector\n");
    check((ud_spsr & 0x1FUL) == 0x4UL && ud_elr == at2 && ud_esr == (1UL << 25),
          "UNDEF: SPSR_EL1 says EL1t, ELR_EL1 at the msr, ESR_EL1 EC 0\n");

    /* 3. the debug space reads zero */
    val = 0x55UL;
    __asm__ volatile("mrs %0, S2_0_C7_C9_6" : "+r"(val) :: "x9", "x10", "x11", "memory");
    check(val == 0UL && ud_hits[0] == 1UL && ud_hits[1] == 1UL,
          "UNDEF: DBGCLAIMCLR_EL1 reads 0, no exception\n");

    /* 4. a load nothing backs */
    __asm__ volatile("adr %0, 4f\n"
                     "4:\tldr %1, [%2]"
                     : "=&r"(at), "=&r"(val) : "r"(0x80000000UL)
                     : "x9", "x10", "x11", "memory");
    check(ud_hits[1] == 2UL && ud_hits[0] == 1UL, "SEA: a load took the SPx sync vector\n");
    check(ud_esr == 0x96000010UL, "SEA: ESR_EL1 EC 0x25, IL set, DFSC 0x10, WnR clear\n");
    check(ud_far == 0x80000000UL && ud_elr == at, "SEA: FAR_EL1 the address, ELR_EL1 at the ldr\n");
    check((ud_spsr & 0x1FUL) == 0x5UL && ud_daif == 0x3C0UL,
          "SEA: SPSR_EL1 says EL1h, the handler runs with DAIF masked\n");

    /* 5. a store */
    __asm__ volatile("adr %0, 5f\n"
                     "5:\tstr xzr, [%1]"
                     : "=&r"(at) : "r"(0x80000008UL) : "x9", "x10", "x11", "memory");
    check(ud_hits[1] == 3UL && ud_esr == 0x96000050UL && ud_far == 0x80000008UL &&
          ud_elr == at, "SEA: a store: WnR set, FAR_EL1 the address, ELR_EL1 at the str\n");

    /* 6. an instruction fetch */
    __asm__ volatile("blr %0" :: "r"(0x80000000UL) : "x9", "x10", "x11", "x30", "memory");
    check(ud_hits[1] == 4UL && ud_esr == 0x86000010UL && ud_far == 0x80000000UL &&
          ud_elr == 0x80000000UL, "SEA: a fetch: EC 0x21, IFSC 0x10, FAR_EL1 = ELR_EL1 = the address\n");

    /* 7. past the IPA space */
    __asm__ volatile("adr %0, 7f\n"
                     "7:\tldr %1, [%2]"
                     : "=&r"(at), "=&r"(val) : "r"(0x8000000000UL)
                     : "x9", "x10", "x11", "memory");
    check(ud_hits[1] == 5UL && ud_esr == 0x96000010UL && ud_far == 0x8000000000UL && ud_elr == at,
          "SEA: a load past the IPA space: DFSC 0x10, FAR_EL1 the address, ELR_EL1 at the ldr\n");

    /* 8. a 16-bit T32 load */
    r[0] = (unsigned int)UARTFR; r[1] = 0x55U; r[2] = 0U;
    a32_run(t32_ldr16, T32_USR, r);
    check(a32_hits == 1UL && a32_esr == SVC32(0UL, 0UL) && a32_elr == (unsigned long)t32_ldr16 + 6UL,
          "T32: a 16-bit load: back at EL1 by the SVC past it\n");
    check(r[2] == 1U, "T32: a 16-bit load: EL2 stepped 2 bytes, the next instruction ran\n");

    /* 9. a 32-bit T32 load in an IT block */
    r[0] = (unsigned int)UARTFR; r[2] = 0U;
    a32_run(t32_it, T32_USR | PSR_Z, r);
    check(a32_hits == 2UL && a32_esr == SVC32(0UL, 0UL) && a32_elr == (unsigned long)t32_it + 10UL &&
          r[2] == 0U, "T32: a load in an ITE block: ITSTATE advanced, the else slot skipped\n");

    /* 10. an A32 LDM (ISV=0) */
    r[0] = r[1] = (unsigned int)UARTFR; r[2] = 0U;
    a32_run(a32_ldm, A32_USR | PSR_N, r);
    check(a32_hits == 3UL && a32_esr == 0x92000010UL && a32_elr == (unsigned long)a32_ldm &&
          a32_far == UARTFR, "A32: an LDM to MMIO: SEA, EC 0x24, ELR_EL1 at it, FAR_EL1 the address\n");
    check(r[0] == (unsigned int)UARTFR && r[1] == (unsigned int)UARTFR && r[2] == 0U,
          "A32: an LDM to MMIO: not run as an A64 load, registers intact\n");

    /* 11. a condition-failed MRC */
    r[1] = 0x55U;
    a32_run(a32_mrc_ne, A32_USR | PSR_Z, r);
    check(a32_hits == 4UL && a32_esr == SVC32(1UL, 0UL) && r[1] == 0x55U &&
          a32_elr == (unsigned long)a32_mrc_ne + 8UL, "A32: a condition-failed MRC is a no-op\n");

    /* 12. the IMPDEF CP15 space, A32 then T32 */
    a32_run(a32_impdef, A32_USR, r);
    check(a32_hits == 5UL && a32_esr == (1UL << 25) && a32_elr == (unsigned long)a32_impdef &&
          a32_spsr == A32_USR && r[1] == 0x55U,
          "A32: an IMPDEF CP15 MRC: UNDEF at EL1, EC 0, IL set, ELR_EL1 at it\n");
    a32_run(a32_impdef_ne, A32_USR | PSR_Z, r);
    check(a32_hits == 6UL && a32_esr == SVC32(1UL, 0UL) && r[1] == 0x55U &&
          a32_elr == (unsigned long)a32_impdef_ne + 8UL,
          "A32: a condition-failed IMPDEF CP15 MRC is a no-op\n");
    a32_run(t32_impdef, T32_USR, r);
    check(a32_hits == 7UL && a32_esr == SVC32(0UL, 0UL) && r[1] == 0x55U &&
          a32_elr == (unsigned long)t32_impdef + 8UL,
          "T32: an IMPDEF CP15 MRC failing its IT condition is a no-op\n");
    a32_run(t32_impdef, T32_USR | PSR_Z, r);
    check(a32_hits == 8UL && a32_esr == (1UL << 25) && r[1] == 0x55U &&
          a32_elr == (unsigned long)t32_impdef + 2UL && (a32_spsr & (1UL << 5)) != 0UL,
          "T32: an IMPDEF CP15 MRC in an IT block: UNDEF at EL1, IL set, ELR_EL1 at it, T set\n");

    /* 13. a trapped MRC EL2 does not emulate: last, as develop parks here */
    a32_run(a32_mrc, A32_USR, r);
    check(a32_hits == 9UL && a32_esr == (1UL << 25) && a32_elr == (unsigned long)a32_mrc &&
          a32_spsr == A32_USR && r[1] == 0x55U,
          "A32: a trapped MRC: UNDEF at EL1, EC 0, IL set, ELR_EL1 at it, SPSR_EL1 AArch32 User\n");

    /* 14. narrow loads */
    unsigned long v[6], ibrd = UARTIBRD, x1 = 0xAAAABBBBCCCC1234UL;

    for (int i = 0; i < 6; i++)
        v[i] = 0x5555UL;
    __asm__ volatile("str   %w1, [%0]" :: "r"(ibrd), "r"(0x8180UL) : "memory");
    __asm__ volatile("ldrb  %w0, [%1]" : "+r"(v[0]) : "r"(ibrd) : "memory");
    __asm__ volatile("ldrh  %w0, [%1]" : "+r"(v[1]) : "r"(ibrd) : "memory");
    __asm__ volatile("ldrsb %w0, [%1]" : "+r"(v[2]) : "r"(ibrd) : "memory");
    __asm__ volatile("ldrsb %x0, [%1]" : "+r"(v[3]) : "r"(ibrd) : "memory");
    __asm__ volatile("ldrsh %w0, [%1]" : "+r"(v[4]) : "r"(ibrd) : "memory");
    __asm__ volatile("ldrsh %x0, [%1]" : "+r"(v[5]) : "r"(ibrd) : "memory");
    check(v[0] == 0x80UL && v[1] == 0x8180UL, "WIDTH: LDRB/LDRH read the access's bytes\n");
    check(v[2] == 0xFFFFFF80UL && v[3] == 0xFFFFFFFFFFFFFF80UL,
          "WIDTH: LDRSB sign-extends into W and X\n");
    check(v[4] == 0xFFFF8180UL && v[5] == 0xFFFFFFFFFFFF8180UL,
          "WIDTH: LDRSH sign-extends into W and X\n");

    /* 15. LDRSW */
    v[0] = 0x5555UL;
    __asm__ volatile("str   %w1, [%0]" :: "r"(ibrd), "r"(0x80000001UL) : "memory");
    __asm__ volatile("ldrsw %x0, [%1]" : "+r"(v[0]) : "r"(ibrd) : "memory");
    check(v[0] == 0xFFFFFFFF80000001UL, "WIDTH: LDRSW sign-extends into X\n");

    /* 16. narrow stores, read back whole */
    __asm__ volatile("strb  %w1, [%0]" :: "r"(ibrd), "r"(x1) : "memory");
    __asm__ volatile("ldr   %w0, [%1]" : "=r"(v[0]) : "r"(ibrd) : "memory");
    __asm__ volatile("strh  %w1, [%0]" :: "r"(ibrd), "r"(x1) : "memory");
    __asm__ volatile("ldr   %w0, [%1]" : "=r"(v[1]) : "r"(ibrd) : "memory");
    __asm__ volatile("strb  %w1, [%0], #0" : "+r"(ibrd) : "r"(x1 + 1UL) : "memory");
    __asm__ volatile("ldr   %w0, [%1]" : "=r"(v[2]) : "r"(ibrd) : "memory");
    check(v[0] == 0x34UL && v[1] == 0x1234UL, "WIDTH: STRB/STRH store the access's bytes\n");
    check(v[2] == 0x35UL, "WIDTH: a writeback STRB (ISV clear) stores one byte\n");
    svm_done(0);
}
