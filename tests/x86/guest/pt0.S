/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "pt0" (HV-057), VM0 of the svm_x86_pt profile: the edu
 * device at 0:4.0 is VM1's, so through configuration mechanism one VM0
 * reads all ones for it. HC_GUEST_DONE(what 0:4.0's ID reads), so x1 must
 * be 0xffffffff; then HLT forever.
 */
#define HC_GUEST_DONE 1

    .text
    .code64
    .global main
main:
    movl $0x80002000, %eax              /* enable | 0:4.0, register 0 */
    movw $0xCF8, %dx
    outl %eax, %dx
    movw $0xCFC, %dx
    inl  %dx, %eax
    movl %eax, %edi
    movl $HC_GUEST_DONE, %eax
    vmmcall
1:  hlt
    jmp  1b
