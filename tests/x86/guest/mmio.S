/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "mmio" (HV-053 slice B), both VMs: every access below hits
 * the 256-byte test device at D (tests/x86/mmio_testdev.h), so each is an
 * NPF the hypervisor decodes and emulates. R12 collects failure bits:
 *   0x001 MOV r64 store / load (REX.W 89 / 8B)
 *   0x002 MOV r8 store: %dh (no REX) and %sil (REX), only that byte changes
 *   0x004 MOV imm32 store (C7), 32-bit load clears bits 63:32
 *   0x008 16-bit store (66 C7) and load (66 8B): neighbours and upper bits kept
 *   0x010 MOV imm8 store (C6), load into %ah (8A)
 *   0x020 MOVZX byte / word (0F B6, REX.W 0F B7)
 *   0x040 MOVSX byte to 64 and 16 bits (0F BE)
 *   0x080 MOV moffs64 store / load (REX.W A3 / A1)
 *   0x100 STOSQ forward, STOSL backward (DF): data and RDI
 *   0x200 REP STOSB of 4: data, RCX and RDI, the byte after untouched
 *   0x400 SIB, disp8 / disp32, no-base disp32, REX.X / REX.B registers
 *   0x800 load widths as the device saw them (its LAST register), and a
 *         negative disp8 and a negative REX.W imm32 (sign extension)
 * then HC_GUEST_DONE(fail << 8) and the end: "mmio" (VM0) does an ADD to
 * the device, which the hypervisor does not emulate; "mmio1" (VM1) points a
 * page directory entry at a page table inside the device and touches it --
 * an NPF of the guest's page walk (EXITINFO1 bit 33), never MMIO. Either
 * must stop the vCPU.
 */
#define BASE 0x1000000
#define D 0x3F000000
#define HC_GUEST_DONE 1

/* Fail with `bit` unless `reg` == the 64-bit `want`. */
.macro CHECK reg, want, bit
    movabsq $\want, %r15
    cmpq %r15, \reg
    je   1f
    orl  $\bit, %r12d
1:
.endm

    .text
    .code64
    .global main
main:
    xorl %r12d, %r12d
    movl $D, %ebx

    movabsq $0x1122334455667788, %rax
    movq %rax, (%rbx)
    movq (%rbx), %rcx
    CHECK %rcx, 0x1122334455667788, 0x001

    movl $0xCD00, %edx
    movb %dh, 2(%rbx)
    movl $0xEE, %esi
    movb %sil, 3(%rbx)
    movq (%rbx), %rcx
    CHECK %rcx, 0x11223344EECD7788, 0x002

    movl $0xDEADBEEF, 8(%rbx)
    movq $-1, %rdx
    movl 8(%rbx), %edx
    CHECK %rdx, 0xDEADBEEF, 0x004

    movabsq $0x8877665544332211, %rax
    movq %rax, 0x10(%rbx)
    movw $0x1234, 0x10(%rbx)
    movq $-1, %rsi
    movw 0x10(%rbx), %si
    CHECK %rsi, 0xFFFFFFFFFFFF1234, 0x008
    movq 0x10(%rbx), %rcx
    CHECK %rcx, 0x8877665544331234, 0x008

    movb $0x80, 0x18(%rbx)
    xorl %eax, %eax
    movb 0x18(%rbx), %ah
    CHECK %rax, 0x8000, 0x010

    movq $-1, %rdi
    movzbl 0x18(%rbx), %edi
    CHECK %rdi, 0x80, 0x020
    movq $-1, %rdi
    movzwq 0x10(%rbx), %rdi
    CHECK %rdi, 0x1234, 0x020

    movsbq 0x18(%rbx), %r8
    CHECK %r8, 0xFFFFFFFFFFFFFF80, 0x040
    xorl %r9d, %r9d
    movsbw 0x18(%rbx), %r9w
    CHECK %r9, 0xFF80, 0x040

    movabsq $0x0123456789ABCDEF, %rax
    movabsq %rax, D + 0x20
    xorl %eax, %eax
    movabsq D + 0x20, %rax
    CHECK %rax, 0x0123456789ABCDEF, 0x080

    movl $D + 0x40, %edi
    movabsq $0x0102030405060708, %rax
    stosq
    CHECK %rdi, D + 0x48, 0x100
    movq 0x40(%rbx), %rcx
    CHECK %rcx, 0x0102030405060708, 0x100
    movl $D + 0x5C, %edi
    movl $0xA1A2A3A4, %eax
    std
    stosl
    cld
    CHECK %rdi, D + 0x58, 0x100
    movl 0x5C(%rbx), %ecx
    CHECK %rcx, 0xA1A2A3A4, 0x100

    movl $D + 0x60, %edi
    movl $4, %ecx
    movb $0x5A, %al
    rep stosb
    CHECK %rcx, 0, 0x200
    CHECK %rdi, D + 0x64, 0x200
    movq 0x60(%rbx), %rcx
    CHECK %rcx, 0x5A5A5A5A, 0x200

    movl $2, %ecx
    movl $0x600DF00D, %eax
    movl %eax, 0x70(%rbx,%rcx,4)
    movl D + 0x78, %edx
    CHECK %rdx, 0x600DF00D, 0x400
    movl $D, %r11d
    movl $0x10, %r9d
    movabsq $0x0A0B0C0D0E0F1011, %r10
    movq %r10, 0x70(%r11,%r9,8)           /* D + 0xF0, REX.W R X B, disp8 */
    movq 0xF0(%rbx), %r14                  /* disp32 */
    CHECK %r14, 0x0A0B0C0D0E0F1011, 0x400

    movq $-1, %rdx
    movl 8(%rbx), %edx
    movzbl 0x100(%rbx), %ecx
    CHECK %rcx, 0x04, 0x800
    movq (%rbx), %rdx
    movzbl 0x100(%rbx), %ecx
    CHECK %rcx, 0x08, 0x800
    movw 0x10(%rbx), %dx
    movzbl 0x100(%rbx), %ecx
    CHECK %rcx, 0x02, 0x800
    movb 0x18(%rbx), %dl
    movzbl 0x100(%rbx), %ecx
    CHECK %rcx, 0x01, 0x800
    movq $-2, 0x30(%rbx)
    movzbl 0x100(%rbx), %ecx
    CHECK %rcx, 0x88, 0x800
    leaq 0x40(%rbx), %r11
    movq -0x10(%r11), %rcx
    CHECK %rcx, 0xFFFFFFFFFFFFFFFE, 0x800

    movl %r12d, %edi
    shll $8, %edi
    movl $HC_GUEST_DONE, %eax
    vmmcall
#ifdef MMIO_WALK_FAULT
    movl $D + 7, BASE + 0x12000 + 511 * 8   /* PD[511] -> a "table" at D */
    movq %cr3, %rax
    movq %rax, %cr3
    movl 0x3FE00000, %eax
#else
    addl $1, (%rbx)
#endif
2:  jmp  2b
