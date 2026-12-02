/* SPDX-License-Identifier: BSD-3-Clause */
/* x86 test guest "irq1" (HV-042/AMD B1), VM1: stops its vCPU at once with
 * a load from unmapped GPA 0x3FE00000 (parked by the NPF), so VM0's "irq"
 * ends up alone on pCPU0 and its HLT cannot fall back to a yield. A HLT
 * here would not do: it too yields while VM0 is queued. */
    .text
    .code64
    .global main
main:
    movl 0x3FE00000, %eax
1:  jmp  1b
