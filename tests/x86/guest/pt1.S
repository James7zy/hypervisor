/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "pt1" (HV-027/AMD), VM1 of the svm_x86_pt profile, which
 * gets QEMU's edu device at 0:4.0. Through configuration mechanism one it
 * checks what HV-027 promises, R12 collecting failure bits:
 *   0x01 0:4.0 reads edu's vendor / device (1234:11e8)
 *   0x02 0:0.0, not VM1's, reads all ones
 *   0x04 BAR0 written all ones reads its 1 MB size mask, then its base again
 *   0x08 BAR0 written elsewhere still reads its base: it cannot move
 *   0x10 a command write changes Memory Space, Bus Master and INTx Disable
 *        only (I/O Space and SERR# stay as they were)
 *   0x20 the expansion ROM BAR reads 0
 *   0x40 edu's liveness register, through BAR0, returns the inverse of
 *        what was written
 *   0x80 a word at 0xCFE and a byte at 0xCFD read their lanes of the ID
 *   0x100 with the latch's enable bit clear, 0:4.0 reads all ones
 * the liveness check after mapping 3-4 GB uncached and reading edu's
 * identification register (0x010000ed) through BAR0 too. The BAR is in VM1's NPT, so neither is an
 * exit: the hypervisor has no edu model, and an unmapped GPA would park the
 * vCPU ("SVM NPF"). HC_GUEST_DONE(fail << 32 | identification), so
 * success reads x1=0x10000ed. Last, a read just past the 1 MB BAR, which
 * must park the vCPU: only the BAR is mapped.
 */
#define BASE  0x1000000
#define PDPT  (BASE + 0x11000)
#define PD3   (BASE + 0x15000)
#define HC_GUEST_DONE 1
#define EDU   0x80002000                /* enable | 0:4.0 */
#define HB    0x80000000                /* 0:0.0 */

/* %eax = configuration dword `off` of `dev`. */
.macro CFGRD dev, off
    movl $(\dev | \off), %eax
    movw $0xCF8, %dx
    outl %eax, %dx
    movw $0xCFC, %dx
    inl  %dx, %eax
.endm

/* Configuration dword `off` of `dev` = %ecx. */
.macro CFGWR dev, off
    movl $(\dev | \off), %eax
    movw $0xCF8, %dx
    outl %eax, %dx
    movw $0xCFC, %dx
    movl %ecx, %eax
    outl %eax, %dx
.endm

/* Fail with `bit` unless %eax == `want`. */
.macro WANT want, bit
    cmpl $\want, %eax
    je   1f
    orl  $\bit, %r12d
1:
.endm

    .text
    .code64
    .global main
main:
    xorl %r12d, %r12d

    CFGRD EDU, 0x00
    WANT 0x11E81234, 0x01
    CFGRD HB, 0x00
    WANT 0xFFFFFFFF, 0x02
    movl $EDU, %eax
    movw $0xCF8, %dx
    outl %eax, %dx
    xorl %eax, %eax
    movw $0xCFE, %dx
    inw  %dx, %ax
    WANT 0x11E8, 0x80
    xorl %eax, %eax
    movw $0xCFD, %dx
    inb  %dx, %al
    WANT 0x12, 0x80
    CFGRD (EDU & 0x7FFFFFFF), 0x00
    WANT 0xFFFFFFFF, 0x100

    CFGRD EDU, 0x10
    movl %eax, %ebx                     /* BAR0 */
    movl $0xFFFFFFFF, %ecx
    CFGWR EDU, 0x10
    CFGRD EDU, 0x10
    WANT 0xFFF00000, 0x04
    movl %ebx, %ecx
    CFGWR EDU, 0x10
    CFGRD EDU, 0x10
    cmpl %ebx, %eax
    je   1f
    orl  $0x04, %r12d
1:  movl $0x10000000, %ecx
    CFGWR EDU, 0x10
    CFGRD EDU, 0x10
    cmpl %ebx, %eax
    je   1f
    orl  $0x08, %r12d
1:
    CFGRD EDU, 0x04
    movzwl %ax, %esi                    /* the command register before */
    movl %esi, %ecx
    xorl $0x0101, %ecx                  /* I/O Space and SERR# flipped */
    orl  $0xFFFF0406, %ecx              /* Memory, Bus Master, INTx Disable; status all ones */
    CFGWR EDU, 0x04
    CFGRD EDU, 0x04
    movzwl %ax, %eax
    orl  $0x0406, %esi                  /* what it must read now */
    cmpl %esi, %eax
    je   1f
    orl  $0x10, %r12d
1:
    CFGRD EDU, 0x30
    WANT 0, 0x20

    /* 3-4 GB: 2 MB pages, PCD | PWT (uncached). */
    movl $PD3, %edi
    movl $(0xC0000000 | 0x9B), %eax     /* P RW PWT PCD PS */
    movl $512, %ecx
1:  movl %eax, (%rdi)
    addl $0x200000, %eax
    addq $8, %rdi
    loop 1b
    movl $(PD3 + 3), PDPT + 24
    movq %cr3, %rax
    movq %rax, %cr3

    andl $0xFFFFFFF0, %ebx
    movl (%rbx), %r13d                  /* identification */
    movl $0x12345678, 4(%rbx)
    movl 4(%rbx), %eax
    WANT 0xEDCBA987, 0x40

    movq %r12, %rdi
    shlq $32, %rdi
    orq  %r13, %rdi
    movl $HC_GUEST_DONE, %eax
    vmmcall
    movl 0x100000(%rbx), %eax           /* past the BAR: parked */
1:  hlt
    jmp  1b
