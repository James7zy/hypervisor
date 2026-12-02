/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-053: the x86 MMIO instruction decoder and emulator, bhyve / ACRN style:
 * feed encodings, check length, width, direction and fields, then run the
 * emulation on a register file and check what it stores or loads.
 */
#include <string.h>
#include "../../hypervisor/arch/x86/common/instr_emul.h"
#include "host_test.h"

int tests_run, tests_failed;

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
#define DF (1ULL << 10)

static struct x86_insn in;
static u64 g[16];

/* Decode `b` (n bytes) in `mode`; the size, and in.len must be `len`. */
static int dec_m(const u8 *b, u32 n, enum x86_cpu_mode mode, bool cs_d, u32 len)
{
    int size = x86_insn_decode(&in, b, n, mode, cs_d);

    TEST_ASSERT(size < 0 || in.len == len);
    return size;
}
#define DEC(len, ...) ({ static const u8 b_[] = { __VA_ARGS__ }; \
                         dec_m(b_, sizeof(b_), X86_MODE_64, false, len); })
#define DEC32(len, ...) ({ static const u8 b_[] = { __VA_ARGS__ }; \
                           dec_m(b_, sizeof(b_), X86_MODE_PROT, true, len); })
#define DEC16(len, ...) ({ static const u8 b_[] = { __VA_ARGS__ }; \
                           dec_m(b_, sizeof(b_), X86_MODE_PROT, false, len); })

static void regs(void)
{
    for (u32 i = 0; i < 16; i++)
        g[i] = 0x1111111111111111ULL * (i + 1);         /* every byte set */
}

/* Emulate a store: the value written. */
static u64 store(u64 rflags)
{
    u64 v = 0xBAD;
    bool rep;

    TEST_ASSERT(x86_insn_writes(&in));
    TEST_ASSERT(x86_insn_emulate(&in, g, rflags, &v, &rep) == 0);
    return v;
}

/* Emulate a load of `v`. */
static void load(u64 v)
{
    bool rep;

    TEST_ASSERT(!x86_insn_writes(&in));
    TEST_ASSERT(x86_insn_emulate(&in, g, 0, &v, &rep) == 0 && !rep);
}

