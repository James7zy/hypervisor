/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "sysoff" (HV-062), in both VMs: powers its VM off through
 * the sleep control register (SLP_TYP 5 | SLP_EN, as Linux's poweroff
 * does). The second VM off powers the platform off: the hypervisor's S5
 * write, and QEMU exits. Nothing after the write may run.
 */
#define COM1        0x3F8
#define SLEEP_PORT  0x600                   /* X86_BOOT_SLEEP_PORT */
#define S5_SLP_EN   ((5 << 2) | (1 << 5))

    .text
    .code64
    .global main
main:
    leaq bye(%rip), %rsi
    call puts
    movb $S5_SLP_EN, %al
    movw $SLEEP_PORT, %dx
    outb %al, %dx
    leaq still(%rip), %rsi
    call puts
1:  jmp  1b

puts:
    movw $COM1, %dx
1:  lodsb
    testb %al, %al
    jz   2f
    outb %al, %dx
    jmp  1b
2:  ret

bye:   .asciz "sysoff: powering off\n"
still: .asciz "sysoff: still on\n"
