/* SPDX-License-Identifier: BSD-3-Clause */
/* QEMU pc: loaded by QEMU's Multiboot loader at 1 MB. The Multiboot header
 * must sit in the first 8 KB of the file, so it goes first. Every section
 * starts on a page: mmu.c gives each its own permissions (HV-038/x86). */
OUTPUT_FORMAT("elf64-x86-64")
ENTRY(_start)

SECTIONS
{
    . = 0x100000;
    __text_start = .;
    .text   : { *(.multiboot) *(.text.boot) *(.text .text.*) }
    .rodata : ALIGN(4096) { __rodata_start = .; *(.rodata .rodata.*) }
    .data   : ALIGN(4096) { __data_start = .; *(.data .data.*) }
    .bss    : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    }
    /DISCARD/ : { *(.note.* .comment .eh_frame) }
}
/* The SVM test profile's VM0 RAM starts at 16 MB (BOARD_SVM_MEM_BASE);
 * mmu.c maps the image's first 16 MB in 4 KB pages. */
ASSERT(__bss_end <= 0x1000000, "hypervisor image overlaps guest RAM at 16 MB")
