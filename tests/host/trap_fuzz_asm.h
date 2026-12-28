/* SPDX-License-Identifier: BSD-3-Clause */
/* Force-included before every source of trap_fuzz_test, as
 * stage2_race_asm.h: the arm64 instructions of the exit path's inline asm
 * become assembler macros, each one call of tfhw() in the test, which keeps
 * the system registers by name. An instruction with no macro here does not
 * assemble. Needs -std=gnu11 and -fno-toplevel-reorder. */
#ifndef TRAP_FUZZ_ASM_H
#define TRAP_FUZZ_ASM_H

__asm__(
".macro tfhw txt:req, val=$0, out=0\n"
".pushsection .rodata.tfhw,\"a\"\n771: .asciz \"\\txt\"\n.popsection\n"
"lea -128(%rsp),%rsp\n"                 /* the red zone */
"pushq \\val\n"
"push %rax\nlea 771b(%rip),%rax\nxchg %rax,(%rsp)\n"
"call tfhw_entry\n"                     /* keeps every register */
"lea 8(%rsp),%rsp\n"
".if \\out\npopq \\val\n.else\nlea 8(%rsp),%rsp\n.endif\n"
"lea 128(%rsp),%rsp\n"
".endm\n"
".macro mrs d:req, s:req\ntfhw \"r\\s\", \\d, 1\n.endm\n"
".macro msr s:req, v:req\ntfhw \"w\\s\", \\v\n.endm\n"
".macro at o:req, v:req\ntfhw \"@\\o\", \\v\n.endm\n"
".macro dsb o:req\n.endm\n"
".macro isb\n.endm\n");

#endif /* TRAP_FUZZ_ASM_H */
