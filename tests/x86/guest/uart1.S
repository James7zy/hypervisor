/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "uart1" (HV-053): VM1 of the uart scenario, not the
 * console's focus, so its line comes out whole behind "[vm1] ". Then an
 * OUTSB, which the hypervisor refuses by stopping this vCPU; if it comes
 * back, HC_GUEST_DONE(0xF1).
 */
#define COM1  0x3F8
#define HC_GUEST_DONE 1

    .text
    .code64
    .global main
main:
    leaq hello(%rip), %rsi
    movw $COM1, %dx
1:  lodsb
    testb %al, %al
    jz   2f
    outb %al, %dx
    jmp  1b
2:  leaq hello(%rip), %rsi
    outsb
    movl $HC_GUEST_DONE, %eax
    movl $0xF1, %edi
    vmmcall
3:  jmp  3b

hello: .asciz "uart1 hi\n"
