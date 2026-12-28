/* SPDX-License-Identifier: BSD-3-Clause */
/* Force-included before the driver sources of iommu_order_test: the
 * product's own clflush becomes a call of the model, which keeps every
 * register (the sources are built with -mgeneral-regs-only). */
__asm__(
".macro clflush op:vararg\n"
"lea -128(%rsp),%rsp\n"                 /* the red zone */
"push %rdi\nlea \\op,%rdi\ncall order_clflush\npop %rdi\n"
"lea 128(%rsp),%rsp\n"
".endm\n");
