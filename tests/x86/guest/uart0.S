/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "uart0" (HV-053): VM0 of the uart scenario, the console's
 * focus. Through the 16550 at COM1 (port I/O exits, the PIO bus) it prints
 * a line, then checks the port data path, with R12 collecting failure bits:
 *   0x01 SCR does not read back          0x02 inb of an unclaimed port is not
 *   0x04 inw ...                              0xFF over AL, the rest of RAX kept
 *   0x08 inl ... is not 0xFFFFFFFF with bits 63:32 cleared
 *   0x10 DLL (DLAB set) does not read back, or LCR does not
 *   0x20 no input within the poll bound
 * then polls LSR.DR for the byte the runner types, prints "uart0 got <c>"
 * and reports HC_GUEST_DONE(fail << 8). It starts with one HLT, a yield to
 * the queued VM1 (both vCPU0s share pCPU0), so VM1's line and its refusal
 * are out before this VM's own lines and cannot land inside them.
 */
#define COM1  0x3F8
#define COM2  0x2F8                 /* nobody claims it */
#define POLLS 0x4000000
#define HC_GUEST_DONE 1

    .text
    .code64
    .global main
main:
    hlt
    xorl %r12d, %r12d
    leaq hello(%rip), %rsi
    call puts

    movw $COM1 + 7, %dx             /* SCR */
    movb $0x5A, %al
    outb %al, %dx
    xorl %eax, %eax
    inb  %dx, %al
    cmpb $0x5A, %al
    je   1f
    orl  $0x01, %r12d

1:  movw $COM2, %dx
    movabsq $0x1122334455667788, %rbx
    movq %rbx, %rax
    inb  %dx, %al
    movabsq $0x11223344556677FF, %rcx
    cmpq %rcx, %rax
    je   1f
    orl  $0x02, %r12d
1:  movq %rbx, %rax
    inw  %dx, %ax
    movabsq $0x112233445566FFFF, %rcx
    cmpq %rcx, %rax
    je   1f
    orl  $0x04, %r12d
1:  movq %rbx, %rax
    inl  %dx, %eax
    movl $0xFFFFFFFF, %ecx
    cmpq %rcx, %rax
    je   1f
    orl  $0x08, %r12d

1:  movw $COM1 + 3, %dx             /* LCR: DLAB */
    movb $0x83, %al
    outb %al, %dx
    movw $COM1, %dx                 /* DLL, not THR: nothing printed */
    movb $0x0C, %al
    outb %al, %dx
    xorl %eax, %eax
    inb  %dx, %al
    cmpb $0x0C, %al
    jne  2f
    movw $COM1 + 3, %dx
    movb $0x03, %al
    outb %al, %dx
    inb  %dx, %al
    cmpb $0x03, %al
    je   1f
2:  orl  $0x10, %r12d

1:  movl $POLLS, %ecx
    movw $COM1 + 5, %dx             /* LSR */
2:  inb  %dx, %al
    testb $1, %al                   /* DR */
    jnz  3f
    loop 2b
    orl  $0x20, %r12d
    jmp  4f
3:  movw $COM1, %dx
    inb  %dx, %al
    leaq got_c(%rip), %rdi
    movb %al, (%rdi)
    leaq got(%rip), %rsi
    call puts

4:  movl %r12d, %edi
    shll $8, %edi
    movl $HC_GUEST_DONE, %eax
    vmmcall
5:  jmp  5b

/* Print the NUL-terminated string at RSI to COM1's THR. */
puts:
    movw $COM1, %dx
1:  lodsb
    testb %al, %al
    jz   2f
    outb %al, %dx
    jmp  1b
2:  ret

hello: .asciz "uart0 hi\n"
got:   .ascii "uart0 got "
got_c: .asciz "?\n"
