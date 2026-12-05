/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "pt0" (HV-057), VM0 -- the Service VM -- of the svm_x86_pt
 * profile: the edu device at 0:4.0 is VM1's, so through configuration
 * mechanism one VM0 reads all ones for it.
 *
 * HSM-009: then it gives VM1 the third edu (0:6.0, no static table names
 * it) at run time. Both vCPU0s share pCPU0; VM0 polls, and VM1 runs on
 * time slices. R12 collects failure bits:
 *   0x01 VM1 (pt1) never parked after its first run
 *   0x02 ASSIGN to a STARTED VM1: not EINVAL
 *   0x04 PAUSE / quiesce / DESTROY / CREATE of VM1 failed
 *   0x08 ASSIGN to an EMPTY VM1: not EINVAL
 *   0x10 ASSIGN 0:4.0 (VM1's by configuration): not EBUSY
 *   0x20 DEASSIGN 0:4.0 (not a run-time one): not ENODEV
 *   0x40 ASSIGN to itself (VM0): not EINVAL
 *   0x80 ASSIGN to VM 7 (none): not ENODEV
 *   0x100 ASSIGN 0:1.0 (AMD-Vi) / 0x200 0:1f.0 (LPC, COM1): not EPERM
 *         (VTD, built for X86=vmx: 0:1.0 is absent, not ENODEV)
 *   0x400 ASSIGN 0:9.0 (absent): not ENODEV
 *   0x800 DEASSIGN 0:6.0 (VM1 does not hold it): not ENODEV
 *   0x1000 ASSIGN 0:6.0 failed / 0x2000 twice: not EBUSY
 *   0x4000 DEASSIGN 0:6.0 failed / 0x8000 ASSIGN again failed
 *   0x10000 START failed / 0x20000 VM1 never parked after its second run
 *   0x40000 after DESTROY and CREATE, ASSIGN 0:6.0 failed: not reclaimed
 * pt1's second run sees and drives 0:6.0 (its own verdict). Then
 * HC_GUEST_DONE(R12 << 32 | what 0:4.0's ID reads), so x1 must be
 * 0xffffffff; then HLT forever.
 */
#define HC_GUEST_DONE   1
#define HC_VM_QUERY     0x100
#define HC_VM_PAUSE     0x101
#define HC_VM_CREATE    0x103
#define HC_VM_START     0x104
#define HC_VM_DESTROY   0x106
#define HC_DEV_ASSIGN   0x500
#define HC_DEV_DEASSIGN 0x501
#define QUIESCED_BIT    33
#define EDU2            0x30            /* 0:6.0 */

/* Call `nr`(vmid, dev) (RDI, RSI); R12 |= bit unless RAX == want. */
.macro DEV nr, vmid, dev, want, bit
    movl $\nr, %eax
    movl $\vmid, %edi
    movl $\dev, %esi
    vmmcall
    cmpq $\want, %rax
    je   7f
    orl  $\bit, %r12d
7:
.endm

/* Lifecycle call `nr` on VM1; R12 |= bit unless it returns HC_OK. */
.macro HC1 nr, bit
    movl $\nr, %eax
    movl $1, %edi
    vmmcall
    testq %rax, %rax
    jz   7f
    orl  $\bit, %r12d
7:
.endm

    .text
    .code64
    .global main
main:
    xorl %r12d, %r12d
    movl $0x80002000, %eax              /* enable | 0:4.0, register 0 */
    movw $0xCF8, %dx
    outl %eax, %dx
    movw $0xCFC, %dx
    inl  %dx, %eax
    movl %eax, %r13d

    movl $0x01, %ebx
    call parked
    DEV  HC_DEV_ASSIGN, 1, EDU2, -1, 0x02
    call stop1
    HC1  HC_VM_DESTROY, 0x04
    DEV  HC_DEV_ASSIGN, 1, EDU2, -1, 0x08
    HC1  HC_VM_CREATE, 0x04
    DEV  HC_DEV_ASSIGN, 1, 0x20, -5, 0x10
    DEV  HC_DEV_DEASSIGN, 1, 0x20, -4, 0x20
    DEV  HC_DEV_ASSIGN, 0, EDU2, -1, 0x40
    DEV  HC_DEV_ASSIGN, 7, EDU2, -4, 0x80
#ifdef VTD
    DEV  HC_DEV_ASSIGN, 1, 0x08, -4, 0x100      /* VT-d is no PCI function: 0:1.0 absent */
#else
    DEV  HC_DEV_ASSIGN, 1, 0x08, -2, 0x100
#endif
    DEV  HC_DEV_ASSIGN, 1, 0xF8, -2, 0x200
    DEV  HC_DEV_ASSIGN, 1, 0x48, -4, 0x400
    DEV  HC_DEV_DEASSIGN, 1, EDU2, -4, 0x800
    DEV  HC_DEV_ASSIGN, 1, EDU2, 0, 0x1000
    DEV  HC_DEV_ASSIGN, 1, EDU2, -5, 0x2000
    DEV  HC_DEV_DEASSIGN, 1, EDU2, 0, 0x4000
    DEV  HC_DEV_ASSIGN, 1, EDU2, 0, 0x8000
    HC1  HC_VM_START, 0x10000
    movl $0x20000, %ebx
    call parked
    call stop1
    HC1  HC_VM_DESTROY, 0x04
    HC1  HC_VM_CREATE, 0x04
    DEV  HC_DEV_ASSIGN, 1, EDU2, 0, 0x40000

    movq %r12, %rdi
    shlq $32, %rdi
    orq  %r13, %rdi
    movl $HC_GUEST_DONE, %eax
    vmmcall
1:  hlt
    jmp  1b

/* Wait (TSC-bounded, ~10 s on TCG) until VM1 has no vCPU on -- pt1 ends
 * parked; R12 |= EBX if it never does. */
parked:
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    movq %rdx, %r14
    movabsq $20000000000, %rax
    addq %rax, %r14
1:  movl $HC_VM_QUERY, %eax
    movl $1, %edi
    vmmcall
    shrq $17, %rdi
    testl $0x7FFF, %edi
    jz   2f
    pause
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    cmpq %r14, %rdx
    jb   1b
    orl  %ebx, %r12d
2:  ret

/* Pause VM1 and wait until it is quiesced (bounded). */
stop1:
    HC1  HC_VM_PAUSE, 0x04
    movl $100000, %r14d
1:  movl $HC_VM_QUERY, %eax
    movl $1, %edi
    vmmcall
    btq  $QUIESCED_BIT, %rdi
    jc   2f
    decl %r14d
    jnz  1b
    orl  $0x04, %r12d
2:  ret
