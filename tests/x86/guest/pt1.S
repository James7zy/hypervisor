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
 *   0x400 (HV-057) edu DMA, driven by VM1 with guest-physical addresses,
 *        copies 8 bytes of its RAM into edu's buffer and back to another
 *        word of its RAM (both through its AMD-Vi domain)
 *   0x800 a DMA write to GPA 0x40216010 -- VM1's own backing HPA for that
 *        word, outside its 2 MB window -- is blocked: untranslated it
 *        would overwrite the sentinel in the very word the guest checks
 *        (QEMU runs edu with dma_mask=0xffffffff: its default 28 bits
 *        would cut the address)
 *   0x200 (HV-019/AMD) edu's INTx, raised through BAR0 twice, arrives
 *        twice on vIOAPIC pin 16 (level, low, vector 0x50) -- the second
 *        only because the guest's EOI unmasked the host pin -- and not
 *        a third time: the handler acks edu before its EOI
 *   0x4000 (HV-028/Intel-IR, VT-d builds only) an MSI forged by edu's DMA
 *        -- a 4-byte write to the interrupt address range, remappable
 *        format (QEMU 9.2 delivers a compatibility-format MSI whatever
 *        GCMD.CFI says; hardware blocks it, CFI = 0), handle 0x80, which
 *        has no IRTE -- never arrives; the hypervisor reports the fault.
 *        Forged because the guest's writes to edu's MSI capability stop
 *        at the hypervisor (HV-061, ADR-0044). QEMU gives a DMA write no
 *        requester id (the fault shows dev 0xffff) and then skips the
 *        IRTE's source check, so a forged handle 20 would be delivered:
 *        the hypervisor's boot self-test sends that one from edu itself
 *        (pt_dma_test.h)
 *   0x8000 (HV-061) edu's MSI, programmed by VM1 to vector 0x51 at
 *        APIC ID 0 and enabled, arrives once on 0x51 (the hypervisor
 *        remaps it through edu's AMD-Vi interrupt table, or VT-d's IRTE
 *        24 + k checked against edu's BDF); moved to 0x52 while enabled
 *        -- only the remapping entry changes, not the device -- it arrives
 *        once on 0x52; no INTx meanwhile. Off again afterwards
 * the liveness check after mapping 3-4 GB uncached and reading edu's
 * identification register (0x010000ed) through BAR0 too. The BAR is in VM1's NPT, so neither is an
 * exit: the hypervisor has no edu model, and an unmapped GPA would park the
 * vCPU ("SVM NPF").
 * HSM-009: pt0 (the Service VM) destroys, creates and starts VM1 again with
 * the edu at 0:6.0 assigned at run time, so this runs twice (the RAM is
 * kept: `run` counts). When 0:6.0 answers as an edu (seen), it is driven
 * like 0:4.0, without interrupts:
 *   0x1000 its identification register through its BAR0 reads 0x010000ed,
 *          and an 8-byte DMA round trip within VM1's RAM works
 *   0x2000 its DMA to VM1's own backing HPA is blocked
 * HC_GUEST_DONE(run << 56 | seen << 48 | fail << 32 | identification), so
 * success reads x1=0x1000000010000ed, then 0x2010000010000ed. Last, a read
 * just past the highest BAR, which must park the vCPU: only the BARs are
 * mapped.
 */
#define BASE  0x1000000
#define PDPT  (BASE + 0x11000)
#define IDT   (BASE + 0x13000)
#define PD3   (BASE + 0x15000)
#define APIC  0xFEE00000
#define IOAPIC 0xFEC00000
#define HC_GUEST_DONE 1
#define EDU   0x80002000                /* enable | 0:4.0 */
#define EDU2  0x80003000                /* enable | 0:6.0, HSM-009 */
#define WORDS (BASE + 0x16000)          /* DMA source, copy, blocked target */
#define HPA_OF(gpa) ((gpa) - BASE + 0x40200000)   /* board.h BOARD_SVM2_RAM_PA */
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

/* Wait (TSC-bounded, ~1 s on TCG) until `n` interrupts have arrived. */
.macro WAITN n, var=nint
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    movq %rdx, %rsi
    addq $2000000000, %rsi
1:  cmpl $\n, \var
    jae  2f
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    cmpq %rsi, %rdx
    jb   1b
2:
.endm

/* One `len`-byte edu DMA (RBX = BAR0): source, destination, command (bit
 * 1: edu -> memory); fail with `bit` if it does not finish in ~1 s. */
.macro DMA src, dst, cmd, bit=0x400, len=8
    movq $\src, 0x80(%rbx)
    movl $\dst, %eax                    /* zero-extended: 0xFEE... too */
    movq %rax, 0x88(%rbx)
    movq $\len, 0x90(%rbx)
    movq $(1 | \cmd), 0x98(%rbx)
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    movq %rdx, %rsi
    addq $2000000000, %rsi
1:  testq $1, 0x98(%rbx)
    jz   2f
    rdtsc
    shlq $32, %rdx
    orq  %rax, %rdx
    cmpq %rsi, %rdx
    jb   1b
    orl  $\bit, %r12d
2:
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
    movl $0, nint                       /* a second run keeps the RAM */
    movl $0, nmsi1
    movl $0, nmsi2
    incl run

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
    movl %eax, %r9d
    andl $0xFFFFFFF0, %r9d
    addl $0x100000, %r9d                /* just past it */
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

    /* INTx: INTx Disable off again (Memory, Bus Master kept); pin 16 of
     * the vIOAPIC level, low, vector 0x50 to APIC ID 0. */
    movl $0x0006, %ecx
    CFGWR EDU, 0x04

    /* DMA within VM1, then at its own backing address from outside. */
    movabsq $0x3174702d616d6431, %rax   /* "1dma-pt1" */
    movq %rax, WORDS
    movq $0, WORDS + 8
    movabsq $0x5A5A5A5A5A5A5A5A, %rax    /* the blocked target's sentinel */
    movq %rax, WORDS + 16
    DMA WORDS, 0x40000, 0
    DMA 0x40000, (WORDS + 8), 2
    movq WORDS + 8, %rax
    cmpq WORDS, %rax
    je   1f
    orl  $0x400, %r12d
1:  DMA 0x40000, HPA_OF(WORDS + 16), 2
    movabsq $0x5A5A5A5A5A5A5A5A, %rax
    cmpq %rax, WORDS + 16
    je   1f
    orl  $0x800, %r12d
1:
    /* HSM-009: 0:6.0, if it is ours this run. */
    xorl %ebp, %ebp
    CFGRD EDU2, 0x00
    cmpl $0x11E81234, %eax
    jne  3f
    movl $1, %ebp
    pushq %rbx
    CFGRD EDU2, 0x10
    andl $0xFFFFFFF0, %eax
    movl %eax, %ebx
    leal 0x100000(%rax), %eax
    cmpl %eax, %r9d
    jae  1f
    movl %eax, %r9d                     /* the highest BAR's end */
1:  movl $0x0406, %ecx                  /* Memory, Bus Master; INTx disabled */
    CFGWR EDU2, 0x04
    movl (%rbx), %eax
    WANT 0x010000ED, 0x1000
    movabsq $0x3274702d616d6432, %rax   /* "2dma-pt2" */
    movq %rax, WORDS + 0x20
    movq $0, WORDS + 0x28
    movabsq $0x5A5A5A5A5A5A5A5A, %rax
    movq %rax, WORDS + 0x30
    DMA (WORDS + 0x20), 0x40000, 0, 0x1000
    DMA 0x40000, (WORDS + 0x28), 2, 0x1000
    movq WORDS + 0x28, %rax
    cmpq WORDS + 0x20, %rax
    je   1f
    orl  $0x1000, %r12d
1:  DMA 0x40000, HPA_OF(WORDS + 0x30), 2, 0x2000
    movabsq $0x5A5A5A5A5A5A5A5A, %rax
    cmpq %rax, WORDS + 0x30
    je   1f
    orl  $0x2000, %r12d
1:  popq %rbx
3:
    movq $h_int, %rax
    movl $0x50, %ecx
    call gate
    lidt idt_desc
    movl $APIC, %r14d
    movl $0x1FF, 0xF0(%r14)             /* SVR: software-enabled */
    movl $IOAPIC, %r15d
    movl $0x31, (%r15)
    movl $0, 0x10(%r15)
    movl $0x30, (%r15)
    movl $0xA050, 0x10(%r15)
    sti
    movl $1, 0x60(%rbx)                 /* edu: raise */
    WAITN 1
    movl $1, 0x60(%rbx)
    WAITN 2
    WAITN 3                             /* a third must not come */
    cli
    cmpl $2, nint
    je   1f
    orl  $0x200, %r12d
1:
#ifdef VTD
    movq $0, WORDS + 0x40               /* data 0: no subhandle */
    DMA (WORDS + 0x40), 0x40010, 0, 0x4000
    sti
    DMA 0x40010, (0xFEE00010 | (0x80 << 5)), 2, 0x4000, 4   /* remappable, handle 0x80 */
    WAITN 3                             /* must not come; the fault poll runs */
    cli
    cmpl $2, nint
    je   1f
    orl  $0x4000, %r12d
1:
#endif
    movq $h_msi1, %rax
    movl $0x51, %ecx
    call gate
    movq $h_msi2, %rax
    movl $0x52, %ecx
    call gate
    movl $0xFEE00000, %ecx              /* APIC ID 0, physical */
    CFGWR EDU, 0x44
    xorl %ecx, %ecx
    CFGWR EDU, 0x48
    movl $0x51, %ecx                    /* fixed, vector 0x51 */
    CFGWR EDU, 0x4C
    CFGRD EDU, 0x40
    movl %eax, %ecx
    orl  $0x10000, %ecx                 /* MSI Enable */
    CFGWR EDU, 0x40
    sti
    movl $1, 0x60(%rbx)                 /* edu: raise */
    WAITN 1, nmsi1
    movl $0x52, %ecx                    /* rebound while enabled */
    CFGWR EDU, 0x4C
    movl $1, 0x60(%rbx)
    WAITN 1, nmsi2
    WAITN 2, nmsi2                      /* a second must not come */
    cli
    CFGRD EDU, 0x40
    movl %eax, %ecx
    andl $0xFFFEFFFF, %ecx              /* MSI off */
    CFGWR EDU, 0x40
    cmpl $1, nmsi1
    jne  1f
    cmpl $1, nmsi2
    jne  1f
    cmpl $2, nint
    je   2f
1:  orl  $0x8000, %r12d
2:

    movq %r12, %rdi
    shlq $32, %rdi
    orq  %r13, %rdi
    movq %rbp, %rax
    shlq $48, %rax
    orq  %rax, %rdi
    movq run, %rax
    shlq $56, %rax
    orq  %rax, %rdi
    movl $HC_GUEST_DONE, %eax
    vmmcall
    movl (%r9), %eax                    /* past the BARs: parked */
1:  hlt
    jmp  1b

/* edu's INTx: ack it (the line drops), count, EOI. RBX = BAR0, R14 = APIC. */
h_int:
    pushq %rax
    movl 0x24(%rbx), %eax
    movl %eax, 0x64(%rbx)
    incl nint
    movl $0, 0xB0(%r14)
    popq %rax
    iretq

/* edu's MSI on 0x51, then 0x52: ack it (no level to drop), count, EOI. */
h_msi1:
    pushq %rax
    movl 0x24(%rbx), %eax
    movl %eax, 0x64(%rbx)
    incl nmsi1
    movl $0, 0xB0(%r14)
    popq %rax
    iretq

h_msi2:
    pushq %rax
    movl 0x24(%rbx), %eax
    movl %eax, 0x64(%rbx)
    incl nmsi2
    movl $0, 0xB0(%r14)
    popq %rax
    iretq

/* IDT gate `ecx` -> handler `rax` (64-bit interrupt gate, selector 0x08). */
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
nint:
    .long 0
nmsi1:
    .long 0
nmsi2:
    .long 0
    .align 8
run:
    .quad 0
    .align 8
idt_desc:
    .word 256 * 16 - 1
    .quad IDT