static void test_mov(void)
{
    /* 89 /r: mov %ecx, (%rax) -- 4 bytes, ECX */
    TEST_ASSERT(DEC(2, 0x89, 0x08) == 4);
    regs();
    TEST_ASSERT(store(0) == 0x22222222ULL);
    /* REX.W 89: mov %rcx, (%rax) */
    TEST_ASSERT(DEC(3, 0x48, 0x89, 0x08) == 8);
    TEST_ASSERT(store(0) == 0x2222222222222222ULL);
    /* REX.R: mov %r9d, 8(%rax) -- disp8 */
    TEST_ASSERT(DEC(4, 0x44, 0x89, 0x48, 0x08) == 4 && in.reg == 9 && in.displacement == 8);
    TEST_ASSERT(store(0) == 0xAAAAAAAAULL);
    /* 66 89: mov %cx, (%rax) */
    TEST_ASSERT(DEC(3, 0x66, 0x89, 0x08) == 2);
    TEST_ASSERT(store(0) == 0x2222ULL);

    /* 88 /r: byte stores. reg 4 without REX is %ah, with REX %spl */
    TEST_ASSERT(DEC(2, 0x88, 0x20) == 1);               /* mov %ah, (%rax) */
    g[RAX] = 0x1234ABCDULL;
    TEST_ASSERT(store(0) == 0xAB);
    TEST_ASSERT(DEC(3, 0x40, 0x88, 0x20) == 1);         /* mov %spl, (%rax) */
    g[RSP] = 0x77;
    TEST_ASSERT(store(0) == 0x77);
    TEST_ASSERT(DEC(3, 0x44, 0x88, 0x00) == 1);         /* mov %r8b, (%rax) */
    g[R8] = 0x1FE;
    TEST_ASSERT(store(0) == 0xFE);

    /* 8B /r: loads. 32-bit clears the top, 16-bit keeps it */
    TEST_ASSERT(DEC(2, 0x8B, 0x10) == 4);               /* mov (%rax), %edx */
    regs();
    load(0xCAFEF00DULL);
    TEST_ASSERT(g[RDX] == 0xCAFEF00DULL);
    TEST_ASSERT(DEC(3, 0x66, 0x8B, 0x10) == 2);         /* mov (%rax), %dx */
    regs();
    load(0xBEEF);
    TEST_ASSERT(g[RDX] == 0x333333333333BEEFULL);
    TEST_ASSERT(DEC(3, 0x4C, 0x8B, 0x38) == 8);         /* mov (%rax), %r15 */
    load(0x0102030405060708ULL);
    TEST_ASSERT(g[R15] == 0x0102030405060708ULL);

    /* 8A /r: %ch (no REX) gets bits 15:8, the rest kept; with REX %bpl */
    TEST_ASSERT(DEC(2, 0x8A, 0x28) == 1);               /* mov (%rax), %ch */
    regs();
    load(0x9A);
    TEST_ASSERT(g[RCX] == 0x2222222222229A22ULL);
    TEST_ASSERT(DEC(3, 0x40, 0x8A, 0x28) == 1);         /* mov (%rax), %bpl */
    regs();
    load(0x9A);
    TEST_ASSERT(g[RBP] == 0x666666666666669AULL);

    /* C7 /0: imm32, sign-extended under REX.W */
    TEST_ASSERT(DEC(6, 0xC7, 0x00, 0x78, 0x56, 0x34, 0x12) == 4);
    TEST_ASSERT(store(0) == 0x12345678ULL);
    TEST_ASSERT(DEC(7, 0x48, 0xC7, 0x00, 0x00, 0x00, 0x00, 0x80) == 8);
    TEST_ASSERT(store(0) == 0xFFFFFFFF80000000ULL);
    TEST_ASSERT(DEC(5, 0x66, 0xC7, 0x00, 0x34, 0x12) == 2);   /* imm16 */
    TEST_ASSERT(store(0) == 0x1234);
    /* C6 /0: imm8 */
    TEST_ASSERT(DEC(3, 0xC6, 0x00, 0x80) == 1);
    TEST_ASSERT(store(0) == 0x80);
    /* C6 / C7 with reg != 0 are not MOV */
    TEST_ASSERT(DEC(0, 0xC7, 0x08, 0, 0, 0, 0) < 0);

    /* A1 / A3: moffs, 8 bytes in 64-bit mode, 4 with 67 */
    TEST_ASSERT(DEC(10, 0x48, 0xA1, 8, 7, 6, 5, 4, 3, 2, 1) == 8);
    TEST_ASSERT((u64)in.displacement == 0x0102030405060708ULL);
    regs();
    load(0x55);
    TEST_ASSERT(g[RAX] == 0x55);
    TEST_ASSERT(DEC(6, 0x67, 0xA3, 0x00, 0x00, 0x00, 0xF0) == 4);
    TEST_ASSERT((u64)in.displacement == 0xF0000000ULL);   /* not sign-extended */
    regs();
    TEST_ASSERT(store(0) == 0x11111111ULL);
}

static void test_movx(void)
{
    /* 0F B6: movzbl (%rax), %edx */
    TEST_ASSERT(DEC(3, 0x0F, 0xB6, 0x10) == 1);
    regs();
    load(0xFF);
    TEST_ASSERT(g[RDX] == 0xFF);
    /* 66 0F B6: movzbw -- the top 48 bits kept */
    TEST_ASSERT(DEC(4, 0x66, 0x0F, 0xB6, 0x10) == 1);
    regs();
    load(0xFF);
    TEST_ASSERT(g[RDX] == 0x33333333333300FFULL);
    /* REX.W 0F B7: movzwq (%rax), %rdx */
    TEST_ASSERT(DEC(4, 0x48, 0x0F, 0xB7, 0x10) == 2);
    regs();
    load(0x8001);
    TEST_ASSERT(g[RDX] == 0x8001);
    /* 0F BE: movsbl / movsbq / movsbw */
    TEST_ASSERT(DEC(3, 0x0F, 0xBE, 0x10) == 1);
    regs();
    load(0x80);
    TEST_ASSERT(g[RDX] == 0xFFFFFF80ULL);
    TEST_ASSERT(DEC(4, 0x48, 0x0F, 0xBE, 0x10) == 1);
    load(0x80);
    TEST_ASSERT(g[RDX] == 0xFFFFFFFFFFFFFF80ULL);
    TEST_ASSERT(DEC(4, 0x66, 0x0F, 0xBE, 0x10) == 1);
    regs();
    load(0x7F);
    TEST_ASSERT(g[RDX] == 0x333333333333007FULL);
    /* 0F BF (movsx word) is not ported */
    TEST_ASSERT(DEC(0, 0x0F, 0xBF, 0x10) < 0);
}

