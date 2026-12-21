/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 boot entry: Multiboot 1 (QEMU -kernel), 32-bit protected mode
 * -> long mode with the first 4 GB identity-mapped in 2 MB pages (covers the
 * LAPIC / IOAPIC MMIO), then hypervisor_main(Multiboot info).
 * That map is read-write-executable; mmu.c replaces it first thing
 * and the APs never see it.
 * The image is linked as 64-bit ELF and converted to elf32-i386 for QEMU's
 * Multiboot loader.
 */
#define MB_MAGIC 0x1BADB002
#define MB_FLAGS 0x00000002             /* memory info (mmap if the loader has one) */

    .section .multiboot, "a"
    .align 4
    .long MB_MAGIC, MB_FLAGS, -(MB_MAGIC + MB_FLAGS)

    .section .text.boot, "ax"
    .code32
    .global _start
_start:
    /* EAX (0x2BADB002 from a Multiboot loader) and EBX (its info) for
     * mmu.c's memory map check, before the .bss clear below uses EAX. */
    cli
    movl %eax, x86_mb_magic
    movl %ebx, x86_mb_info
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

/*
 * Secondary pCPUs. x86_mmu_init copies x86_tramp_start ..
 * x86_tramp_end to TRAMP_BASE once, with the hypervisor's PML4 in
 * x86_tramp_cr3; cpu_arch_power_on sends INIT-SIPI-SIPI and
 * the AP starts in real mode there. Every address inside the copy is
 * TRAMP_BASE + offset. It enters long mode directly -- PE and PG set
 * together with EFER.LME and NXE on (the tables use NX), then a far jump
 * to the 64-bit CS -- using the BSP's page tables and GDT.
 * ponytail: real mode -> long mode in one step works on QEMU TCG, but the
 * APM / SDM describe it from protected mode; retest on real AMD hardware
 * and add a PE-only step first if it does not hold there.
 * ponytail: TRAMP_BASE is fixed: mmu.c checks it is RAM in the Multiboot
 * memory map but does not place it from the map; do when low memory varies.
 */
#define TRAMP_BASE 0x8000
#define T(x) (TRAMP_BASE + (x) - x86_tramp_start)

    .code16
    .global x86_tramp_start, x86_tramp_end
x86_tramp_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    lgdtl T(tramp_gdt_desc)
    movl %cr4, %eax
    orl  $(1 << 5), %eax                /* PAE */
    movl %eax, %cr4
    movl T(x86_tramp_cr3), %eax
    movl %eax, %cr3
    movl $0xC0000080, %ecx              /* EFER.LME | NXE */
    rdmsr
    orl  $((1 << 8) | (1 << 11)), %eax
    wrmsr
    movl $0x80000031, %eax              /* PG | NE | ET | PE; clears CD / NW */
    movl %eax, %cr0
    ljmpl $0x08, $x86_ap_entry64
    .align 4
tramp_gdt_desc:
    .word gdt_end - x86_gdt - 1
    .long x86_gdt
    .global x86_tramp_cr3
x86_tramp_cr3:
    .long 0                             /* the copy's: mmu.c writes hv_pml4 */
x86_tramp_end:

    .code64
x86_ap_entry64:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw %ax, %fs
    movw %ax, %gs
    movq x86_ap_stack(%rip), %rsp
    movl x86_ap_id(%rip), %edi
    call x86_secondary_main
4:  cli
    hlt
    jmp  4b

    .section .data
    .align 4
    .global x86_mb_magic, x86_mb_info
x86_mb_magic:
    .long 0
x86_mb_info:
    .long 0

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
