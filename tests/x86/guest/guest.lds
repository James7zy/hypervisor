/* SPDX-License-Identifier: BSD-3-Clause */
/* The x86 test guest: linked at its GPA (BOARD_SVM_ENTRY), loaded raw. */
ENTRY(_start)
SECTIONS
{
    . = 0x1000000;
    .text : { *(.text) *(.rodata*) *(.data*) }
    /DISCARD/ : { *(.note*) *(.eh_frame*) *(.comment) }
}
