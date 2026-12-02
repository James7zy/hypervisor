/* SPDX-License-Identifier: BSD-2-Clause */
/*-
 * Copyright (c) 2012 NetApp, Inc.
 * Copyright (c) 2017-2022 Intel Corporation.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY NETAPP, INC ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL NETAPP, INC OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * $FreeBSD$
 */
#ifndef X86_INSTR_EMUL_H
#define X86_INSTR_EMUL_H

/*
 * x86 instruction decode and emulation for MMIO exits (HV-053), ported from
 * ACRN's instr_emul (itself FreeBSD bhyve's); struct x86_insn keeps the
 * decode fields of ACRN's include/arch/x86/asm/guest/instr_emul.h at
 * 14d244b99, see NOTICE. Pure C over a register file,
 * so the host test compiles the same file: the caller fetches the bytes,
 * dispatches the access and writes the registers back.
 */
#include <types.h>

enum x86_cpu_mode { X86_MODE_REAL, X86_MODE_PROT, X86_MODE_COMPAT, X86_MODE_64 };

#define X86_INSN_MAX 15U

/* One decoded instruction (the decode fields of ACRN's instr_emul_vie). */
struct x86_insn {
    u8  len;                    /* bytes consumed */
    u8  opcode;                 /* the (second, for 0F xx) opcode byte */
    u8  op_type;
    u16 op_flags;
    u8  opsize, addrsize;
    u8  rex_present, rex_w, rex_r, rex_x, rex_b;
    u8  rep;                    /* F3 or F2 */
    u8  opsize_override, addrsize_override;
    u8  mod, reg, rm;           /* ModRM, REX bits merged */
    u8  ss, index, base;        /* SIB, REX bits merged */
    u8  disp_bytes, imm_bytes;
    s64 displacement;
    s64 immediate;
};

/* Decode bytes[0..n): the memory operand's size (1, 2, 4 or 8), or -1 if
 * the bytes are not one instruction this emulator handles. cs_d is the
 * code segment's D bit (default 32-bit operands outside 64-bit mode). */
int  x86_insn_decode(struct x86_insn *insn, const u8 *bytes, u32 n,
                     enum x86_cpu_mode mode, bool cs_d);
/* The instruction stores to memory (else it loads). */
bool x86_insn_writes(const struct x86_insn *insn);
/* Run a decoded instruction on gpr[] (hardware numbering: rax rcx rdx rbx
 * rsp rbp rsi rdi r8..r15). A store sets *val, the value to write, before
 * the access; a load takes *val, the value read, after it. *repeat is set
 * when a REP string instruction must run again (RIP stays). 0, or -1. */
int  x86_insn_emulate(const struct x86_insn *insn, u64 gpr[16], u64 rflags,
                      u64 *val, bool *repeat);

#endif /* X86_INSTR_EMUL_H */
