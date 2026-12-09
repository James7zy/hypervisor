/* SPDX-License-Identifier: BSD-3-Clause */
OUTPUT_FORMAT(elf64-littleaarch64)
OUTPUT_ARCH(aarch64)
ENTRY(_start)

SECTIONS
{
    . = 0x40080000;

    /* EL2 maps the image page by page (el2_mmu.c): text read-only and
     * executable, rodata read-only, the rest read-write; only text runs.
     * Each boundary is page-aligned so no page needs two of these. */
    __text_start = .;
    .text : ALIGN(4) {
        KEEP(*(.text._start))
        *(.text.vectors)
        *(.text*)
    }

    . = ALIGN(4096);
    __rodata_start = .;
    .rodata : ALIGN(8) {
        *(.rodata*)
    }

    . = ALIGN(4096);
    __data_start = .;
    .data : ALIGN(8) {
        *(.data*)
    }

    /* Largest alignment first: the page- and table-aligned arrays (Stage-2
     * and SMMU pools, the stream table) no longer leave a padding gap
     * after each object, which the SVM profiles' 1.5 MB cannot spare. */
    .bss : ALIGN(16) {
        __bss_start = .;
        *(SORT_BY_ALIGNMENT(.bss*))
        *(COMMON)
        . = ALIGN(16);
        __bss_end = .;
    }

    . = ALIGN(16);
    . += 0x4000;        /* 16 KiB boot stack */
    __stack_top = .;
    __hv_image_size = __stack_top - __text_start;   /* head.S Image header */
    /* Keep in sync with BOARD_SVM_MEM_BASE: includes BSS and boot stack. */
    ASSERT(__stack_top <= 0x40200000, "HV overlaps SVM RAM backing")
    ASSERT(__text_start == 0x40080000, "Image header text_offset 0x80000 needs this link address")

    /DISCARD/ : {
        *(.note.*)
        *(.comment*)
        *(.eh_frame*)
    }
}
