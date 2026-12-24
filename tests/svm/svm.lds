/* SPDX-License-Identifier: BSD-3-Clause */
OUTPUT_FORMAT("elf64-littleaarch64")
ENTRY(_start)
SECTIONS {
    . = 0x40200000;
    .text : {
        KEEP(*(.text.start))
        *(.text*)
    }
    .data : { *(.data*) }
    .bss  : { *(.bss*) *(COMMON) }
    /* a loaded byte past .bss, so objcopy -O binary fills .bss with zeros
     * in the .bin: nothing else clears it, and U-Boot loads into DRAM that
     * is not zero. Every address before it stays as without it. */
    .bss_fill : { BYTE(0) }
}
