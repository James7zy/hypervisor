/* SPDX-License-Identifier: BSD-3-Clause */
/* QEMU pc: loaded by QEMU's Multiboot loader at 1 MB. The Multiboot header
 * must sit in the first 8 KB of the file, so it goes first. */
OUTPUT_FORMAT("elf64-x86-64")
ENTRY(_start)

SECTIONS
{
    . = 0x100000;
    .text   : { *(.multiboot) *(.text.boot) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data   : { *(.data .data.*) }
    .bss    : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(4);
        __bss_end = .;
    }
    /DISCARD/ : { *(.note.* .comment .eh_frame) }
}
/* The SVM test profile's VM0 RAM starts at 16 MB (BOARD_SVM_MEM_BASE). */
ASSERT(__bss_end <= 0x1000000, "hypervisor image overlaps guest RAM at 16 MB")