static void test_stos(void)
{
    bool rep;
    u64 v;

    /* AB: stosl, DF clear: RDI += 4 */
    TEST_ASSERT(DEC(1, 0xAB) == 4);
    regs();
    TEST_ASSERT(store(0) == 0x11111111ULL);
    TEST_ASSERT(g[RDI] == 0x888888888888888CULL);
    /* REX.W AB, DF set: RDI -= 8 */
    TEST_ASSERT(DEC(2, 0x48, 0xAB) == 8);
    regs();
    TEST_ASSERT(store(DF) == 0x1111111111111111ULL);
    TEST_ASSERT(g[RDI] == 0x8888888888888880ULL);
    /* AA: stosb */
    TEST_ASSERT(DEC(1, 0xAA) == 1);
    regs();
    TEST_ASSERT(store(0) == 0x11);
    TEST_ASSERT(g[RDI] == 0x8888888888888889ULL);

    /* F3 AA: rep stosb, RCX counts down; repeat until it reaches 0 */
    TEST_ASSERT(DEC(2, 0xF3, 0xAA) == 1);
    regs();
    g[RCX] = 2;
    TEST_ASSERT(x86_insn_emulate(&in, g, 0, &v, &rep) == 0 && rep && g[RCX] == 1);
    TEST_ASSERT(x86_insn_emulate(&in, g, 0, &v, &rep) == 0 && !rep && g[RCX] == 0);
    TEST_ASSERT(g[RDI] == 0x888888888888888AULL);
    /* RCX already 0: nothing to store */
    TEST_ASSERT(x86_insn_emulate(&in, g, 0, &v, &rep) != 0);
    /* 67 F3 AB: 32-bit addresses -- ECX / EDI, the tops cleared */
    TEST_ASSERT(DEC(3, 0x67, 0xF3, 0xAB) == 4);
    regs();
    g[RCX] = 0xFFFFFFFF00000003ULL;
    TEST_ASSERT(x86_insn_emulate(&in, g, 0, &v, &rep) == 0 && rep);
    TEST_ASSERT(g[RCX] == 2 && g[RDI] == 0x8888888CULL);
    /* ECX 1 is the last one, whatever RCX's top half says ... */
    g[RCX] = 0xFFFFFFFF00000001ULL;
    TEST_ASSERT(x86_insn_emulate(&in, g, 0, &v, &rep) == 0 && !rep && g[RCX] == 0);
    /* ... and ECX 0 is none */
    g[RCX] = 0xFFFFFFFF00000000ULL;
    TEST_ASSERT(x86_insn_emulate(&in, g, 0, &v, &rep) != 0);
}

static void test_addressing(void)
{
    /* SIB: mov %eax, 0x70(%rbx,%rcx,4) */
    TEST_ASSERT(DEC(4, 0x89, 0x44, 0x8B, 0x70) == 4);
    TEST_ASSERT(in.ss == 2 && in.index == RCX && in.base == RBX && in.displacement == 0x70);
    /* REX.X REX.B: mov %r10, 0x70(%r11,%r9,8) */
    TEST_ASSERT(DEC(5, 0x4F, 0x89, 0x54, 0xCB, 0x70) == 8);
    TEST_ASSERT(in.reg == R10 && in.index == R9 && in.base == R11);
    /* no base: mov 0x3f000078, %edx (SIB base 5, mod 0 -> disp32) */
    TEST_ASSERT(DEC(7, 0x8B, 0x14, 0x25, 0x78, 0x00, 0x00, 0x3F) == 4);
    TEST_ASSERT(in.displacement == 0x3F000078);
    /* the same with REX.B (base 13): still no base, disp32 */
    TEST_ASSERT(DEC(8, 0x41, 0x8B, 0x14, 0x25, 0x78, 0x00, 0x00, 0x3F) == 4);
    TEST_ASSERT(in.displacement == 0x3F000078);
    /* disp32: mov 0xf0(%rbx), %r14 */
    TEST_ASSERT(DEC(7, 0x4C, 0x8B, 0xB3, 0xF0, 0x00, 0x00, 0x00) == 8);
    /* negative disp8 sign-extends */
    TEST_ASSERT(DEC(3, 0x8B, 0x43, 0xF8) == 4 && in.displacement == -8);
    /* RIP-relative: mov 0x10(%rip), %eax */
    TEST_ASSERT(DEC(6, 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00) == 4);
    /* REX.B with mod 0 rm 5: still disp32 (r13 needs mod 1) */
    TEST_ASSERT(DEC(6, 0x41, 0x8B, 0x05, 0, 0, 0) < 0);  /* one byte short */
    TEST_ASSERT(DEC(7, 0x41, 0x8B, 0x05, 0, 0, 0, 0) == 4);
    /* segment override and the most prefixes allowed */
    TEST_ASSERT(DEC(3, 0x65, 0x8B, 0x00) == 4);
    TEST_ASSERT(DEC(6, 0x2E, 0x3E, 0x26, 0x66, 0x8B, 0x00) == 2);
}

