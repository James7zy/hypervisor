/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Exception and interrupt entry (XL-018/019): one stub per vector -- 0-31,
 * plus the LAPIC timer, kick and spurious vectors and one per I/O APIC pin
 * (0x30-0x47, HV-019/AMD) -- makes the frame
 * uniform -- error code (0 if the CPU pushed none), vector, then all GPRs --
 * and calls x86_exception(frame). The layout is struct x86_frame in cpu.c.
 * The CPU aligns RSP to 16 before its 40-byte push; 40 + 8 + 8 + 15 * 8 =
 * 176, a multiple of 16, so the call is ABI-aligned.
 */
.macro VEC n, has_err
x86_vec_\n:
    .if \has_err == 0
    pushq $0
    .endif
    pushq $\n
    jmp  x86_exc_common
.endm

    .text
    VEC 0, 0
    VEC 1, 0
    VEC 2, 0
    VEC 3, 0
    VEC 4, 0
    VEC 5, 0
    VEC 6, 0
    VEC 7, 0
    VEC 8, 1
    VEC 9, 0
    VEC 10, 1
    VEC 11, 1
    VEC 12, 1
    VEC 13, 1
    VEC 14, 1
    VEC 15, 0
    VEC 16, 0
    VEC 17, 1
    VEC 18, 0
    VEC 19, 0
    VEC 20, 0
    VEC 21, 1
    VEC 22, 0
    VEC 23, 0
    VEC 24, 0
    VEC 25, 0
    VEC 26, 0
    VEC 27, 0
    VEC 28, 0
    VEC 29, 1
    VEC 30, 1
    VEC 31, 0
    VEC 0x20, 0                         /* LAPIC timer (XL-019) */
    VEC 0xF0, 0                         /* kick IPI */
    VEC 0xFF, 0                         /* LAPIC spurious */
    .irp n, 0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47
    VEC \n, 0                           /* I/O APIC pins */
    .endr

x86_exc_common:
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, %rdi
    cld
    call x86_exception
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp                      /* vector, error code */
    iretq

    .section .rodata
    .align 8
    .global x86_vectors
x86_vectors:
    .irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    .quad x86_vec_\n
    .endr
    .global x86_irq_vectors
x86_irq_vectors:
    .quad x86_vec_0x20, x86_vec_0xF0, x86_vec_0xFF
    .global x86_gsi_vectors
x86_gsi_vectors:
    .irp n, 0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x3A,0x3B,0x3C,0x3D,0x3E,0x3F,0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47
    .quad x86_vec_\n
    .endr

    .section .note.GNU-stack, "", @progbits
