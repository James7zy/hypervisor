/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * svm_run(vmcb_pa, regs, host_save_pa) (HV-052): one guest entry. VMRUN
 * swaps only RAX/RSP/RIP and the VMCB save area; the other 14 GPRs come
 * from and go back to `regs` (struct arch_regs: rax, rcx, rdx, rbx, rsp,
 * rbp, rsi, rdi, r8..r15), and FS/GS/TR/LDTR/KernelGsBase/STAR/SYSENTER
 * move only with VMLOAD/VMSAVE. After the exit, VMLOAD of the host save
 * page puts this pCPU's GS base (its per-CPU slot) back.
 *
 * STI under GIF = 0 takes no interrupt, but VMRUN records host IF = 1:
 * with V_INTR_MASKING the host's IF gates physical interrupts while the
 * guest runs, so one arriving there causes an INTR exit. It stays pending
 * after CLI; STGI until vcpu_arch_run opens IF for it.
 */
    .text
    .global svm_run
svm_run:
    push %rbx
    push %rbp
    push %r12
    push %r13
    push %r14
    push %r15
    push %rdx                           /* 8(%rsp): host save page */
    push %rsi                           /* 0(%rsp): regs */
    movq %rdi, %rax
    movq 8(%rsi), %rcx
    movq 16(%rsi), %rdx
    movq 24(%rsi), %rbx
    movq 40(%rsi), %rbp
    movq 56(%rsi), %rdi
    movq 64(%rsi), %r8
    movq 72(%rsi), %r9
    movq 80(%rsi), %r10
    movq 88(%rsi), %r11
    movq 96(%rsi), %r12
    movq 104(%rsi), %r13
    movq 112(%rsi), %r14
    movq 120(%rsi), %r15
    movq 48(%rsi), %rsi
    clgi
    sti
    vmload %rax
    vmrun %rax
    vmsave %rax                         /* RAX is the host's again: the VMCB */
    movq (%rsp), %rax
    movq %rcx, 8(%rax)
    movq %rdx, 16(%rax)
    movq %rbx, 24(%rax)
    movq %rbp, 40(%rax)
    movq %rsi, 48(%rax)
    movq %rdi, 56(%rax)
    movq %r8, 64(%rax)
    movq %r9, 72(%rax)
    movq %r10, 80(%rax)
    movq %r11, 88(%rax)
    movq %r12, 96(%rax)
    movq %r13, 104(%rax)
    movq %r14, 112(%rax)
    movq %r15, 120(%rax)
    movq 8(%rsp), %rax
    vmload %rax
    cli
    stgi
    add $16, %rsp
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbp
    pop %rbx
    ret

    .section .note.GNU-stack, "", @progbits
