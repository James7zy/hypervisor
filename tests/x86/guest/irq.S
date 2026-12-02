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
 * then HC_GUEST_DONE(fail << 8).
 */
#define BASE    0x1000000
#define PDPT    (BASE + 0x11000)
#define IDT     (BASE + 0x13000)
#define PD3     (BASE + 0x15000)
#define APIC    0xFEE00000
#define SELF    0x40000                     /* ICR: fixed, self shorthand */
#define HC_GUEST_DONE 1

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
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    movq %rdx, %rsi
    addq $400000000, %rsi
1:  rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    cmpq %rsi, %rdx
    jb   1b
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
h_common:
    pushq %rcx
    pushq %rdx
    movl nlog, %ecx
    andl $7, %ecx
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
vlog:   .fill 8, 4, 0
plog:   .fill 8, 4, 0
mlog:   .fill 8, 4, 0
idt_desc:
    .word 256 * 16 - 1
    .quad IDT
