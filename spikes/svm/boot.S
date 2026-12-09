/* SPDX-License-Identifier: BSD-3-Clause */
/* AMD SVM spike: Multiboot 1 entry (QEMU -kernel), 32-bit protected mode ->
 * long mode with an identity map of the first 1 GB (2 MB pages), then C.
 * Linked as a 64-bit ELF and converted to elf32-i386 for QEMU's loader. */
#define MB_MAGIC 0x1BADB002
#define MB_FLAGS 0x00000000             /* no video mode, no module alignment */

    .section .multiboot, "a"
    .align 4
    .long MB_MAGIC, MB_FLAGS, -(MB_MAGIC + MB_FLAGS)

    .section .text
    .code32
    .global _start
_start:
    cli
    movl $boot_stack_top, %esp

    /* PML4[0] -> PDPT, PDPT[0] -> PD, PD[i] = i * 2 MB | P | RW | PS */
    movl $pdpt, %eax
    orl  $0x3, %eax
    movl %eax, pml4
    movl $pd, %eax
    orl  $0x3, %eax
    movl %eax, pdpt
    xorl %ecx, %ecx
1:  movl %ecx, %eax
    shll $21, %eax
    orl  $0x83, %eax
    movl %eax, pd(, %ecx, 8)
    incl %ecx
    cmpl $512, %ecx
    jb   1b

    movl $pml4, %eax
    movl %eax, %cr3
    movl %cr4, %eax
    orl  $(1 << 5), %eax                /* PAE */
    movl %eax, %cr4
    movl $0xC0000080, %ecx              /* EFER */
    rdmsr
    orl  $(1 << 8), %eax                /* LME */
    wrmsr
    movl %cr0, %eax
    orl  $0x80000021, %eax              /* PG | NE | PE */
    movl %eax, %cr0

    lgdt gdt_desc
    ljmp $0x08, $long_entry

    .code64
long_entry:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movq $boot_stack_top, %rsp
    call spike_main
2:  hlt
    jmp  2b

/* VM entry: u64 svm_run(u64 vmcb_pa, struct gprs *g). Saves the host's
 * callee-saved registers, loads the guest's GPRs (VMRUN switches only RAX,
 * RSP, RIP and the VMCB state), runs it, stores them back. */
    .global svm_run
svm_run:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    push %rsi                           /* the guest GPR block */
    movq %rdi, %rax                     /* VMRUN takes the VMCB PA in RAX */
    movq 0(%rsi), %rbx
    movq 8(%rsi), %rcx
    movq 16(%rsi), %rdx
    movq 32(%rsi), %rdi
    movq 40(%rsi), %rbp
    movq 48(%rsi), %r8
    movq 56(%rsi), %r9
    movq 64(%rsi), %r10
    movq 72(%rsi), %r11
    movq 80(%rsi), %r12
    movq 88(%rsi), %r13
    movq 96(%rsi), %r14
    movq 104(%rsi), %r15
    movq 24(%rsi), %rsi
    clgi
    vmrun %rax
    stgi
    movq (%rsp), %rax                   /* RAX is the host's again: reuse it */
    movq %rbx, 0(%rax)
    movq %rcx, 8(%rax)
    movq %rdx, 16(%rax)
    movq %rsi, 24(%rax)
    movq %rdi, 32(%rax)
    movq %rbp, 40(%rax)
    movq %r8, 48(%rax)
    movq %r9, 56(%rax)
    movq %r10, 64(%rax)
    movq %r11, 72(%rax)
    movq %r12, 80(%rax)
    movq %r13, 88(%rax)
    movq %r14, 96(%rax)
    movq %r15, 104(%rax)
    pop %rsi
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret

/* The guest: copied by the host to the HPA behind GPA 0x200000 and run
 * there in 64-bit mode with its own identity page tables. It counts five
 * VMMCALLs at GPA 0x204000, bumping every other GPR each round (so the host
 * sees whether svm_run both loads and stores them), then writes to GPA
 * 0x400000, which its own tables map but the nested tables do not: an NPF. */
    .section .guest, "ax"
    .global guest_start, guest_end
guest_start:
    movq $0x204000, %rbx
    xorl %ecx, %ecx
3:  incq (%rbx)
    incq %rdx
    incq %rsi
    incq %rdi
    incq %rbp
    incq %r8
    incq %r9
    incq %r10
    incq %r11
    incq %r12
    incq %r13
    incq %r14
    incq %r15
    movq %rcx, %rax                     /* the call number, read from VMCB.RAX */
    vmmcall
    incq %rcx
    cmpq $5, %rcx
    jb   3b
    movq $0x1234, %rax
    movq %rax, 0x400000
    hlt
/* The guest's handler for vector 0x20, which the host injects with
 * EVENTINJ: report it with VMMCALL 0x20 and return. */
    .global guest_irq
guest_irq:
    push %rax
    movq $0x20, %rax
    vmmcall
    pop  %rax
    iretq
guest_end:

    .section .rodata
    .align 8
gdt:
    .quad 0
    .quad 0x00AF9A000000FFFF            /* 0x08: 64-bit code, DPL 0 */
    .quad 0x00CF92000000FFFF            /* 0x10: data */
gdt_end:
gdt_desc:
    .word gdt_end - gdt - 1
    .long gdt

    .section .note.GNU-stack, "", @progbits

    .section .bss
    .align 4096
pml4:   .skip 4096
pdpt:   .skip 4096
pd:     .skip 4096
boot_stack: .skip 16384
boot_stack_top:
