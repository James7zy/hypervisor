/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "lifecycle" (HV-045/AMD), VM0 -- the Service VM -- of the
 * svm_xvm2 profile, with "basic" as VM1 (both vCPU0s on pCPU0). After
 * boot.S, each HLT lets VM1 run up to its own HLT (or at most a time slice
 * of its first round) -- VM1 is always queued then, so HLT yields; with no
 * wake source yet (HV-042/AMD) a HLT on an empty queue would block VM0 for
 * good. With R12 collecting failure bits:
 *   0x01 PAUSE(1) failed           0x02 VM1 never reported quiesced
 *   0x04 DESTROY(1) failed         0x08 a CREATE(1) failed
 *   0x10 a cycle's DESTROY failed  0x20 START(1) failed
 *   0x40 RESET(1) failed
 *   0x80 PTDEV_ASSIGN(VM1, host GSI 21 -> pin 17, level) failed
 *   0x100 (HV-048) that binding did not survive RESET(1): assigning it
 *        again succeeded
 *   0x200 (HV-048) it survived DESTROY(1): assigning it to the next VM1
 *        failed. Nothing drives GSI 21 on pc; only the binding is checked
 * VM1 is stopped (pause, wait for quiesced), reset, started and run, then
 * stopped and destroyed; 20 times created, started, run, stopped and
 * destroyed; 300 times created and destroyed -- the 256-page NPT pool runs
 * dry if a cycle leaks a page -- and finally created and started. The
 * verdict goes out as HC_GUEST_DONE(R12), then an exit-free loop: VM1 runs
 * its three ~0.1 s rounds only in the last incarnation, on time slices.
 */
#define HC_GUEST_DONE 1            /* hypervisor/include/hypercall.h */
#define HC_VM_QUERY   0x100
#define HC_VM_PAUSE   0x101
#define HC_VM_CREATE  0x103
#define HC_VM_START   0x104
#define HC_VM_RESET   0x105
#define HC_VM_DESTROY 0x106
#define HC_PTDEV_ASSIGN 0x404
#define QUIESCED_BIT  33
#define POLLS         100000
#define RUNS          20
#define CYCLES        300

/* Hypercall `nr` on VM1; R12 |= bit unless it returns HC_OK. */
.macro HC1 nr, bit
    movl $\nr, %eax
    movl $1, %edi
    vmmcall
    testq %rax, %rax
    jz   7f
    orl  $\bit, %r12d
7:
.endm

/* PTDEV_ASSIGN(VM1, GSI 21, pin 17, level) (ADR-0034: RDI, RSI, RDX,
 * R10); RAX = its result. */
.macro PT21
    movl $HC_PTDEV_ASSIGN, %eax
    movl $1, %edi
    movl $21, %esi
    movl $17, %edx
    movl $1, %r10d
    vmmcall
.endm

    .text
    .code64
    .global main
main:
    xorl %r12d, %r12d
    hlt
    call stop1
    PT21
    testq %rax, %rax
    jz   6f
    orl  $0x80, %r12d
6:  HC1  HC_VM_RESET, 0x40
    PT21                                /* still bound: must be refused */
    testq %rax, %rax
    jnz  6f
    orl  $0x100, %r12d
6:  HC1  HC_VM_START, 0x20
    hlt
    call stop1
    HC1  HC_VM_DESTROY, 0x04
    HC1  HC_VM_CREATE, 0x08
    PT21                                /* released with the old VM1 */
    testq %rax, %rax
    jz   6f
    orl  $0x200, %r12d
6:  HC1  HC_VM_DESTROY, 0x04

    movl $RUNS, %r15d
5:  HC1  HC_VM_CREATE, 0x08
    HC1  HC_VM_START, 0x20
    hlt
    call stop1
    HC1  HC_VM_DESTROY, 0x04
    decl %r15d
    jnz  5b

    movl $CYCLES, %r14d
3:  HC1  HC_VM_CREATE, 0x08
    HC1  HC_VM_DESTROY, 0x10
    decl %r14d
    jnz  3b

    HC1  HC_VM_CREATE, 0x08
    HC1  HC_VM_START, 0x20

    movl $HC_GUEST_DONE, %eax
    movl %r12d, %edi
    vmmcall
4:  jmp  4b

/* Pause VM1 and wait until it is quiesced (bounded). Clobbers R14. */
stop1:
    HC1  HC_VM_PAUSE, 0x01
    movl $POLLS, %r14d
1:  movl $HC_VM_QUERY, %eax
    movl $1, %edi
    vmmcall
    btq  $QUIESCED_BIT, %rdi
    jc   2f
    decl %r14d
    jnz  1b
    orl  $0x02, %r12d
2:  ret
