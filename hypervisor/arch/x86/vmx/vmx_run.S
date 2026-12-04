/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * int vmx_run(struct arch_regs *regs, u32 launched) (HV-058; ACRN
 * guest/vmx_asm.S without its IBRS / RSB handling): one guest entry on
 * the current VMCS. The 16 GPRs come from and go back to `regs` (rax,
 * rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8..r15; the RSP slot is unused, RSP
 * is the VMCS's). VMLAUNCH when `launched` is 0, else VMRESUME.
 * Returns 0 after a VM exit, 1 when the instruction failed (VMfail: the
 * error is in VMCS_INSTR_ERROR, nothing ran).
 *
 * The exit lands at vmx_exit (VMCS_HOST_RIP) with RSP = VMCS_HOST_RSP,
 * written here before each entry, so the stack below is the one it left:
 * 0(%rsp) regs, then the callee-saved registers.
 */
    .text
    .global vmx_run, vmx_exit
vmx_run:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    push %rdi                           /* 0(%rsp): regs */
    movl $0x6C14, %eax                  /* VMCS_HOST_RSP */
    vmwrite %rsp, %rax
    testl %esi, %esi                    /* ZF: not launched; MOVs keep it */
    movq %rdi, %rax
    movq 8(%rax), %rcx
    movq 16(%rax), %rdx
    movq 24(%rax), %rbx
    movq 40(%rax), %rbp
    movq 48(%rax), %rsi
    movq 56(%rax), %rdi
    movq 64(%rax), %r8
    movq 72(%rax), %r9
    movq 80(%rax), %r10
    movq 88(%rax), %r11
    movq 96(%rax), %r12
    movq 104(%rax), %r13
    movq 112(%rax), %r14
    movq 120(%rax), %r15
    movq (%rax), %rax
    jz   1f
    vmresume
    jmp  2f
1:  vmlaunch
2:  addq $8, %rsp                       /* VMfail: regs is untouched */
    movl $1, %eax
    jmp  3f

vmx_exit:
    xchgq %rdi, (%rsp)                  /* RDI = regs; guest RDI on the stack */
    movq %rax, (%rdi)
    movq %rcx, 8(%rdi)
    movq %rdx, 16(%rdi)
    movq %rbx, 24(%rdi)
    movq %rbp, 40(%rdi)
    movq %rsi, 48(%rdi)
    movq %r8, 64(%rdi)
    movq %r9, 72(%rdi)
    movq %r10, 80(%rdi)
    movq %r11, 88(%rdi)
    movq %r12, 96(%rdi)
    movq %r13, 104(%rdi)
    movq %r14, 112(%rdi)
    movq %r15, 120(%rdi)
    popq 56(%rdi)
    xorl %eax, %eax
3:  pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret

    .section .note.GNU-stack, "", @progbits
