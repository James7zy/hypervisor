/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "irq" (HV-042/AMD slice B1), VM0. It first spins on the
 * TSC past a 10 ms quantum (4 x 10^8 cycles: ~100-200 ms at the host TSC
 * rate TCG passes through; a quantum switches only with VM1 queued), so
 * VM1 ("irq1") has run and parked its vCPU: this one is then alone on
 * pCPU0 and a HLT has no sibling to yield to. Then: the vCPU's own
 * xAPIC at 0xFEE00000 (mapped here through PDPT[3]), self-IPIs through the
 * ICR, and the hypervisor's injection. Every handler logs its vector, the
 * PPR it saw and `marker`, then EOIs. R12 collects failure bits:
 *   0x01 IF = 0: a self-IPI waits in IRR across an exit, nothing delivered
 *   0x02 STI delivers it once, right after the shadowed NOP (window
 *        exit), in service while handled (PPR 0x40), and EOI empties ISR,
 *        IRR and PPR
 *   0x04 TPR 0x50 holds 0x45 with IF = 1; TPR 0 lets it in
 *   0x08 0x41 and 0x61 pending together: 0x61 first
 *   0x10 STI; HLT with 0x42 pending: HLT does not block and the interrupt
 *        arrives before the instruction after HLT (the shadow ends there)
 *   0x20 LAPIC timer, one-shot (slice C): masked, it expires silently; then
 *        0x50 after 2 x 10^7 TSC cycles wakes a HLT (the vCPU blocks: only
 *        the timer callback can wake it), counting down before, 0 after
 *   0x40 periodic: 0x51 twice, then initial count 0 stops it (no tick
 *        across three more periods)
 *   0x80 TSC-deadline: CPUID.1 ECX[24], 0x52 by IA32_TSC_DEADLINE wakes a
 *        HLT, and the MSR reads 0 once it fired
 *   0x100 x2APIC (slice B2): CPUID.1 ECX[21] and APIC ID 0; IA32_APIC_BASE
 *        reads 0xFEE00900, then EXTD sticks; ID 0 and LDR 1 by MSR; the ICR
 *        MSR (physical, ID 0) and SELF_IPI with IF = 0 deliver 0x41 then
 *        0x40 at STI; TPR 0x50 by MSR holds a SELF_IPI 0x45 until TPR 0;
 *        an all-but-self IPI reaches nobody (vCPU1 is off)
 *   0x200 vIOAPIC (slice D), lines driven by this Service VM's own
 *        HC_VM_IRQLINE: VER 0x00170011, RTE6 reset masked; an edge pulse
 *        on RTE6 0x62 arrives once; masked, a pulse is lost (not even on
 *        unmask); level RTE5 0x63 raised while masked arrives on unmask,
 *        again after the first EOI (still high), and not after the second
 *        handler lowers the line before its EOI; remote IRR is then clear
 *   0x400 CR8 (HV-042/Intel: TPR shadow, or CR8 exits without it): CR8 5
 *        holds a SELF_IPI 0x45 with IF = 1, reads back 5 and as TPR 0x50;
 *        CR8 0 lets it in -- at once on VMX (the TPR-below-threshold or
 *        CR8 exit), at the next exit on SVM (V_TPR, svm.c's ponytail)
 * then HC_GUEST_DONE(fail << 8).
 */
#define BASE    0x1000000
#define PDPT    (BASE + 0x11000)
#define IDT     (BASE + 0x13000)
#define PD3     (BASE + 0x15000)
#define APIC    0xFEE00000
#define SELF    0x40000                     /* ICR: fixed, self shorthand */
#define HC_GUEST_DONE 1
#define HC_VM_IRQLINE 0x402
#define IOAPIC  0xFEC00000

/* I/O APIC register `sel` = `val`, or into EAX (R14 = IOAPIC). */
.macro IOW sel, val
    movl $\sel, (%r14)
    movl $\val, 0x10(%r14)
.endm
.macro IOR sel
    movl $\sel, (%r14)
    movl 0x10(%r14), %eax
.endm

/* HC_VM_IRQLINE on this VM (ID 0): op 0 low, 1 high, 2 pulse. */
.macro IRQLINE pin, op
    movl $HC_VM_IRQLINE, %eax
    xorl %edi, %edi
    movl $\pin, %esi
    movl $\op, %edx
    vmmcall
.endm

.macro HANDLER vec
h_\vec:
    pushq %rax
    movl $\vec, %eax
    jmp  h_common
.endm

.macro GATE vec
    movq $h_\vec, %rax
    movl $\vec, %ecx
    call gate
.endm

/* Spin until the TSC has advanced by `n`. */
.macro SPIN n
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    movq %rdx, %rsi
    addq $\n, %rsi
1:  rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    cmpq %rsi, %rdx
    jb   1b
.endm

/* Fail with `bit` unless the 32-bit `mem` == `want`. */
.macro CHECK mem, want, bit
    cmpl $\want, \mem
    je   1f
    orl  $\bit, %r12d
1:
.endm

    .text
    .code64
    .global main
main:
    xorl %r12d, %r12d
    SPIN 400000000
    movl $PD3, %edi
    xorl %eax, %eax
    movl $1024, %ecx
    rep stosl
    movl $(APIC + 0x93), PD3 + 503 * 8      /* P RW PCD PS: 2 MB at APIC */
    movl $(PD3 + 3), PDPT + 3 * 8
    movq %cr3, %rax
    movq %rax, %cr3
    GATE 0x40
    GATE 0x41
    GATE 0x42
    GATE 0x45
    GATE 0x61
    GATE 0x50
    GATE 0x51
    GATE 0x52
    GATE 0x62
    GATE 0x63
    lidt idt_desc
    movl $APIC, %ebx                        /* kept in RBX throughout */
    movl $0x1FF, 0xF0(%rbx)                 /* SVR: software-enabled */

    /* 0x01 */
    cli
    movl $(SELF | 0x40), 0x300(%rbx)
    movl 0x20(%rbx), %eax                   /* another exit */
    CHECK nlog, 0, 0x01
    movl 0x220(%rbx), %eax                  /* IRR[95:64] */
    movl %eax, tmp
    CHECK tmp, 1, 0x01

    /* 0x02 */
    sti
    nop
    CHECK nlog, 1, 0x02
    CHECK vlog, 0x40, 0x02
    CHECK plog, 0x40, 0x02
    movl 0x120(%rbx), %eax                  /* ISR[95:64] */
    movl 0x220(%rbx), %ecx                  /* only MOV is emulated */
    orl  %ecx, %eax
    movl 0x0A0(%rbx), %ecx                  /* PPR */
    orl  %ecx, %eax
    movl %eax, tmp
    CHECK tmp, 0, 0x02

    /* 0x04 */
    movl $0x50, 0x80(%rbx)
    movl $(SELF | 0x45), 0x300(%rbx)
    movl 0x20(%rbx), %eax
    CHECK nlog, 1, 0x04
    movl $0, 0x80(%rbx)
    nop
    CHECK nlog, 2, 0x04
    CHECK vlog + 4, 0x45, 0x04

    /* 0x08 */
    cli
    movl $(SELF | 0x41), 0x300(%rbx)
    movl $(SELF | 0x61), 0x300(%rbx)
    sti
    nop
    CHECK nlog, 4, 0x08
    CHECK vlog + 8, 0x61, 0x08
    CHECK vlog + 12, 0x41, 0x08

    /* 0x10 */
    cli
    movl $(SELF | 0x42), 0x300(%rbx)
    movl $0, marker
    sti
    hlt
    movl $1, marker
    CHECK nlog, 5, 0x10
    CHECK vlog + 16, 0x42, 0x10
    CHECK mlog + 16, 0, 0x10

    /* 0x20: armed with IF = 0, waited for by STI; HLT (an early expiry
     * then just keeps the HLT from blocking) */
    movl $0xB, 0x3E0(%rbx)                  /* divide by 1 */
    movl $0x10050, 0x320(%rbx)              /* one-shot, masked */
    movl $20000000, 0x380(%rbx)
    SPIN 40000000
    CHECK nlog, 5, 0x20
    movl 0x390(%rbx), %eax                  /* it ran out all the same */
    movl %eax, tmp
    CHECK tmp, 0, 0x20
    cli
    movl $0x50, 0x320(%rbx)
    movl $20000000, 0x380(%rbx)
    movl 0x390(%rbx), %eax
    testl %eax, %eax
    jnz  1f
    orl  $0x20, %r12d
1:  sti
    hlt
    CHECK nlog, 6, 0x20
    CHECK vlog + 20, 0x50, 0x20
    movl 0x390(%rbx), %eax
    movl %eax, tmp
    CHECK tmp, 0, 0x20

    /* 0x40: two ticks, then initial count 0 stops it for good */
    cli
    movl $0x20051, 0x320(%rbx)              /* periodic */
    movl $20000000, 0x380(%rbx)
2:  sti
    hlt
    cmpl $8, nlog
    jb   2b
    cli
    movl $0, 0x380(%rbx)
    sti
    nop                                     /* a tick already in IRR lands here */
    CHECK vlog + 24, 0x51, 0x40
    CHECK vlog + 28, 0x51, 0x40
    movl nlog, %eax
    movl %eax, tmp
    SPIN 60000000
    movl nlog, %eax
    cmpl %eax, tmp
    je   1f
    orl  $0x40, %r12d
1:

    /* 0x80 */
    pushq %rbx
    movl $1, %eax
    cpuid
    popq %rbx
    btl  $24, %ecx
    jc   1f
    orl  $0x80, %r12d
1:  movl nlog, %r13d
    cli
    movl $0x40052, 0x320(%rbx)              /* TSC-deadline */
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    addq $20000000, %rdx
    movl %edx, %eax
    shrq $32, %rdx
    movl $0x6E0, %ecx
    wrmsr
    sti
    hlt
    leal 1(%r13), %eax
    cmpl %eax, nlog
    jne  2f
    movl vlog(, %r13, 4), %eax
    cmpl $0x52, %eax
    je   1f
2:  orl  $0x80, %r12d
1:  movl $0x6E0, %ecx
    rdmsr
    orl  %edx, %eax
    movl %eax, tmp
    CHECK tmp, 0, 0x80

    /* 0x100 */
    cli                                     /* handlers need RBX */
    pushq %rbx
    movl $1, %eax
    cpuid
    movl %ebx, %eax
    popq %rbx
    sti
    shrl $24, %eax
    movl %eax, tmp
    CHECK tmp, 0, 0x100                     /* APIC ID */
    shrl $21, %ecx
    andl $1, %ecx
    movl %ecx, tmp
    CHECK tmp, 1, 0x100                     /* x2APIC */
    movl $0x1B, %ecx
    rdmsr
    movl %eax, tmp
    CHECK tmp, 0xFEE00900, 0x100
    orl  $0x400, %eax                       /* EXTD: into x2APIC */
    wrmsr
    rdmsr
    movl %eax, tmp
    CHECK tmp, 0xFEE00D00, 0x100
    movl $0x802, %ecx
    rdmsr
    movl %eax, tmp
    CHECK tmp, 0, 0x100
    movl $0x80D, %ecx
    rdmsr
    movl %eax, tmp
    CHECK tmp, 1, 0x100
    movl nlog, %r13d
    cli
    xorl %edx, %edx
    movl $0x40, %eax                        /* fixed, physical, ID 0 */
    movl $0x830, %ecx
    wrmsr
    movl $0x41, %eax
    movl $0x83F, %ecx                       /* SELF_IPI */
    wrmsr
    sti
    nop
    leal 2(%r13), %eax
    movl %eax, tmp
    movl nlog, %eax
    cmpl tmp, %eax
    je   1f
    orl  $0x100, %r12d
1:  movl vlog(, %r13, 4), %eax
    movl %eax, tmp
    CHECK tmp, 0x41, 0x100
    movl vlog + 4(, %r13, 4), %eax
    movl %eax, tmp
    CHECK tmp, 0x40, 0x100
    movl $0x808, %ecx                       /* TPR */
    xorl %edx, %edx
    movl $0x50, %eax
    wrmsr
    rdmsr
    movl %eax, tmp
    CHECK tmp, 0x50, 0x100
    movl $0x45, %eax
    movl $0x83F, %ecx
    wrmsr
    nop
    addl $2, %r13d
    cmpl nlog, %r13d
    je   1f
    orl  $0x100, %r12d
1:  movl $0x808, %ecx
    xorl %eax, %eax
    wrmsr
    nop
    movl vlog(, %r13, 4), %eax
    movl %eax, tmp
    CHECK tmp, 0x45, 0x100
    incl %r13d
    cmpl nlog, %r13d
    je   1f
    orl  $0x100, %r12d
1:  movl $(3 << 18 | 0x40), %eax            /* all but self */
    movl $0x830, %ecx
    wrmsr
    nop
    cmpl nlog, %r13d
    je   1f
    orl  $0x100, %r12d
1:

    /* 0x200 */
    movl $(IOAPIC + 0x93), PD3 + 502 * 8    /* P RW PCD PS: 2 MB at IOAPIC */
    movq %cr3, %rax
    movq %rax, %cr3
    movl $IOAPIC, %r14d
    IOR  0x01
    movl %eax, tmp
    CHECK tmp, 0x00170011, 0x200
    IOR  0x1C                               /* RTE6 low */
    movl %eax, tmp
    CHECK tmp, 0x10000, 0x200
    movl nlog, %r13d
    IOW  0x1D, 0                            /* RTE6: physical ID 0 */
    IOW  0x1C, 0x62                         /* edge, fixed, unmasked */
    IRQLINE 6, 2
    nop
    leal 1(%r13), %eax
    movl %eax, tmp
    movl nlog, %eax
    cmpl tmp, %eax
    je   1f
    orl  $0x200, %r12d
1:  movl vlog(, %r13, 4), %eax
    movl %eax, tmp
    CHECK tmp, 0x62, 0x200
    incl %r13d
    IOW  0x1C, 0x10062                      /* masked: the pulse is lost */
    IRQLINE 6, 2
    nop
    IOW  0x1C, 0x62
    nop
    cmpl nlog, %r13d
    je   1f
    orl  $0x200, %r12d
1:  IOW  0x1B, 0                            /* RTE5: physical ID 0 */
    IOW  0x1A, 0x18063                      /* level, masked */
    IRQLINE 5, 1
    nop
    cmpl nlog, %r13d
    je   1f
    orl  $0x200, %r12d
1:  IOW  0x1A, 0x8063                       /* unmask: twice, see h_63 */
    nop
    leal 2(%r13), %eax
    movl %eax, tmp
    movl nlog, %eax
    cmpl tmp, %eax
    je   1f
    orl  $0x200, %r12d
1:  movl vlog(, %r13, 4), %eax
    movl vlog + 4(, %r13, 4), %ecx
    andl %ecx, %eax                         /* 0x63 both times */
    movl %eax, tmp
    CHECK tmp, 0x63, 0x200
    IOR  0x1A
    movl %eax, tmp
    CHECK tmp, 0x8063, 0x200                /* remote IRR clear */

    /* 0x400 (x2APIC mode since 0x100) */
    movl nlog, %r13d
    movl $5, %eax
    movq %rax, %cr8
    movl $0x45, %eax
    movl $0x83F, %ecx                       /* SELF_IPI */
    xorl %edx, %edx
    wrmsr
    nop
    cmpl nlog, %r13d
    je   1f
    orl  $0x400, %r12d
1:  movq %cr8, %rax
    movl %eax, tmp
    CHECK tmp, 5, 0x400
    movl $0x808, %ecx
    rdmsr
    movl %eax, tmp
    CHECK tmp, 0x50, 0x400
    xorl %eax, %eax
    movq %rax, %cr8
#ifndef vmmcall                             /* VMX builds define it (VMCALL) */
    movl $0x808, %ecx                       /* SVM: an exit to see V_TPR */
    rdmsr
#endif
    nop
    incl %r13d
    cmpl nlog, %r13d
    je   1f
    orl  $0x400, %r12d
1:  movl vlog - 4(, %r13, 4), %eax
    movl %eax, tmp
    CHECK tmp, 0x45, 0x400

    movl %r12d, %edi
    shll $8, %edi
    movl $HC_GUEST_DONE, %eax
    vmmcall
1:  hlt
    jmp  1b

    HANDLER 0x40
    HANDLER 0x41
    HANDLER 0x42
    HANDLER 0x45
    HANDLER 0x61
    HANDLER 0x50
    HANDLER 0x51
    HANDLER 0x52
    HANDLER 0x62
/* Level line 5: the first delivery leaves it high (so its EOI delivers it
 * again), the second lowers it before the EOI. */
h_0x63:
    pushq %rax
    cmpl $0, n63
    je   1f
    pushq %rdi
    pushq %rsi
    pushq %rdx
    IRQLINE 5, 0
    popq %rdx
    popq %rsi
    popq %rdi
1:  incl n63
    movl $0x63, %eax
    jmp  h_common
h_common:
    pushq %rcx
    pushq %rdx
    movl nlog, %ecx
    andl $31, %ecx
    movl %eax, vlog(, %rcx, 4)
    movl 0xA0(%rbx), %edx                   /* PPR */
    movl %edx, plog(, %rcx, 4)
    movl marker, %edx
    movl %edx, mlog(, %rcx, 4)
    incl nlog
    movl $0, 0xB0(%rbx)                     /* EOI */
    popq %rdx
    popq %rcx
    popq %rax
    iretq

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

    .data
    .align 8
nlog:   .long 0
marker: .long 0
tmp:    .long 0
n63:    .long 0
vlog:   .fill 32, 4, 0
plog:   .fill 32, 4, 0
mlog:   .fill 32, 4, 0
idt_desc:
    .word 256 * 16 - 1
    .quad IDT
