/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "npt0" (HV-046/AMD): VM0, the Service VM, edits the NPT
 * of VM1 ("npt1") through HC_VM_MEM_REGION and checks it with
 * HC_VM_GPA2HPA. VM1's RAM is GPA 16 MB -> HPA 0x40200000, one 2 MB
 * page; P and F are 4 KB pages inside it, so each edit splits it. With
 * R12 collecting failure bits:
 *   0x001 GPA2HPA(P) wrong            0x002 PROTECT(P, R) failed
 *   0x004 a neighbour moved           0x008 UNMAP(F) / MAP(F <- M) failed
 *   0x010 GPA2HPA(F) is not M         0x020 MAP / UNMAP outside RAM wrong
 *   0x040 RESUME failed               0x080 VM1 still had a vCPU online
 *   0x100 PROTECT(P, RW) failed       0x200 RESET / START failed
 *   0x400 PAUSE failed / VM1 never quiesced
 * Order: HLT (VM1 is queued, so it yields), stop VM1, edit, resume, HLT --
 * VM1 sees MAGIC at F and writes P, an NPF stops it -- wait until VM1 has
 * no vCPU online, stop it, make P writable, reset, start, report.
 */
#define BASE  0x1000000
#define P     (BASE + 0x100000)
#define F     (BASE + 0x102000)
#define M     (BASE + 0x180000)         /* VM0's page, given to VM1 at F */
#define FAR   0x8000000                 /* outside VM1's RAM */
#define MAGIC 0x5AFE0A11
#define VM1_HPA 0x40200000

#define HC_GUEST_DONE    1              /* hypervisor/include/hypercall.h */
#define HC_VM_QUERY      0x100
#define HC_VM_PAUSE      0x101
#define HC_VM_RESUME     0x102
#define HC_VM_START      0x104
#define HC_VM_RESET      0x105
#define HC_VM_MEM_REGION 0x300
#define HC_VM_GPA2HPA    0x301
#define OP_MAP     0                    /* a2 = op | VM_MEM_* << 2 */
#define OP_UNMAP   1
#define OP_PROTECT 2
#define R  1
#define W  2
#define QUIESCED_BIT 33
#define POLLS 100000

/* Hypercall on VM1 with a2..a5; R12 |= bit unless it returns HC_OK. */
.macro HC nr, bit, a2=0, a3=0, a4=0, a5=0
    movl $\nr, %eax
    movl $1, %edi
    movq $\a2, %rsi
    movq $\a3, %rdx
    movq $\a4, %r10
    movq $\a5, %r8
    vmmcall
    testq %rax, %rax
    jz   7f
    orl  $\bit, %r12d
7:
.endm

/* R12 |= bit unless VM1's GPA translates to hpa. */
.macro XLATE gpa, hpa, bit
    movl $HC_VM_GPA2HPA, %eax
    movl $1, %edi
    movq $\gpa, %rsi
    vmmcall
    testq %rax, %rax
    jnz  6f
    cmpq $\hpa, %rdi
    je   7f
6:  orl  $\bit, %r12d
7:
.endm

    .text
    .code64
    .global main
main:
    xorl %r12d, %r12d
    movl $MAGIC, M
    hlt
    call stop1

    XLATE P, VM1_HPA + 0x100000, 0x001
    HC   HC_VM_MEM_REGION, 0x002, OP_PROTECT | (R << 2), P, 0, 0x1000
    XLATE P, VM1_HPA + 0x100000, 0x004
    XLATE P + 0x1000, VM1_HPA + 0x101000, 0x004
    XLATE BASE + 0x1F0000, VM1_HPA + 0x1F0000, 0x004
    HC   HC_VM_MEM_REGION, 0x008, OP_UNMAP, F, 0, 0x1000
    HC   HC_VM_MEM_REGION, 0x008, OP_MAP | ((R | W) << 2), F, M, 0x1000
    XLATE F, M, 0x010
    /* Outside VM1's RAM: map, translate, unmap, then no translation. */
    HC   HC_VM_MEM_REGION, 0x020, OP_MAP | ((R | W) << 2), FAR, M, 0x1000
    XLATE FAR + 0x10, M + 0x10, 0x020
    HC   HC_VM_MEM_REGION, 0x020, OP_UNMAP, FAR, 0, 0x1000
    movl $HC_VM_GPA2HPA, %eax
    movl $1, %edi
    movq $FAR, %rsi
    vmmcall
    testq %rax, %rax
    jnz  1f
    orl  $0x020, %r12d
1:  HC   HC_VM_RESUME, 0x040
    hlt

    /* VM1's NPF turned its only vCPU off. */
    movl $POLLS, %r14d
1:  movl $HC_VM_QUERY, %eax
    movl $1, %edi
    vmmcall
    shrq $17, %rdi
    testw $0x7FFF, %di
    jz   2f
    decl %r14d
    jnz  1b
    orl  $0x080, %r12d
2:  call stop1
    HC   HC_VM_MEM_REGION, 0x100, OP_PROTECT | ((R | W) << 2), P, 0, 0x1000
    HC   HC_VM_RESET, 0x200
    HC   HC_VM_START, 0x200

    movl $HC_GUEST_DONE, %eax
    movl %r12d, %edi
    vmmcall
4:  jmp  4b

/* Pause VM1 and wait until it is quiesced (bounded). Clobbers R14. */
stop1:
    HC   HC_VM_PAUSE, 0x400
    movl $POLLS, %r14d
1:  movl $HC_VM_QUERY, %eax
    movl $1, %edi
    vmmcall
    btq  $QUIESCED_BIT, %rdi
    jc   2f
    decl %r14d
    jnz  1b
    orl  $0x400, %r12d
2:  ret
