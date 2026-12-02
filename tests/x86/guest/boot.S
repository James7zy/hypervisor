/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Shared start of the x86 test guests (HV-045/AMD): entered in 32-bit flat
 * protected mode at GPA 16 MB (the hypervisor's reset state), it clears
 * four pages (PML4, PDPT, PD and the IDT page), identity-maps the first
 * 1 GB with 2 MB pages (U set: basic.S runs ring 3 there) and enters long
 * mode -- the EFER write is an MSR exit -- then jumps to `main` with the
 * stack at BASE + 0x1F0000. The GDT has kernel and DPL-3 64-bit code and
 * data at 0x08 / 0x10 / 0x18 / 0x20.
 */
#define BASE    0x1000000
#define PML4    (BASE + 0x10000)
#define PDPT    (BASE + 0x11000)
#define PD      (BASE + 0x12000)
#define STACK   (BASE + 0x1F0000)

    .text
    .code32
    .global _start
_start:
    cld
    movl $PML4, %edi
    xorl %eax, %eax
    movl $(4 * 4096 / 4), %ecx          /* PML4, PDPT, PD, IDT */
    rep stosl
    movl $(PDPT + 7), PML4
    movl $(PD + 7), PDPT
    movl $PD, %edi
    movl $0x87, %eax                    /* P RW U PS: ring 3 runs here too */
    movl $512, %ecx
1:  movl %eax, (%edi)
    addl $0x200000, %eax
    addl $8, %edi
    loop 1b
    lgdtl gdt_desc
    movl %cr4, %eax
    orl  $((1 << 5) | (1 << 9) | (1 << 10)), %eax   /* PAE OSFXSR OSXMMEXCPT */
    movl %eax, %cr4
    movl $PML4, %eax
    movl %eax, %cr3
    movl $0xC0000080, %ecx              /* EFER.LME: an MSR exit */
    rdmsr
    orl  $(1 << 8), %eax
    wrmsr
    movl %cr0, %eax
    orl  $0x80000000, %eax
    movl %eax, %cr0
    ljmpl $0x08, $long64

    .code64
long64:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movq $STACK, %rsp
    jmp  main

    .data
    .align 8
gdt:
    .quad 0
    .quad 0x00AF9A000000FFFF            /* 0x08: 64-bit code */
    .quad 0x00CF92000000FFFF            /* 0x10: data */
    .quad 0x00AFFA000000FFFF            /* 0x18: 64-bit code, DPL 3 */
    .quad 0x00CFF2000000FFFF            /* 0x20: data, DPL 3 */
gdt_end:
gdt_desc:
    .word gdt_end - gdt - 1
    .long gdt
