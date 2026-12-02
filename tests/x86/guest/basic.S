/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "basic" (HV-052). One image for both VMs of the
 * svm_xvm2 profile (both vCPU0s on pCPU0), after boot.S has entered long
 * mode. With R12 collecting failure bits (never cleared,
 * so a failure in any round reaches the last payload):
 *   0x001 CPUID.1: hypervisor bit clear or XSAVE shown (QEMU runs -hypervisor +xsave)
 *   0x002 CPUID 8000_0001 shows SVM      0x004 HC_VERSION not OK / not major 1
 *   0x008 EFER reads back wrong          0x010/0x020/0x040 FS / GS / KernelGsBase changed
 *   0x080 XMM0 changed                   0x100 a general register changed
 *   0x200 an SVM instruction did not #UD 0x400 INVD did not #UD
 *   0x800 a bad MSR access did not #GP   0x1000 #DB was not delivered
 * FS/GS/KernelGsBase/XMM0 and the seeded registers come from RDTSC, so
 * they differ between the VMs. One HLT (a yield while the other VM is
 * queued), then three rounds of ~0.1 s of exit-free spinning, each ending
 * with HC_GUEST_DONE(fail << 8 | round). Last, from ring 3, a
 * HC_GUEST_DONE(0xBAD) that must be refused (the hypervisor never prints
 * it), then an exit-free loop: the other VM only reaches its third round
 * if the timer preempts this one.
 */
#define BASE    0x1000000
#define IDT     (BASE + 0x13000)
#define SCRATCH (BASE + 0x14000)
#define USTACK  (BASE + 0x1E0000)
#define SPIN    0x4000000
#define HC_VERSION    0          /* hypervisor/include/hypercall.h */
#define HC_GUEST_DONE 1

/* Run `insn` expecting exception `vec`; the handler resumes at 9. */
.macro EXPECT vec, bit, insn:vararg
    movl $0, last_vec
    movq $9f, resume
    \insn
9:  cmpl $\vec, last_vec
    je   8f
    orl  $\bit, %r12d
8:
.endm

    .text
    .code64
    .global main
main:
    xorl %r12d, %r12d
    movq $h_db, %rax
    movl $1, %ecx
    call gate
    movq $h_ud, %rax
    movl $6, %ecx
    call gate
    movq $h_gp, %rax
    movl $13, %ecx
    call gate
    lidt idt_desc

    movl $1, %eax
    cpuid
    btl  $31, %ecx
    jnc  2f
    btl  $26, %ecx
    jnc  1f
2:  orl  $0x01, %r12d
1:  movl $0x80000001, %eax
    cpuid
    btl  $2, %ecx
    jnc  1f
    orl  $0x02, %r12d
1:  movl $HC_VERSION, %eax
    xorl %edi, %edi
    vmmcall
    testq %rax, %rax
    jnz  2f
    shrq $16, %rdi
    cmpq $1, %rdi
    je   1f
2:  orl  $0x04, %r12d
1:  movl $0xC0000080, %ecx
    rdmsr
    andl $0x1500, %eax                  /* SVME LMA LME */
    cmpl $0x500, %eax
    je   1f
    orl  $0x08, %r12d
1:

    /* Isolation: every SVM instruction and INVD must #UD. */
    movq $SCRATCH, %rax
    EXPECT 6, 0x200, vmload %rax
    movq $SCRATCH, %rax
    EXPECT 6, 0x200, vmsave %rax
    EXPECT 6, 0x200, clgi
    EXPECT 6, 0x200, stgi
    /* XSETBV is not probed: with CR4.OSXSAVE clear it #UDs anyway, and a
     * guest setting OSXSAVE gets VMEXIT_INVALID on QEMU (spec, HV-052). */
    EXPECT 6, 0x400, invd
    /* MSRs: unknown, EFER.SVME, EFER.LME off with paging on, PAT type 2. */
    movl $0x1234, %ecx
    EXPECT 13, 0x800, rdmsr
    movl $0xC0000080, %ecx
    rdmsr
    orl  $(1 << 12), %eax
    EXPECT 13, 0x800, wrmsr
    movl $0xC0000080, %ecx
    rdmsr
    andl $~(1 << 8), %eax
    EXPECT 13, 0x800, wrmsr
    movl $0x277, %ecx
    movl $0x00070402, %eax
    movl $0x00070406, %edx
    EXPECT 13, 0x800, wrmsr
    /* #DB (intercepted and re-injected): single-step one instruction. */
    movl $0, last_vec
    pushfq
    orq  $0x100, (%rsp)
    popfq
    nop
    nop
    cmpl $1, last_vec
    je   1f
    orl  $0x1000, %r12d
