/* SPDX-License-Identifier: BSD-3-Clause */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)
SECTIONS
{
    . = 0x100000;
    .text : { *(.multiboot) *(.text*) *(.guest) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss : ALIGN(4096) { *(.bss*) *(COMMON) }
    _end = .;
}
