/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 boot entry (XL-018): Multiboot 1 (QEMU -kernel), 32-bit protected mode
 * -> long mode with the first 4 GB identity-mapped in 2 MB pages (covers the
 * LAPIC / IOAPIC MMIO for XL-019), then hypervisor_main(Multiboot info).
 * The image is linked as 64-bit ELF and converted to elf32-i386 for QEMU's
 * Multiboot loader (HV-048).
 */
#define MB_MAGIC 0x1BADB002
#define MB_FLAGS 0x00000000             /* no video mode, no module alignment */

    .section .multiboot, "a"
    .align 4
    .long MB_MAGIC, MB_FLAGS, -(MB_MAGIC + MB_FLAGS)

    .section .text.boot, "ax"
    .code32
    .global _start
_start:
    /* EAX = 0x2BADB002 is not checked: nothing reads the Multiboot info yet
     * (XL-019 adds the check when ACPI discovery starts using it). */
    cli
    movl $boot_stack_top, %esp          /* EBX (Multiboot info) is kept to the end */

    /* Zero .bss ourselves (the page tables below and every generic static
     * live there), as arm64's head.S does: not every loader guarantees it. */
    cld
    movl $__bss_start, %edi
    movl $__bss_end, %ecx
    subl %edi, %ecx
    shrl $2, %ecx
    xorl %eax, %eax
    rep stosl

    /* PML4[0] -> PDPT; PDPT[0..3] -> PD 0..3; PD n[i] = (n * 512 + i) * 2 MB */
    movl $pdpt, %eax
    orl  $0x3, %eax
    movl %eax, pml4
    xorl %ecx, %ecx
1:  movl %ecx, %eax
    shll $12, %eax
    addl $pd, %eax
    orl  $0x3, %eax
    movl %eax, pdpt(, %ecx, 8)
    incl %ecx
    cmpl $4, %ecx
    jb   1b
    xorl %ecx, %ecx
2:  movl %ecx, %eax
    shll $21, %eax
    orl  $0x83, %eax                    /* P | RW | PS */
    movl %eax, pd(, %ecx, 8)            /* high dword stays 0 (zeroed .bss): all < 4 GB */
    incl %ecx
    cmpl $2048, %ecx
    jb   2b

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
    movl %ebx, %edi                     /* zero-extends: hypervisor_main(mbi) */
    call hypervisor_main
3:  cli
    hlt
    jmp  3b

    .section .rodata
    .align 8
    .global x86_gdt
x86_gdt:
    .quad 0
    /* Accessed bits preset: the CPU would otherwise write them into this
     * .rodata table on the first segment load. */
    .quad 0x00AF9B000000FFFF            /* 0x08: 64-bit code, DPL 0 */
    .quad 0x00CF93000000FFFF            /* 0x10: data */
gdt_end:
gdt_desc:
    .word gdt_end - x86_gdt - 1
    .long x86_gdt

    .section .bss
    .align 4096
pml4:   .skip 4096
pdpt:   .skip 4096
pd:     .skip 4 * 4096
boot_stack: .skip 16384
boot_stack_top:

    .section .note.GNU-stack, "", @progbits
