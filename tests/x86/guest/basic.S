/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "basic". One image for both VMs of the
 * svm_xvm2 profile (both vCPU0s on pCPU0), after boot.S has entered long
 * mode. With R12 collecting failure bits (never cleared,
 * so a failure in any round reaches the last payload):
 *   0x001 CPUID.1: hypervisor bit clear or XSAVE shown (QEMU runs -hypervisor +xsave)
 *   0x002 CPUID 8000_0001 shows SVM      0x004 HC_VERSION not OK / not major 1
 *   0x008 EFER reads back wrong          0x010/0x020/0x040 FS / GS / KernelGsBase changed
 *   0x080 XMM0 changed                   0x100 a general register changed
 *   0x200 an SVM instruction did not #UD 0x400 INVD did not #UD
 *   0x800 a bad MSR access did not #GP   0x1000 #DB was not delivered
 *   0x2000 DR0-DR3 changed               0x4000 DR6 changed
 *   0x8000 DR7 changed                   0x10000 entered with the debug
 *   registers off their reset values (DR0-DR3 0, DR6 0xFFFF0FF0, DR7 0x400)
 *   0x20000 a DR0 instruction breakpoint did not reach the #DB handler
 *   with DR6.B0              0x40000 the single step's #DB had no DR6.BS
 *   0x80000 ICEBP's #DB returned to the ICEBP byte (a trap: it returns
 *   past it; the handler skips the byte so the test goes on)
 *   0x100000 ICEBP changed DR6      0x200000 ICEBP raised no #DB
 *   0x400000 with DR7.GD set, MOV to DR0 did not fault on the MOV with
 *   DR6.BD set and GD clear in the handler, or the next DR access faulted
 *   0x800000 with DR7.GD set, a single step (DR6.BS, no BD) or, on VMX, an
 *   ICEBP did not reach the handler exactly once with GD clear (the last
 *   bit: the payload is fail << 8 in 32 bits)
 * FS/GS/KernelGsBase/XMM0, DR0-DR3 and the seeded registers come from
 * RDTSC, so they differ between the VMs; so does each round's DR6
 * (B0-B3, a nibble of the seed per round), and DR7 is LE | GE, the
 * reset value's bit 10 kept. The debug registers are no exit's state:
 * each vCPU's must survive the other VM's runs on its pCPU. One HLT (a yield while the other VM is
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
    movq %db0, %rax
    movq %db1, %rdx
    orq  %rdx, %rax
    movq %db2, %rdx
    orq  %rdx, %rax
    movq %db3, %rdx
    orq  %rdx, %rax
    jnz  2f
    movq %db6, %rax
    movl $0xFFFF0FF0, %edx
    cmpq %rdx, %rax
    jne  2f
    movq %db7, %rax
    cmpq $0x400, %rax
    je   1f
2:  orl  $0x10000, %r12d
1:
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
     * guest setting OSXSAVE gets VMEXIT_INVALID on QEMU (spec). */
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
1:  testl $0x4000, last_dr6
    jnz  1f
    orl  $0x40000, %r12d
1:  /* DR0 on bp_at (L0, execute, 1 byte); the handler's RF steps past it. */
    movl $0xFFFF0FF0, %eax
    movq %rax, %db6
    movq $bp_at, %rax
    movq %rax, %db0
    movl $0x401, %eax
    movq %rax, %db7
    movl $0, last_vec
    movl $0, last_dr6
bp_at:
    nop
    movl $0x400, %eax
    movq %rax, %db7
    cmpl $1, last_vec
    jne  2f
    testl $1, last_dr6
    jnz  1f
2:  orl  $0x20000, %r12d
1:  /* ICEBP (INT1): a #DB trap past the byte, DR6 untouched. */
    movl $0xFFFF0FF5, %eax
    movq %rax, %db6
    movl $0, last_vec
icebp_at:
    .byte 0xf1
icebp_after:
    cmpl $1, last_vec
    je   1f
    orl  $0x200000, %r12d
1:  movq last_rip, %rax
    cmpq $icebp_after, %rax
    je   1f
    orl  $0x80000, %r12d
1:  movl $0xFFFF0FF5, %eax
    cmpl %eax, last_dr6
    je   1f
    orl  $0x100000, %r12d
1:  /* DR7.GD: the MOV faults before writing; the handler skips it. */
    movl $0xFFFF0FF0, %eax
    movq %rax, %db6
    movl $0x2400, %eax
    movq %rax, %db7
    movl $0, last_vec
    movq $0, last_rip
    movl $0x2000, last_dr7
gd_at:
    movq %rax, %db0
gd_after:
    cmpl $1, last_vec
    jne  2f
    cmpq $gd_at, last_rip
    jne  2f
    testl $0x2000, last_dr6
    jz   2f
    testl $0x2000, last_dr7
    jnz  2f
    movl $0, last_vec
    movq %db7, %rax                     /* GD is clear now: no fault */
    cmpl $0, last_vec
    je   1f
2:  orl  $0x400000, %r12d
1:  /* GD set, then a #DB from TF and one from ICEBP: each one delivery
     * with GD clear, so the handler's own DR6 read does not nest a BD.
     * DR6 reset first: BD and BS are sticky, the GD case left BD set. */
    movl $0xFFFF0FF0, %eax
    movq %rax, %db6
    movl $0x2400, %eax
    movq %rax, %db7
    movl $0, db_count
    movl $0, last_dr6
    movl $0x2000, last_dr7
    pushfq
    orq  $0x100, (%rsp)
    popfq
    nop
    nop
    cmpl $1, db_count
    jne  2f
    testl $0x4000, last_dr6
    jz   2f
    testl $0x2000, last_dr6             /* no BD: no nested general detect */
    jnz  2f
    testl $0x2000, last_dr7
    jnz  2f
#ifdef vmmcall                          /* VMX builds define it (VMCALL) */
    /* SVM has no #DB intercept for ICEBP (APM), so GD is the CPU's to
     * clear there -- and TCG leaves it set. VMX exits on it. */
    movl $0x2400, %eax
    movq %rax, %db7
    movl $0, db_count
    movl $0x2000, last_dr7
gdicebp_at:
    .byte 0xf1
gdicebp_after:
    cmpl $1, db_count
    jne  2f
    testl $0x2000, last_dr7
    jnz  2f
#endif
    jmp  1f
2:  orl  $0x800000, %r12d
1:  movl $0x400, %eax
    movq %rax, %db7
    movl $0xFFFF0FF0, %eax
    movq %rax, %db6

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
    leaq 0x99(%r13), %rax
    movq %rax, %db0
    leaq 0xAA(%r13), %rax
    movq %rax, %db1
    leaq 0xBB(%r13), %rax
    movq %rax, %db2
    leaq 0xCC(%r13), %rax
    movq %rax, %db3
    movl $0x700, %eax
    movq %rax, %db7

    hlt
    movl $1, %r14d
    call dr6_want
    movq %rax, %db6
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
    call check_dbg
    movl %r12d, %edi
    shll $8, %edi
    orl  %r14d, %edi
    movl $HC_GUEST_DONE, %eax
    vmmcall
    call check_regs
    incl %r14d
    call dr6_want
    movq %rax, %db6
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

/* R12 |= 0x2000 / 0x4000 / 0x8000 unless DR0-DR3 still hold r13 + k,
 * DR6 round R14's value, DR7 0x700. */
check_dbg:
    movq %db0, %rax
    leaq 0x99(%r13), %rdx
    cmpq %rdx, %rax
    jne  1f
    movq %db1, %rax
    leaq 0xAA(%r13), %rdx
    cmpq %rdx, %rax
    jne  1f
    movq %db2, %rax
    leaq 0xBB(%r13), %rdx
    cmpq %rdx, %rax
    jne  1f
    movq %db3, %rax
    leaq 0xCC(%r13), %rdx
    cmpq %rdx, %rax
    je   2f
1:  orl  $0x2000, %r12d
2:  call dr6_want
    movq %db6, %rdx
    cmpq %rax, %rdx
    je   1f
    orl  $0x4000, %r12d
1:  movq %db7, %rax
    cmpq $0x700, %rax
    je   1f
    orl  $0x8000, %r12d
1:  ret

/* RAX = round R14's DR6: the fixed ones, B0-B3 from nibble R14 of r13. */
dr6_want:
    leal (,%r14,4), %ecx
    movq %r13, %rax
    shrq %cl, %rax
    andl $0xF, %eax
    orl  $0xFFFF0FF0, %eax
    ret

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
    incl db_count                       /* before any DR access: counts a nested BD */
    pushq %rax
    movq %db6, %rax
    movl %eax, last_dr6
    movq 8(%rsp), %rax
    movq %rax, last_rip
    cmpq $icebp_at, %rax
    jne  7f
    movq $icebp_after, 8(%rsp)          /* delivered on the ICEBP byte: step past */
#ifdef vmmcall
7:  cmpq $gdicebp_at, %rax
    jne  7f
    movq $gdicebp_after, 8(%rsp)
#endif
7:  cmpq $gd_at, %rax
    jne  7f
    movq $gd_after, 8(%rsp)             /* a fault on the MOV: skip it */
7:  movq %db7, %rax
    movl %eax, last_dr7
    popq %rax
    movl $1, last_vec
    andq $~0x100, 16(%rsp)              /* clear TF in the saved RFLAGS */
    orq  $0x10000, 16(%rsp)             /* RF: a fault-class breakpoint is not re-taken */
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
last_dr6:
    .long 0, 0
last_rip:
    .quad 0
last_dr7:
    .long 0, 0
db_count:
    .long 0, 0
resume:
    .quad 0
idt_desc:
    .word 256 * 16 - 1
    .quad IDT
