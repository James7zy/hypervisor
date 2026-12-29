/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "kick" (kick.c): its entry from boot.S, and what a SIPI
 * starts: ap16, copied to AP_PAGE, goes from real mode straight to long mode
 * on boot.S's page tables. Each vCPU's stack is found by its APIC ID.
 */
#define BASE    0x1000000
#define PML4    (BASE + 0x10000)            /* boot.S's; the IDT page is boot.S's too */
#define IDT     (BASE + 0x13000)
#define STACKS  (BASE + 0x100000)
#define AP_PAGE 0x8000

    .section .rodata
    .global ap16, ap16_end
    .code16
ap16:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    lgdtl AP_PAGE + (ap_gdt_desc - ap16)
    movl $0x620, %eax                       /* PAE OSFXSR OSXMMEXCPT */
    movl %eax, %cr4
    movl $PML4, %eax
    movl %eax, %cr3
    movl $0xC0000080, %ecx                  /* EFER.LME */
    movl $0x100, %eax
    xorl %edx, %edx
    wrmsr
    movl $0x80000011, %eax                  /* PG, ET, PE */
    movl %eax, %cr0
    ljmpl $0x08, $ap64
    .align 8
ap_gdt:
    .quad 0, 0x00AF9A000000FFFF, 0x00CF92000000FFFF
ap_gdt_desc:
    .word ap_gdt_desc - ap_gdt - 1
    .long ap_gdt
ap16_end:

    .text
    .code64
ap64:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl $1, %eax
    cpuid
    shrl $24, %ebx
    movl %ebx, %edi
    leal 1(%rdi), %eax
    shll $16, %eax
    leal STACKS(%rax), %esp                 /* 64 KB each, the end of its own */
    lidt idt_desc
    call ap_main
1:  pause
    jmp  1b

    .global main
main:
    lidt idt_desc
    movl $on_nmi, %eax                      /* gate 2 */
    movl %eax, %edx
    andl $0xFFFF, %edx
    orl  $0x80000, %edx
    movl %edx, IDT + 0x20
    andl $0xFFFF0000, %eax
    orl  $0x8E00, %eax
    movl %eax, IDT + 0x24
    call kick_main
1:  pause
    jmp  1b
/* A target's: it never returns, so every later NMI stays pending. */
on_nmi:
    pause
    jmp  on_nmi

    .data
    .align 8
idt_desc:
    .word 4095
    .quad IDT
    .section .note.GNU-stack, "", @progbits