1:

    rdtsc
    shlq $32, %rdx
    orq  %rdx, %rax
    movabsq $0x7FFFFFFFFFF0, %rdx       /* stays canonical */
    andq %rdx, %rax
    orq  $1, %rax
    movq %rax, %r13
    movq %r13, %xmm0
    movl $0xC0000100, %ecx              /* FS_BASE = v */
    movq %r13, %rax
    call wrmsr64
    movl $0xC0000101, %ecx              /* GS_BASE = v + 2 */
    leaq 2(%r13), %rax
    call wrmsr64
    movl $0xC0000102, %ecx              /* KERNEL_GS_BASE = v + 4 */
    leaq 4(%r13), %rax
    call wrmsr64
    leaq 0x11(%r13), %rbx               /* registers svm_run must carry */
    leaq 0x22(%r13), %rbp
    leaq 0x33(%r13), %rsi
    leaq 0x44(%r13), %r8
    leaq 0x55(%r13), %r9
    leaq 0x66(%r13), %r10
    leaq 0x77(%r13), %r11
    leaq 0x88(%r13), %r15

    hlt
    movl $1, %r14d
round:
    movq $SPIN, %rcx
3:  decq %rcx
    jnz  3b
    movl $0xC0000100, %ecx
    call rdmsr64
    cmpq %r13, %rax
    je   1f
    orl  $0x10, %r12d
1:  movl $0xC0000101, %ecx
    call rdmsr64
    subq $2, %rax
    cmpq %r13, %rax
    je   1f
    orl  $0x20, %r12d
1:  movl $0xC0000102, %ecx
    call rdmsr64
    subq $4, %rax
    cmpq %r13, %rax
    je   1f
    orl  $0x40, %r12d
1:  movq %xmm0, %rax
    cmpq %r13, %rax
    je   1f
    orl  $0x80, %r12d
1:  call check_regs
    movl %r12d, %edi
    shll $8, %edi
    orl  %r14d, %edi
    movl $HC_GUEST_DONE, %eax
    vmmcall
    call check_regs
    incl %r14d
    cmpl $3, %r14d
    jbe  round

    /* Ring 3: the hypercall must be refused (never printed). */
    pushq $0x23
    pushq $USTACK
    pushq $0x2
    pushq $0x1B
    pushq $user
    iretq
user:
    movl $HC_GUEST_DONE, %eax
    movl $0xBAD, %edi
    vmmcall
4:  jmp  4b

/* R12 |= 0x100 unless the seeded registers still hold r13 + k. */
check_regs:
    leaq 0x11(%r13), %rax
    cmpq %rax, %rbx
    jne  1f
    leaq 0x22(%r13), %rax
    cmpq %rax, %rbp
    jne  1f
    leaq 0x33(%r13), %rax
    cmpq %rax, %rsi
    jne  1f
    leaq 0x44(%r13), %rax
    cmpq %rax, %r8
    jne  1f
    leaq 0x55(%r13), %rax
    cmpq %rax, %r9
    jne  1f
    leaq 0x66(%r13), %rax
    cmpq %rax, %r10
    jne  1f
    leaq 0x77(%r13), %rax
    cmpq %rax, %r11
    jne  1f
    leaq 0x88(%r13), %rax
    cmpq %rax, %r15
    je   2f
1:  orl  $0x100, %r12d
2:  ret

/* IDT gate ECX -> handler RAX (64-bit interrupt gate, CS 0x08). */
gate:
    shll $4, %ecx
    addl $IDT, %ecx
    movq %rax, %rdx
    andl $0xFFFF, %edx
    orl  $(0x08 << 16), %edx
    movl %edx, (%rcx)
    movq %rax, %rdx
    andl $0xFFFF0000, %edx
    orl  $0x8E00, %edx
    movl %edx, 4(%rcx)
    shrq $32, %rax
    movl %eax, 8(%rcx)
    movl $0, 12(%rcx)
    ret

h_db:
    movl $1, last_vec
    andq $~0x100, 16(%rsp)              /* clear TF in the saved RFLAGS */
    iretq
h_gp:
    addq $8, %rsp                       /* error code */
    movl $13, last_vec
    jmp  h_resume
h_ud:
    movl $6, last_vec
h_resume:
    pushq %rax
    movq resume, %rax
    movq %rax, 8(%rsp)
    popq %rax
    iretq

/* MSR ECX <- RAX, and RAX <- MSR ECX */
wrmsr64:
    movq %rax, %rdx
    shrq $32, %rdx
    wrmsr
    ret
rdmsr64:
    rdmsr
    shlq $32, %rdx
    orq  %rdx, %rax
    ret

    .data
    .align 8
last_vec:
    .long 0, 0
resume:
    .quad 0
idt_desc:
    .word 256 * 16 - 1
    .quad IDT
