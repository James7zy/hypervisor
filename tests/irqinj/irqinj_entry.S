/* SPDX-License-Identifier: BSD-3-Clause */
    .section .text.start, "ax"
    .globl _start
_start:
    msr daifset, #0xf
    ldr x0, =irqinj_stack0 + 0x4000
    mov sp, x0
    ldr x0, =__bss_start
    ldr x1, =__bss_end
1:  cmp x0, x1
    b.hs 2f
    str xzr, [x0], #8
    b 1b
2:  b irqinj_main


/* HV-042/ARM: VM1's vCPU1, started by PSCI CPU_ON. */
    .globl irqinj_secondary
irqinj_secondary:
    msr daifset, #0xf
    ldr x0, =irqinj_stack1 + 0x4000
    mov sp, x0
    b irqinj_secondary_main
