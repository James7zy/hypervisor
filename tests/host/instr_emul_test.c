/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-053: the x86 MMIO instruction decoder and emulator, bhyve / ACRN style:
 * feed encodings, check length, width, direction and fields, then run the
 * emulation on a register file and check what it stores or loads.
 * HV-024/x86: SUB, CMP, AND, OR, TEST, Group 1, BT, XCHG, MOVS (and STOS)
 * are held against the host CPU itself: the same bytes run on plain memory
 * (run_insn) and through the emulator, over operand tables with the carry,
 * overflow, zero and sign edges at every size; registers, memory and the
 * flags the SDM defines must agree.
 */
#define _GNU_SOURCE                                     /* MAP_32BIT */
#include <string.h>
#include <sys/mman.h>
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

    TEST_ASSERT(x86_insn_writes(&in) && !x86_insn_reads(&in));
    TEST_ASSERT(x86_insn_emulate(&in, g, &rflags, &v, &rep) == 0);
    return v;
}

/* Emulate a load of `v`. */
static void load(u64 v)
{
    bool rep;
    u64 fl = 0;

    TEST_ASSERT(!x86_insn_writes(&in) && x86_insn_reads(&in));
    TEST_ASSERT(x86_insn_emulate(&in, g, &fl, &v, &rep) == 0 && !rep && fl == 0);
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
    u64 v, fl = 0;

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
    TEST_ASSERT(x86_insn_emulate(&in, g, &fl, &v, &rep) == 0 && rep && g[RCX] == 1);
    TEST_ASSERT(x86_insn_emulate(&in, g, &fl, &v, &rep) == 0 && !rep && g[RCX] == 0);
    TEST_ASSERT(g[RDI] == 0x888888888888888AULL);
    /* RCX already 0: nothing to store */
    TEST_ASSERT(x86_insn_emulate(&in, g, &fl, &v, &rep) != 0);
    /* 67 F3 AB: 32-bit addresses -- ECX / EDI, the tops cleared */
    TEST_ASSERT(DEC(3, 0x67, 0xF3, 0xAB) == 4);
    regs();
    g[RCX] = 0xFFFFFFFF00000003ULL;
    TEST_ASSERT(x86_insn_emulate(&in, g, &fl, &v, &rep) == 0 && rep);
    TEST_ASSERT(g[RCX] == 2 && g[RDI] == 0x8888888CULL);
    /* ECX 1 is the last one, whatever RCX's top half says ... */
    g[RCX] = 0xFFFFFFFF00000001ULL;
    TEST_ASSERT(x86_insn_emulate(&in, g, &fl, &v, &rep) == 0 && !rep && g[RCX] == 0);
    /* ... and ECX 0 is none */
    g[RCX] = 0xFFFFFFFF00000000ULL;
    TEST_ASSERT(x86_insn_emulate(&in, g, &fl, &v, &rep) != 0);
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
    /* Group 1 beyond ACRN's OR / AND / CMP, Group 8 beyond BT */
    for (u8 r = 0; r < 8; r++) {
        const u8 b[] = { 0x83, (u8)(r << 3), 1 }, bt[] = { 0x0F, 0xBA, (u8)(r << 3), 1 };
        bool ok = r == 1 || r == 4 || r == 7;

        TEST_ASSERT((x86_insn_decode(&in, b, 3, X86_MODE_64, false) > 0) == ok);
        TEST_ASSERT((x86_insn_decode(&in, bt, 4, X86_MODE_64, false) > 0) == (r == 4));
    }
    TEST_ASSERT(DEC(0, 0x0F, 0xA3, 0x08) < 0);          /* bt %ecx, (%rax): not in ACRN */
    TEST_ASSERT(DEC(0, 0x0B, 0x08) < 0);                /* or (%rax), %ecx: not in ACRN */
    TEST_ASSERT(DEC(0, 0xA0, 0, 0, 0, 0, 0, 0, 0, 0) < 0);   /* mov moffs8, %al: not in ACRN */
    TEST_ASSERT(DEC(0, 0xA2, 0, 0, 0, 0, 0, 0, 0, 0) < 0);
    TEST_ASSERT(DEC(0, 0xF3, 0x89, 0x08) < 0);          /* REP on a MOV */
    TEST_ASSERT(DEC(0, 0xF3, 0x09, 0x08) < 0);          /* ... and on an OR */
    /* MOVS: 64-bit mode only, no FS / GS source */
    TEST_ASSERT(DEC(1, 0xA5) == 4 && DEC(2, 0xF3, 0xA4) == 1);
    TEST_ASSERT(DEC32(0, 0xA5) < 0 && DEC16(0, 0xA4) < 0);
    TEST_ASSERT(DEC(0, 0x64, 0xA5) < 0 && DEC(0, 0x65, 0xA5) < 0);
    TEST_ASSERT(DEC(2, 0x3E, 0xA5) == 4);
    /* LOCK is taken and ignored */
    TEST_ASSERT(DEC(4, 0xF0, 0x83, 0x08, 0x01) == 4);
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


/* ── the host CPU as the oracle ─────────────────────────────────────── */

#define ST (0x001U | 0x004U | 0x010U | 0x040U | 0x080U | 0x800U)  /* CF PF AF ZF SF OF */
#define CF 0x001U
#define AF 0x010U

struct cpu {
    u64 gpr[16];
    u64 rflags;
};

/* Load c's registers (RSP excepted) and RFLAGS, call code (one instruction
 * and a RET), store them back. */
void run_insn(struct cpu *c, const void *code);
__asm__(
    ".text\n.globl run_insn\n.type run_insn, @function\nrun_insn:\n"
    "push %rbx\npush %rbp\npush %r12\npush %r13\npush %r14\npush %r15\n"
    "push %rdi\npush %rsi\n"
    "pushq 128(%rdi)\npopfq\n"
    "mov 0(%rdi), %rax\nmov 8(%rdi), %rcx\nmov 16(%rdi), %rdx\nmov 24(%rdi), %rbx\n"
    "mov 40(%rdi), %rbp\nmov 48(%rdi), %rsi\nmov 64(%rdi), %r8\nmov 72(%rdi), %r9\n"
    "mov 80(%rdi), %r10\nmov 88(%rdi), %r11\nmov 96(%rdi), %r12\nmov 104(%rdi), %r13\n"
    "mov 112(%rdi), %r14\nmov 120(%rdi), %r15\nmov 56(%rdi), %rdi\n"
    "call *(%rsp)\n"
    "pushfq\npush %rdi\nmov 24(%rsp), %rdi\npopq 56(%rdi)\npopq 128(%rdi)\n"
    "mov %rax, 0(%rdi)\nmov %rcx, 8(%rdi)\nmov %rdx, 16(%rdi)\nmov %rbx, 24(%rdi)\n"
    "mov %rbp, 40(%rdi)\nmov %rsi, 48(%rdi)\nmov %r8, 64(%rdi)\nmov %r9, 72(%rdi)\n"
    "mov %r10, 80(%rdi)\nmov %r11, 88(%rdi)\nmov %r12, 96(%rdi)\nmov %r13, 104(%rdi)\n"
    "mov %r14, 112(%rdi)\nmov %r15, 120(%rdi)\n"
    "add $16, %rsp\ncld\n"
    "pop %r15\npop %r14\npop %r13\npop %r12\npop %rbp\npop %rbx\nret\n"
    ".size run_insn, . - run_insn\n");

static u8 *code;        /* an executable page */
static u8 *ram;         /* data below 2 GB: 32-bit addresses (67) reach it */
static int oracle_fails;

static void host_run(struct cpu *c, const u8 *b, u32 n)
{
    memcpy(code, b, n);
    code[n] = 0xC3;                                     /* ret */
    run_insn(c, code);
}

static u64 rd_mem(const u8 *p, u8 size)
{
    u64 v = 0;

    memcpy(&v, p, size);
    return v;
}

static void report(const char *what, const u8 *b, u32 n)
{
    TEST_ASSERT(0);
    if (++oracle_fails > 10)
        return;
    printf("  %s differs from the CPU:", what);
    for (u32 i = 0; i < n; i++)
        printf(" %02x", b[i]);
    printf("\n");
}

static const u64 vals[] = {
    0, 1, 2, 0x0F, 0x10, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF,
    0x7FFFFFFF, 0x80000000ULL, 0xFFFFFFFFULL, 0x100000000ULL, 0x7FFFFFFFFFFFFFFFULL,
    0x8000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL, 0x123456789ABCDEF0ULL, 0xFEDCBA9876543210ULL,
};
#define NVALS (sizeof(vals) / sizeof(vals[0]))
static const u32 imm8s[] = { 0, 1, 0x0F, 0x10, 0x1F, 0x3F, 0x40, 0x45, 0x7F, 0x80, 0xFF };
static const u32 imm32s[] = { 0, 1, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000U, 0xFFFFFFFFU,
                              0x12345678 };

/* One encoding with its memory operand at (%rsi) (ModRM mod 0, rm 6);
 * `reg` is ModRM:reg plus 8 for REX.R; rex40 forces an empty REX. */
struct alu_op {
    const char *name;
    u8 op[2], nop;      /* opcode bytes */
    s8 ext;             /* ModRM:reg for /digit forms, -1: a register operand */
    u8 imm;             /* 0, 1 (imm8) or 4 (imm16 / imm32 by size) */
    bool byte;          /* 8-bit operation; else sizes 2, 4, 8 */
    u32 flags;          /* the status flags the SDM defines for it */
    bool writes;        /* to memory */
};

static const struct alu_op alu_ops[] = {
    { "sub r, r/m",   { 0x2B }, 1, -1, 0, false, ST, false },
    { "cmp r/m, r",   { 0x39 }, 1, -1, 0, false, ST, false },
    { "cmp r, r/m",   { 0x3B }, 1, -1, 0, false, ST, false },
    { "and r, r/m",   { 0x23 }, 1, -1, 0, false, ST & ~AF, false },
    { "or r/m8, r8",  { 0x08 }, 1, -1, 0, true,  ST & ~AF, true },
    { "or r/m, r",    { 0x09 }, 1, -1, 0, false, ST & ~AF, true },
    { "test r/m8, r8", { 0x84 }, 1, -1, 0, true, ST & ~AF, false },
    { "test r/m, r",  { 0x85 }, 1, -1, 0, false, ST & ~AF, false },
    { "xchg r/m8, r8", { 0x86 }, 1, -1, 0, true, 0, true },
    { "xchg r/m, r",  { 0x87 }, 1, -1, 0, false, 0, true },
    { "or r/m8, imm8", { 0x80 }, 1, 1, 1, true, ST & ~AF, true },
    { "and r/m8, imm8", { 0x80 }, 1, 4, 1, true, ST & ~AF, true },
    { "cmp r/m8, imm8", { 0x80 }, 1, 7, 1, true, ST, false },
    { "or r/m, imm",  { 0x81 }, 1, 1, 4, false, ST & ~AF, true },
    { "and r/m, imm", { 0x81 }, 1, 4, 4, false, ST & ~AF, true },
    { "cmp r/m, imm", { 0x81 }, 1, 7, 4, false, ST, false },
    { "or r/m, imm8", { 0x83 }, 1, 1, 1, false, ST & ~AF, true },
    { "and r/m, imm8", { 0x83 }, 1, 4, 1, false, ST & ~AF, true },
    { "cmp r/m, imm8", { 0x83 }, 1, 7, 1, false, ST, false },
    { "bt r/m, imm8", { 0x0F, 0xBA }, 2, 4, 1, false, CF, false },
};

/* The register operands: CL / RCX, AH (no REX), BH, DIL (empty REX), R10 */
static const struct { u8 reg; bool rex40, byte_only; } regs_[] = {
    { 1, false, false }, { 4, false, true }, { 7, false, true }, { 7, true, true },
    { 10, false, false },
};

static u32 encode(u8 *b, const struct alu_op *o, u8 size, u8 reg, bool rex40, u32 imm)
{
    u32 n = 0;
    u8 rex = (u8)(0x40U | (size == 8U ? 8U : 0U) | (reg >= 8U ? 4U : 0U));

    if (size == 2U)
        b[n++] = 0x66;
    if (rex != 0x40U || rex40)
        b[n++] = rex;
    for (u32 i = 0; i < o->nop; i++)
        b[n++] = o->op[i];
    b[n++] = (u8)(((o->ext >= 0 ? (u8)o->ext : reg) & 7U) << 3 | 6U);   /* (%rsi) */
    for (u32 i = 0; i < (o->imm == 4U && size == 2U ? 2U : o->imm); i++)
        b[n++] = (u8)(imm >> (8U * i));
    return n;
}

/* One run on the CPU and one through the emulator, from the same state. */
static void alu_case(const struct alu_op *o, u8 size, u8 reg, bool rex40, u64 mem, u64 regval,
                     u32 imm, u64 fl)
{
    u8 b[16], emu_ram[16];
    u32 n = encode(b, o, size, reg, rex40, imm);
    struct cpu c;
    u64 eg[16], efl = fl, val;
    bool rep;

    for (u32 i = 0; i < 16; i++)
        c.gpr[i] = 0x0101010101010101ULL * (i + 1) ^ regval;
    c.gpr[reg >= 8U || rex40 || o->byte == false || reg < 4U ? reg : reg & 3U] = regval;
    c.gpr[RSI] = (u64)(uintptr_t)ram;
    c.rflags = fl;
    memcpy(ram, &mem, 8);
    memset(ram + 8, 0xA5, 8);
    memcpy(eg, c.gpr, sizeof(eg));
    memcpy(emu_ram, ram, 16);

    if (x86_insn_decode(&in, b, n, X86_MODE_64, false) != size || in.len != n ||
        !x86_insn_reads(&in) || x86_insn_writes(&in) != o->writes) {
        report(o->name, b, n);
        return;
    }
    val = rd_mem(emu_ram, size);
    if (x86_insn_emulate(&in, eg, &efl, &val, &rep) != 0 || rep) {
        report(o->name, b, n);
        return;
    }
    /* the value for the device is exactly `size` bytes wide */
    if (o->writes && size < 8U && (val >> (8U * size)) != 0U) {
        report(o->name, b, n);
        return;
    }
    if (o->writes)
        memcpy(emu_ram, &val, size);
    host_run(&c, b, n);
    /* The defined flags as the CPU's; the rest of RFLAGS kept, but for
     * the undefined AF of AND / OR / TEST, which ACRN clears. */
    if (memcmp(c.gpr, eg, sizeof(eg)) != 0 || memcmp(ram, emu_ram, 16) != 0 ||
        ((c.rflags ^ efl) & o->flags) != 0 ||
        ((efl ^ fl) & ~(u64)o->flags & ~(u64)(o->flags == (ST & ~AF) ? AF : 0)) != 0)
        report(o->name, b, n);
    else
        TEST_ASSERT(1);
}

static void test_alu_vs_cpu(void)
{
    static const u64 fls[] = { 0x2, 0x2 | ST };

    for (u32 k = 0; k < sizeof(alu_ops) / sizeof(alu_ops[0]); k++) {
        const struct alu_op *o = &alu_ops[k];

        for (u8 size = o->byte ? 1 : 2; size <= (o->byte ? 1 : 8); size *= 2) {
            for (u32 r = 0; r < sizeof(regs_) / sizeof(regs_[0]); r++) {
                if ((regs_[r].byte_only && !o->byte) || (o->ext >= 0 && r != 0))
                    continue;
                for (u32 f = 0; f < 2; f++)
                    for (u32 i = 0; i < NVALS; i++) {
                        if (o->imm == 0U) {
                            for (u32 j = 0; j < NVALS; j++)
                                alu_case(o, size, regs_[r].reg, regs_[r].rex40, vals[i],
                                         vals[j], 0, fls[f]);
                        } else if (o->imm == 1U) {
                            for (u32 j = 0; j < sizeof(imm8s) / sizeof(imm8s[0]); j++)
                                alu_case(o, size, 1, false, vals[i], 0, imm8s[j], fls[f]);
                        } else {
                            for (u32 j = 0; j < sizeof(imm32s) / sizeof(imm32s[0]); j++)
                                alu_case(o, size, 1, false, vals[i], 0, imm32s[j], fls[f]);
                        }
                    }
            }
        }
    }
}

/*
 * MOVS (and STOS) element by element as vmexit.c runs them: the MMIO side
 * is where the fault is (RDI for a store to MMIO, RSI for a load from it),
 * x86_insn_movs_ram names the RAM side; REP repeats until RCX is 0. Against
 * the CPU running the whole REP at once.
 */
static void string_case(const u8 *b, u32 n, u8 size, bool movs, bool a32, u64 count, bool df,
                        bool mmio_write)
{
    u8 *src = ram + 0x100, *dst = ram + 0x200, emu[0x400];
    struct cpu c;
    u64 eg[16], fl = 0x2 | (df ? 0x400U : 0U) | ST, efl = fl, val;
    bool rep = false;
    int rc;

    for (u32 i = 0; i < 0x400; i++)
        ram[i] = (u8)(i * 7U + 3U);
    for (u32 i = 0; i < 16; i++)
        c.gpr[i] = 0x0101010101010101ULL * (i + 1);
    c.gpr[RAX] = 0x8877665544332211ULL;
    /* 32-bit addresses: the top halves are not the address, and get cleared */
    c.gpr[RSI] = (u64)(uintptr_t)src + (df ? 0x40U : 0U) + (a32 ? 0xFFFFFFFF00000000ULL : 0U);
    c.gpr[RDI] = (u64)(uintptr_t)dst + (df ? 0x40U : 0U) + (a32 ? 0xFFFFFFFF00000000ULL : 0U);
    c.gpr[RCX] = count;
    c.rflags = fl;
    memcpy(eg, c.gpr, sizeof(eg));
    memcpy(emu, ram, sizeof(emu));
    if (x86_insn_decode(&in, b, n, X86_MODE_64, false) != size || in.len != n) {
        report("string decode", b, n);
        return;
    }
    do {
        u64 mask = a32 ? 0xFFFFFFFFULL : ~0ULL, ram_gla = 0;
        u64 s = eg[RSI] & mask, d = eg[RDI] & mask;
        bool has_ram = x86_insn_movs_ram(&in, eg, mmio_write, &ram_gla);

        if (has_ram != movs || (movs && ram_gla != (mmio_write ? s : d))) {
            report("movs ram side", b, n);
            return;
        }
        val = movs ? rd_mem(emu + (s - (uintptr_t)ram), size) : 0xBAD;
        rc = x86_insn_emulate(&in, eg, &efl, &val, &rep);
        if (rc != 0)
            break;
        memcpy(emu + (d - (uintptr_t)ram), &val, size);
    } while (rep);
    /* REP with RCX 0 moves nothing, so never faults: refused. (The CPU
     * still truncates RSI / RDI to 32 bits under 67.) */
    if (count == 0U && in.rep != 0U) {
        TEST_ASSERT(rc != 0);
        return;
    }
    host_run(&c, b, n);
    TEST_ASSERT(rc == 0);
    if (memcmp(c.gpr, eg, sizeof(eg)) != 0 || memcmp(ram, emu, sizeof(emu)) != 0 || efl != fl)
        report("string", b, n);
}

static void test_string_vs_cpu(void)
{
    for (u32 movs = 0; movs < 2; movs++)
        for (u8 size = 1; size <= 8; size *= 2)
            for (u32 a32 = 0; a32 < 2; a32++)
                for (u32 r = 0; r < 2; r++) {
                    u8 b[8];
                    u32 n = 0;

                    if (a32)
                        b[n++] = 0x67;
                    if (size == 2)
                        b[n++] = 0x66;
                    if (r)
                        b[n++] = 0xF3;
                    if (size == 8)
                        b[n++] = 0x48;                  /* REX last */
                    b[n++] = (u8)((movs ? 0xA4 : 0xAA) + (size > 1 ? 1 : 0));
                    for (u64 cnt = 0; cnt < 4; cnt++)
                        for (u32 df = 0; df < 2; df++)
                            for (u32 mw = 0; mw < 2; mw++)
                                if (r || cnt == 1)
                                    string_case(b, n, size, movs, a32, r ? cnt : 1, df, mw);
                }
}

int main(void)
{
    test_mov();
    test_movx();
    test_stos();
    test_addressing();
    test_modes();
    test_refused();
    code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ram = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    TEST_ASSERT(code != MAP_FAILED && ram != MAP_FAILED);
    if (code != MAP_FAILED && ram != MAP_FAILED) {
        test_alu_vs_cpu();
        test_string_vs_cpu();
    }
    printf("instr_emul %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
