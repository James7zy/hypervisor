/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "npt1" (HV-046/AMD): VM1 of the npt scenario, edited by
 * "npt0" (VM0, the Service VM). A counter in its own RAM tells the boots
 * apart (reset does not clear memory, HV-035).
 * First boot: wait, yielding with HLT, until page F reads MAGIC -- VM0
 * swaps its own page in for F only after making P read-only -- then write
 * P. That must stop this vCPU with an NPF; if it does not, report 0xF1.
 * Second boot (VM0 made P writable again, reset and started us): write
 * and read back P (fail 0x1), find MAGIC at F (0x2), report
 * HC_GUEST_DONE(fail << 8 | 2).
 */
#define BASE  0x1000000
#define P     (BASE + 0x100000)
#define BOOTS (BASE + 0x101000)
#define F     (BASE + 0x102000)
#define MAGIC 0x5AFE0A11
#define HC_GUEST_DONE 1

    .text
    .code64
    .global main
main:
    incl BOOTS
    cmpl $1, BOOTS
    jne  second
1:  cmpl $MAGIC, F
    je   2f
    hlt
    jmp  1b
2:  movl $0x11, P
    movl $HC_GUEST_DONE, %eax
    movl $0xF1, %edi
    vmmcall
3:  jmp  3b

second:
    xorl %r12d, %r12d
    movl $0x22, P
    cmpl $0x22, P
    je   1f
    orl  $0x1, %r12d
1:  cmpl $MAGIC, F
    je   1f
    orl  $0x2, %r12d
1:  movl %r12d, %edi
    shll $8, %edi
    orl  $2, %edi
    movl $HC_GUEST_DONE, %eax
    vmmcall
2:  jmp  2b