static void test_modes(void)
{
    /* 32-bit protected mode: no REX (0x48 is not a prefix), 32 by default */
    TEST_ASSERT(DEC32(2, 0x89, 0x08) == 4);
    TEST_ASSERT(DEC32(3, 0x66, 0x89, 0x08) == 2);
    TEST_ASSERT(DEC32(0, 0x48, 0x89, 0x08) < 0);
    TEST_ASSERT(DEC32(5, 0xA1, 0x00, 0x10, 0x00, 0x00) == 4);   /* moffs32 */
    TEST_ASSERT(DEC32(6, 0xC7, 0x05, 0, 0x10, 0, 0) < 0);       /* imm missing */
    TEST_ASSERT(DEC32(10, 0xC7, 0x05, 0, 0x10, 0, 0, 1, 2, 3, 4) == 4);
    /* 16-bit code segment: 16 by default, 66 makes it 32; 16-bit ModRM
     * addressing is refused, 67 (32-bit addresses) is fine */
    TEST_ASSERT(DEC16(0, 0x89, 0x08) < 0);
    TEST_ASSERT(DEC16(4, 0x67, 0x66, 0x89, 0x08) == 4);
    TEST_ASSERT(DEC16(3, 0x67, 0x89, 0x08) == 2);
    TEST_ASSERT(DEC16(3, 0xA1, 0x00, 0x10) == 2);                /* moffs16 */
    TEST_ASSERT(DEC32(0, 0x67, 0x89, 0x08) < 0);                 /* 16-bit addresses */
    /* real mode: no ModRM forms */
    static const u8 b[] = { 0x89, 0x08 };
    TEST_ASSERT(x86_insn_decode(&in, b, 2, X86_MODE_REAL, false) < 0);
}

static void test_refused(void)
{
    TEST_ASSERT(DEC(0, 0x89, 0xC8) < 0);                /* mod 3: no memory */
    TEST_ASSERT(DEC(0, 0x83, 0x00, 0x01) < 0);          /* add $1, (%rax) */
    TEST_ASSERT(DEC(0, 0x01, 0x08) < 0);                /* add */
    TEST_ASSERT(DEC(0, 0xA4) < 0);                      /* movsb */
    TEST_ASSERT(DEC(0, 0x87, 0x08) < 0);                /* xchg */
    TEST_ASSERT(DEC(0, 0xA0, 0, 0, 0, 0, 0, 0, 0, 0) < 0);   /* mov moffs8, %al: not in ACRN */
    TEST_ASSERT(DEC(0, 0xA2, 0, 0, 0, 0, 0, 0, 0, 0) < 0);
    TEST_ASSERT(DEC(0, 0xA5) < 0);                      /* movsl */
    TEST_ASSERT(DEC(0, 0xF3, 0x89, 0x08) < 0);          /* REP on a MOV */
    TEST_ASSERT(DEC(0, 0x66, 0x66, 0x66, 0x66, 0x66, 0x89, 0x08) < 0);  /* 5 prefixes */
    TEST_ASSERT(DEC(0, 0x89) < 0);                      /* no ModRM */
    TEST_ASSERT(DEC(0, 0x48) < 0);                      /* REX alone */
    TEST_ASSERT(DEC(0, 0x0F) < 0);
    static const u8 b[] = { 0x89, 0x08 };
    TEST_ASSERT(x86_insn_decode(&in, b, 0, X86_MODE_64, false) < 0);
    /* Never reads past n, nor past 15 bytes */
    static const u8 lng[16] = { 0x66, 0x67, 0x2E, 0x3E, 0x48, 0xC7, 0x84, 0x24,
                                1, 2, 3, 4, 5, 6, 7, 8 };
    TEST_ASSERT(x86_insn_decode(&in, lng, 15, X86_MODE_64, false) < 0);   /* 16 needed */
    TEST_ASSERT(x86_insn_decode(&in, lng, 16, X86_MODE_64, false) < 0);
    TEST_ASSERT(x86_insn_decode(&in, lng + 2, 14, X86_MODE_64, false) == 8 && in.len == 14);
}

int main(void)
{
    test_mov();
    test_movx();
    test_stos();
    test_addressing();
    test_modes();
    test_refused();
    printf("instr_emul %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
