/* SPDX-License-Identifier: BSD-2-Clause */
/*-
 * Copyright (c) 2012 Sandvine, Inc.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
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
/*
 * Ported from ACRN hypervisor/arch/x86/guest/instr_emul.c at 14d244b99
 * (HV-053; see NOTICE). Modified: the decoder reads a byte buffer the
 * caller fetched, registers are a gpr[16] array, the GVA checks are gone
 * (the NPF comes after the hardware's own; MOVS's RAM side is the
 * caller's), C6 / C7 take only /0, REP only on STOS and MOVS, and 16-bit
 * ModRM addressing is refused. Decode and emulate bodies follow ACRN, with
 * these differences (HV-024/x86): the status flags are the SDM's formulas,
 * not a SUB run on the host (getcc); Group 1 and Group 8 are checked at
 * decode; 80, 84, 86 are byte operations (ACRN reads 80 / 84's register
 * at the full width) and 08 / 86 / 87 are emulated (ACRN: no emulate body
 * for 08, XCHG only for split-lock); SUB, CMP, AND, OR and TEST share one
 * body (emulate_alu) and STOS and MOVS another (emulate_string). LOCK is
 * accepted and ignored: an emulated read-modify-write is not atomic
 * against another vCPU's access to the same register.
 * ponytail: ADD / ADC / SBB / SUB / XOR in Group 1, the byte and reversed
 * forms ACRN's table lacks (0A, 0B, 20-22, 28-2A, 38, 3A), BT r and BTS /
 * BTR / BTC are not decoded (the vCPU is parked); add them here when a
 * guest's "instruction not emulated" line names one.
 */
#include "instr_emul.h"

/* gpr[] index: the hardware register numbers ModRM / SIB use. */
#define REG_RAX 0U
#define REG_RCX 1U
#define REG_RSI 6U
#define REG_RDI 7U

/* RFLAGS */
#define PSL_C   0x00000001U     /* carry */
#define PSL_PF  0x00000004U     /* parity */
#define PSL_AF  0x00000010U     /* BCD carry */
#define PSL_Z   0x00000040U     /* zero */
#define PSL_N   0x00000080U     /* sign */
#define PSL_D   0x00000400U     /* string instruction direction bit */
#define PSL_V   0x00000800U     /* overflow */
#define RFLAGS_STATUS_BITS (PSL_C | PSL_PF | PSL_AF | PSL_Z | PSL_N | PSL_V)

/* struct x86_insn.op_type */
#define VIE_OP_TYPE_NONE     0U
#define VIE_OP_TYPE_MOV      1U
#define VIE_OP_TYPE_MOVSX    2U
#define VIE_OP_TYPE_MOVZX    3U
#define VIE_OP_TYPE_AND      4U
#define VIE_OP_TYPE_OR       5U
#define VIE_OP_TYPE_SUB      6U
#define VIE_OP_TYPE_TWO_BYTE 7U
#define VIE_OP_TYPE_CMP      9U
#define VIE_OP_TYPE_MOVS     11U
#define VIE_OP_TYPE_GROUP1   12U    /* decode turns it into OR, AND or CMP */
#define VIE_OP_TYPE_STOS     13U
#define VIE_OP_TYPE_BITTEST  14U
#define VIE_OP_TYPE_TEST     15U
#define VIE_OP_TYPE_XCHG     16U

/* struct x86_insn.op_flags */
#define VIE_OP_F_IMM         (1U << 0U)  /* 16/32-bit immediate operand */
#define VIE_OP_F_IMM8        (1U << 1U)  /* 8-bit immediate operand */
#define VIE_OP_F_MOFFSET     (1U << 2U)  /* 16/32/64-bit immediate moffset */
#define VIE_OP_F_NO_MODRM    (1U << 3U)
#define VIE_OP_F_BYTE_OP     (1U << 5U)  /* 8-bit operands */
#define VIE_OP_F_WORD_OP     (1U << 6U)  /* 16-bit operands */

#define VIE_PREFIX_SIZE 4U

struct vie_op {
    u8  op_type;
    u16 op_flags;
};

static const struct vie_op two_byte_opcodes[256] = {
    [0xB6] = { .op_type = VIE_OP_TYPE_MOVZX, .op_flags = VIE_OP_F_BYTE_OP },
    [0xB7] = { .op_type = VIE_OP_TYPE_MOVZX, .op_flags = VIE_OP_F_WORD_OP },
    [0xBA] = { .op_type = VIE_OP_TYPE_BITTEST, .op_flags = VIE_OP_F_IMM8 },   /* Group 8 */
    [0xBE] = { .op_type = VIE_OP_TYPE_MOVSX, .op_flags = VIE_OP_F_BYTE_OP },
};

static const struct vie_op one_byte_opcodes[256] = {
    [0x08] = { .op_type = VIE_OP_TYPE_OR, .op_flags = VIE_OP_F_BYTE_OP },
    [0x09] = { .op_type = VIE_OP_TYPE_OR },
    [0x0F] = { .op_type = VIE_OP_TYPE_TWO_BYTE },
    [0x23] = { .op_type = VIE_OP_TYPE_AND },
    [0x2B] = { .op_type = VIE_OP_TYPE_SUB },
    [0x39] = { .op_type = VIE_OP_TYPE_CMP },
    [0x3B] = { .op_type = VIE_OP_TYPE_CMP },
    [0x80] = { .op_type = VIE_OP_TYPE_GROUP1, .op_flags = VIE_OP_F_IMM8 | VIE_OP_F_BYTE_OP },
    [0x81] = { .op_type = VIE_OP_TYPE_GROUP1, .op_flags = VIE_OP_F_IMM },
    [0x83] = { .op_type = VIE_OP_TYPE_GROUP1, .op_flags = VIE_OP_F_IMM8 },
    [0x84] = { .op_type = VIE_OP_TYPE_TEST, .op_flags = VIE_OP_F_BYTE_OP },
    [0x85] = { .op_type = VIE_OP_TYPE_TEST },
    [0x86] = { .op_type = VIE_OP_TYPE_XCHG, .op_flags = VIE_OP_F_BYTE_OP },
    [0x87] = { .op_type = VIE_OP_TYPE_XCHG },
    [0x88] = { .op_type = VIE_OP_TYPE_MOV, .op_flags = VIE_OP_F_BYTE_OP },
    [0x89] = { .op_type = VIE_OP_TYPE_MOV },
    [0x8A] = { .op_type = VIE_OP_TYPE_MOV, .op_flags = VIE_OP_F_BYTE_OP },
    [0x8B] = { .op_type = VIE_OP_TYPE_MOV },
    [0xA1] = { .op_type = VIE_OP_TYPE_MOV, .op_flags = VIE_OP_F_MOFFSET | VIE_OP_F_NO_MODRM },
    [0xA3] = { .op_type = VIE_OP_TYPE_MOV, .op_flags = VIE_OP_F_MOFFSET | VIE_OP_F_NO_MODRM },
    [0xA4] = { .op_type = VIE_OP_TYPE_MOVS, .op_flags = VIE_OP_F_NO_MODRM | VIE_OP_F_BYTE_OP },
    [0xA5] = { .op_type = VIE_OP_TYPE_MOVS, .op_flags = VIE_OP_F_NO_MODRM },
    [0xAA] = { .op_type = VIE_OP_TYPE_STOS, .op_flags = VIE_OP_F_NO_MODRM | VIE_OP_F_BYTE_OP },
    [0xAB] = { .op_type = VIE_OP_TYPE_STOS, .op_flags = VIE_OP_F_NO_MODRM },
    /* XXX Group 11 extended opcode - not just MOV */
    [0xC6] = { .op_type = VIE_OP_TYPE_MOV, .op_flags = VIE_OP_F_IMM8 | VIE_OP_F_BYTE_OP },
    [0xC7] = { .op_type = VIE_OP_TYPE_MOV, .op_flags = VIE_OP_F_IMM },
};

/* struct x86_insn.mod */
#define VIE_MOD_INDIRECT        0U
#define VIE_MOD_INDIRECT_DISP8  1U
#define VIE_MOD_INDIRECT_DISP32 2U
#define VIE_MOD_DIRECT          3U

/* struct x86_insn.rm */
#define VIE_RM_SIB    4U
#define VIE_RM_DISP32 5U

/* Group 1 (80 / 81 / 83) by ModRM:reg: the ones ACRN emulates. */
static const u8 group1_op[8] = {
    [1] = VIE_OP_TYPE_OR, [4] = VIE_OP_TYPE_AND, [7] = VIE_OP_TYPE_CMP,
};

static const u64 size2mask[9] = {
    [1] = (1UL << 8U) - 1UL,
    [2] = (1UL << 16U) - 1UL,
    [4] = (1UL << 32U) - 1UL,
    [8] = ~0UL,
};

/* The memory operand's byte size */
static u8 vie_opsize(const struct x86_insn *vie)
{
    if ((vie->op_flags & VIE_OP_F_BYTE_OP) != 0U)
        return 1U;
    if ((vie->op_flags & VIE_OP_F_WORD_OP) != 0U)
        return 2U;
    return vie->opsize;
}

/* ── decode ─────────────────────────────────────────────────────────── */

struct vie_buf {
    const u8 *b;
    u32       n;
};

static int vie_peek(const struct vie_buf *in, const struct x86_insn *vie, u8 *x)
{
    if (vie->len >= in->n || vie->len >= X86_INSN_MAX)
        return -1;
    *x = in->b[vie->len];
    return 0;
}

static void vie_advance(struct x86_insn *vie)
{
    vie->len++;
}

static bool segment_override(u8 x)
{
    return x == 0x2EU || x == 0x36U || x == 0x3EU || x == 0x26U ||
           x == 0x64U || x == 0x65U;
}

static void decode_op_and_addr_size(struct x86_insn *vie, enum x86_cpu_mode cpu_mode, bool cs_d)
{
    /* Section "Operand-Size And Address-Size Attributes", Intel SDM, Vol 1 */
    if (cpu_mode == X86_MODE_64) {
        /* Default address size is 64-bits and default operand size is 32-bits. */
        vie->addrsize = vie->addrsize_override != 0U ? 4U : 8U;
        if (vie->rex_w != 0U)
            vie->opsize = 8U;
        else if (vie->opsize_override != 0U)
            vie->opsize = 2U;
        else
            vie->opsize = 4U;
    } else if (cs_d) {
        /* Default address and operand sizes are 32-bits */
        vie->addrsize = vie->addrsize_override != 0U ? 2U : 4U;
        vie->opsize = vie->opsize_override != 0U ? 2U : 4U;
    } else {
        /* Default address and operand sizes are 16-bits */
        vie->addrsize = vie->addrsize_override != 0U ? 4U : 2U;
        vie->opsize = vie->opsize_override != 0U ? 4U : 2U;
    }
}

static int decode_prefixes(const struct vie_buf *in, struct x86_insn *vie,
                           enum x86_cpu_mode cpu_mode, bool cs_d)
{
    u8 x = 0U;

    for (u32 i = 0U; i < VIE_PREFIX_SIZE; i++) {
        if (vie_peek(in, vie, &x) != 0)
            return -1;
        if (x == 0x66U)
            vie->opsize_override = 1U;
        else if (x == 0x67U)
            vie->addrsize_override = 1U;
        else if (x == 0xF3U || x == 0xF2U)
            vie->rep = 1U;
        else if (segment_override(x))
            vie->seg = x;
        else if (x != 0xF0U)                            /* LOCK: ignored */
            break;
        vie_advance(vie);
    }

    /*
     * From section 2.2.1, "REX Prefixes", Intel SDM Vol 2:
     * - Only one REX prefix is allowed per instruction.
     * - The REX prefix must immediately precede the opcode byte or the
     *   escape opcode byte.
     * - If an instruction has a mandatory prefix (0x66, 0xF2 or 0xF3)
     *   the mandatory prefix must come before the REX prefix.
     */
    if (vie_peek(in, vie, &x) != 0)
        return -1;
    if (cpu_mode == X86_MODE_64 && x >= 0x40U && x <= 0x4FU) {
        vie->rex_present = 1U;
        vie->rex_w = (x >> 3U) & 1U;
        vie->rex_r = (x >> 2U) & 1U;
        vie->rex_x = (x >> 1U) & 1U;
        vie->rex_b = x & 1U;
        vie_advance(vie);
    }
    decode_op_and_addr_size(vie, cpu_mode, cs_d);
    return 0;
}

static int decode_opcode(const struct vie_buf *in, struct x86_insn *vie)
{
    u8 x;
    struct vie_op op;

    if (vie_peek(in, vie, &x) != 0)
        return -1;
    op = one_byte_opcodes[x];
    if (op.op_type == VIE_OP_TYPE_NONE)
        return -1;
    vie_advance(vie);
    if (op.op_type == VIE_OP_TYPE_TWO_BYTE) {
        if (vie_peek(in, vie, &x) != 0)
            return -1;
        op = two_byte_opcodes[x];
        if (op.op_type == VIE_OP_TYPE_NONE)
            return -1;
        vie_advance(vie);
    }
    vie->opcode = x;
    vie->op_type = op.op_type;
    vie->op_flags = op.op_flags;
    return 0;
}

static int decode_modrm(const struct vie_buf *in, struct x86_insn *vie, enum x86_cpu_mode cpu_mode)
{
    u8 x;

    if ((vie->op_flags & VIE_OP_F_NO_MODRM) != 0U)
        return 0;
    /* 16-bit addressing has its own ModRM table ([bx+si], disp16), which
     * ACRN reads as the 32-bit one: refuse it rather than misjudge the length. */
    if (cpu_mode == X86_MODE_REAL || vie->addrsize == 2U || vie_peek(in, vie, &x) != 0)
        return -1;
    vie->mod = (x >> 6U) & 0x3U;
    vie->rm = x & 0x7U;
    vie->reg = (x >> 3U) & 0x7U;

    /* A direct addressing mode makes no sense in the context of an NPF:
     * there has to be a memory access involved to cause it. */
    if (vie->mod == VIE_MOD_DIRECT)
        return -1;
    /* C6 / C7 are Group 11: only /0 is MOV. 0F BA is Group 8: only /4 is
     * BT. Group 1 becomes the operation its /reg names. */
    if ((vie->opcode == 0xC6U || vie->opcode == 0xC7U) && vie->reg != 0U)
        return -1;
    if (vie->op_type == VIE_OP_TYPE_BITTEST && vie->reg != 4U)
        return -1;
    if (vie->op_type == VIE_OP_TYPE_GROUP1) {
        vie->op_type = group1_op[vie->reg];
        if (vie->op_type == VIE_OP_TYPE_NONE)
            return -1;
    }

    /*
     * Table 2-5: Special Cases of REX Encodings
     *
     * mod=0, r/m=5 is used in the compatibility mode to indicate a disp32
     * without a base register; mod!=3, r/m=4 indicates that the SIB byte
     * is present. The 'b' bit in the REX prefix is don't care in these.
     */
    if (!((vie->mod == VIE_MOD_INDIRECT && vie->rm == VIE_RM_DISP32) || vie->rm == VIE_RM_SIB))
        vie->rm |= (u8)(vie->rex_b << 3U);
    vie->reg |= (u8)(vie->rex_r << 3U);

    if (vie->rm != VIE_RM_SIB) {
        if (vie->mod == VIE_MOD_INDIRECT_DISP8)
            vie->disp_bytes = 1U;
        else if (vie->mod == VIE_MOD_INDIRECT_DISP32)
            vie->disp_bytes = 4U;
        else if (vie->rm == VIE_RM_DISP32)
            vie->disp_bytes = 4U;   /* [rip] + disp32 in 64-bit mode, else disp32 */
    }
    vie_advance(vie);
    return 0;
}

static int decode_sib(const struct vie_buf *in, struct x86_insn *vie)
{
    u8 x;

    /* Proceed only if SIB byte is present */
    if ((vie->op_flags & VIE_OP_F_NO_MODRM) != 0U || vie->rm != VIE_RM_SIB)
        return 0;
    if (vie_peek(in, vie, &x) != 0)
        return -1;

    /* De-construct the SIB byte, apply the REX prefix modifiers */
    vie->ss = (x >> 6U) & 0x3U;
    vie->index = (u8)(((x >> 3U) & 0x7U) | (vie->rex_x << 3U));
    vie->base = (u8)((x & 0x7U) | (vie->rex_b << 3U));

    if (vie->mod == VIE_MOD_INDIRECT_DISP8)
        vie->disp_bytes = 1U;
    else if (vie->mod == VIE_MOD_INDIRECT_DISP32)
        vie->disp_bytes = 4U;
    /* Special case when base register is unused if mod = 0 and base =
     * %rbp or %r13 (Table 2-3 / Table 2-5). */
    else if (vie->base == 5U || vie->base == 13U)
        vie->disp_bytes = 4U;

    vie_advance(vie);
    return 0;
}

/* Little-endian n bytes, sign-extended from bit 8n - 1 when n < 8. */
static int decode_bytes(const struct vie_buf *in, struct x86_insn *vie, u8 n, s64 *out)
{
    u64 v = 0U;

    for (u8 i = 0U; i < n; i++) {
        u8 x;

        if (vie_peek(in, vie, &x) != 0)
            return -1;
        v |= (u64)x << (8U * i);
        vie_advance(vie);
    }
    if (n < 8U) {
        u32 sh = 64U - 8U * n;

        v = (u64)((s64)(v << sh) >> sh);
    }
    *out = (s64)v;
    return 0;
}

static int decode_displacement(const struct vie_buf *in, struct x86_insn *vie)
{
    return vie->disp_bytes != 0U ? decode_bytes(in, vie, vie->disp_bytes, &vie->displacement) : 0;
}

static int decode_immediate(const struct vie_buf *in, struct x86_insn *vie)
{
    /*
     * Section 2.2.1.5 "Immediates", Intel SDM: in 64-bit mode the typical
     * size of immediate operands remains 32-bits. When the operand size
     * is 64-bits, the processor sign-extends all immediates to 64-bits.
     */
    if ((vie->op_flags & VIE_OP_F_IMM) != 0U)
        vie->imm_bytes = (vie->opsize == 4U || vie->opsize == 8U) ? 4U : 2U;
    else if ((vie->op_flags & VIE_OP_F_IMM8) != 0U)
        vie->imm_bytes = 1U;
    return vie->imm_bytes != 0U ? decode_bytes(in, vie, vie->imm_bytes, &vie->immediate) : 0;
}

static int decode_moffset(const struct vie_buf *in, struct x86_insn *vie)
{
    /* Section 2.2.1.4, "Direct Memory-Offset MOVs", Intel SDM: the memory
     * offset size follows the address-size of the instruction. */
    if ((vie->op_flags & VIE_OP_F_MOFFSET) == 0U)
        return 0;
    if (decode_bytes(in, vie, vie->addrsize, &vie->displacement) != 0)
        return -1;
    if (vie->addrsize < 8U)                             /* an offset, not signed */
        vie->displacement &= (s64)size2mask[vie->addrsize];
    return 0;
}

int x86_insn_decode(struct x86_insn *vie, const u8 *bytes, u32 n,
                    enum x86_cpu_mode mode, bool cs_d)
{
    const struct vie_buf in = { bytes, n };

    *vie = (struct x86_insn){ 0 };
    if (decode_prefixes(&in, vie, mode, cs_d) != 0 || decode_opcode(&in, vie) != 0 ||
        decode_modrm(&in, vie, mode) != 0 || decode_sib(&in, vie) != 0 ||
        decode_displacement(&in, vie) != 0 || decode_immediate(&in, vie) != 0 ||
        decode_moffset(&in, vie) != 0)
        return -1;
    /* A REP prefix means something only on STOS and MOVS. */
    if (vie->rep != 0U && vie->op_type != VIE_OP_TYPE_STOS && vie->op_type != VIE_OP_TYPE_MOVS)
        return -1;
    /* MOVS's RAM side is DS:RSI or ES:RDI: their bases are 0 only in
     * 64-bit mode and without an FS / GS override.
     * ponytail: refused elsewhere (no segment bases here); take them from
     * the backend when a 32-bit guest copies to or from MMIO. */
    if (vie->op_type == VIE_OP_TYPE_MOVS &&
        (mode != X86_MODE_64 || vie->seg == 0x64U || vie->seg == 0x65U))
        return -1;
    return vie_opsize(vie);
}

bool x86_insn_reads(const struct x86_insn *vie)
{
    switch (vie->op_type) {
    case VIE_OP_TYPE_MOV:
        return !x86_insn_writes(vie);
    case VIE_OP_TYPE_STOS:
    case VIE_OP_TYPE_MOVS:
        return false;
    default:
        return true;    /* MOVZX MOVSX SUB CMP TEST BT AND OR XCHG */
    }
}

bool x86_insn_writes(const struct x86_insn *vie)
{
    switch (vie->op_type) {
    case VIE_OP_TYPE_MOV:
        return vie->opcode == 0x88U || vie->opcode == 0x89U || vie->opcode == 0xA3U ||
               vie->opcode == 0xC6U || vie->opcode == 0xC7U;
    case VIE_OP_TYPE_STOS:
    case VIE_OP_TYPE_OR:
    case VIE_OP_TYPE_XCHG:
        return true;
    case VIE_OP_TYPE_AND:
        return vie->opcode != 0x23U;                    /* 23: into the register */
    default:
        return false;   /* MOVZX MOVSX SUB CMP TEST BT: loads; MOVS: the caller's */
    }
}

bool x86_insn_movs_ram(const struct x86_insn *vie, const u64 gpr[16], bool mmio_write,
                       u64 *gla)
{
    if (vie->op_type != VIE_OP_TYPE_MOVS)
        return false;
    /* 64-bit mode, DS / ES (decode): the segment base is 0 */
    *gla = gpr[mmio_write ? REG_RSI : REG_RDI] & size2mask[vie->addrsize];
    return true;
}

/* ── emulate ────────────────────────────────────────────────────────── */

/*
 * 64-bit mode imposes limitations on accessing legacy high byte registers
 * (lhbr). They cannot be addressed if the REX prefix is present: the values
 * 4, 5, 6 and 7 of 'ModRM:reg' then address %spl, %bpl, %sil and %dil.
 * Without REX they address %ah, %ch, %dh and %bh.
 */
static u32 vie_calc_bytereg(const struct x86_insn *vie, bool *lhbr)
{
    *lhbr = vie->rex_present == 0U && (vie->reg & 0x4U) != 0U;
    return *lhbr ? (vie->reg & 0x3U) : vie->reg;
}

static u8 vie_read_bytereg(const u64 gpr[16], const struct x86_insn *vie)
{
    bool lhbr;
    u64 val = gpr[vie_calc_bytereg(vie, &lhbr)];

    /* %ah = %rax >> 8 */
    return lhbr ? (u8)(val >> 8U) : (u8)val;
}

static void vie_write_bytereg(u64 gpr[16], const struct x86_insn *vie, u8 byte)
{
    bool lhbr;
    u32 reg = vie_calc_bytereg(vie, &lhbr);
    u64 val = byte, mask = 0xFFU;

    if (lhbr) {
        val <<= 8U;
        mask <<= 8U;
    }
    gpr[reg] = val | (gpr[reg] & ~mask);
}

/* 1- and 2-byte writes keep the rest; 4-byte writes clear bits 63:32. */
static void vie_update_register(u64 gpr[16], u32 reg, u64 val, u8 size)
{
    switch (size) {
    case 1U:
    case 2U:
        gpr[reg] = (val & size2mask[size]) | (gpr[reg] & ~size2mask[size]);
        break;
    case 4U:
        gpr[reg] = val & 0xFFFFFFFFUL;
        break;
    default:                                            /* size == 8 */
        gpr[reg] = val;
        break;
    }
}

static int emulate_mov(u64 gpr[16], const struct x86_insn *vie, u64 *val)
{
    u8 size = vie->opsize;

    switch (vie->opcode) {
    case 0x88U:     /* 88/r: mov r/m8, r8 (REX: %ah..%bh not available) */
        *val = vie_read_bytereg(gpr, vie);
        break;
    case 0x89U:     /* 89/r: mov r/m16|32|64, r16|32|64 */
        *val = gpr[vie->reg] & size2mask[size];
        break;
    case 0x8AU:     /* 8A/r: mov r8, r/m8 */
        vie_write_bytereg(gpr, vie, (u8)*val);
        break;
    case 0x8BU:     /* 8B/r: mov r16|32|64, r/m16|32|64 */
        vie_update_register(gpr, vie->reg, *val, size);
        break;
    case 0xA1U:     /* A1: mov AX|EAX|RAX, moffs */
        vie_update_register(gpr, REG_RAX, *val, size);
        break;
    case 0xA3U:     /* A3: mov moffs, AX|EAX|RAX */
        *val = gpr[REG_RAX] & size2mask[size];
        break;
    case 0xC6U:     /* C6/0: mov r/m8, imm8 */
        *val = (u64)vie->immediate & size2mask[1];
        break;
    case 0xC7U:     /* C7/0: mov r/m16|32, imm16|32; REX.W: imm32 sign-extended to 64 */
        *val = (u64)vie->immediate & size2mask[size];
        break;
    default:
        return -1;
    }
    return 0;
}

static int emulate_movx(u64 gpr[16], const struct x86_insn *vie, const u64 *val)
{
    switch (vie->opcode) {
    case 0xB6U:     /* 0F B6/r: movzx r16|32|64, r/m8 */
        vie_update_register(gpr, vie->reg, (u8)*val, vie->opsize);
        break;
    case 0xB7U:     /* 0F B7/r: movzx r32|64, r/m16 */
        vie_update_register(gpr, vie->reg, (u16)*val, vie->opsize);
        break;
    case 0xBEU:     /* 0F BE/r: movsx r16|32|64, r/m8 */
        vie_update_register(gpr, vie->reg, (u64)(s64)(s8)*val, vie->opsize);
        break;
    default:
        return -1;
    }
    return 0;
}

/* The ModRM:reg operand at `size` bytes, %ah..%bh included. */
static u64 vie_read_reg(const u64 gpr[16], const struct x86_insn *vie, u8 size)
{
    return size == 1U ? vie_read_bytereg(gpr, vie) : gpr[vie->reg] & size2mask[size];
}

static void vie_write_reg(u64 gpr[16], const struct x86_insn *vie, u64 val, u8 size)
{
    if (size == 1U)
        vie_write_bytereg(gpr, vie, (u8)val);
    else
        vie_update_register(gpr, vie->reg, val, size);
}

/* The status flags (CF PF AF ZF SF OF) of x - y at `size` bytes, as SUB
 * sets them. ACRN runs the SUB on the host (getcc, pushfq); these are the
 * SDM's definitions, so the host test can hold them against the CPU. */
static u64 getcc(u8 size, u64 x_in, u64 y_in)
{
    u64 mask = size2mask[size], sign = (mask >> 1U) + 1U;
    u64 x = x_in & mask, y = y_in & mask, r = (x - y) & mask;
    u64 f = 0U;
    u8 p = (u8)r;

    p ^= (u8)(p >> 4U);
    p ^= (u8)(p >> 2U);
    p ^= (u8)(p >> 1U);
    if (x < y)
        f |= PSL_C;                                     /* borrow */
    if ((p & 1U) == 0U)
        f |= PSL_PF;                                    /* even ones in the low byte */
    if (((x ^ y ^ r) & 0x10U) != 0U)
        f |= PSL_AF;                                    /* borrow out of bit 3 */
    if (r == 0U)
        f |= PSL_Z;
    if ((r & sign) != 0U)
        f |= PSL_N;
    if (((x ^ y) & (x ^ r) & sign) != 0U)
        f |= PSL_V;                                     /* signs differ, result took y's */
    return f;
}

/* The status bits in `psl` from rflags2, the rest of them cleared. */
static void vie_update_rflags(u64 *rflags, u64 rflags2, u64 psl)
{
    *rflags = (*rflags & ~(u64)RFLAGS_STATUS_BITS) | (rflags2 & psl);
}

/*
 * SUB, CMP, AND, OR and TEST, Group 1 included. ACRN has one function per
 * operation (emulate_sub ... emulate_test); they differ only in the
 * operator, the operand order and where the result goes:
 *   2B sub r, r/m      3B cmp r, r/m      23 and r, r/m     (register first)
 *   39 cmp r/m, r      08 / 09 or r/m, r  84 / 85 test r/m, r
 *   80 / 81 / 83 /1 or, /4 and, /7 cmp r/m, imm (imm8 sign-extended for 83)
 * SUB / CMP set all six flags; AND / OR / TEST clear OF and CF and set SF,
 * ZF, PF by the result (AF is undefined: cleared, as ACRN does).
 */
static int emulate_alu(u64 gpr[16], const struct x86_insn *vie, u64 *rflags, u64 *val)
{
    u8 size = vie_opsize(vie);
    u64 mask = size2mask[size];
    bool imm = vie->opcode == 0x80U || vie->opcode == 0x81U || vie->opcode == 0x83U;
    bool reg_first = vie->opcode == 0x2BU || vie->opcode == 0x3BU || vie->opcode == 0x23U;
    u64 mem = *val & mask;
    u64 other = imm ? (u64)vie->immediate & mask : vie_read_reg(gpr, vie, size);
    u64 x = reg_first ? other : mem, y = reg_first ? mem : other, result;

    switch (vie->op_type) {
    case VIE_OP_TYPE_SUB:
    case VIE_OP_TYPE_CMP:
        result = (x - y) & mask;
        vie_update_rflags(rflags, getcc(size, x, y), RFLAGS_STATUS_BITS);
        break;
    case VIE_OP_TYPE_AND:
    case VIE_OP_TYPE_TEST:
        result = x & y;
        vie_update_rflags(rflags, getcc(size, result, 0U), PSL_PF | PSL_Z | PSL_N);
        break;
    default:                                            /* OR */
        result = x | y;
        vie_update_rflags(rflags, getcc(size, result, 0U), PSL_PF | PSL_Z | PSL_N);
        break;
    }
    if (vie->op_type == VIE_OP_TYPE_SUB || (vie->op_type == VIE_OP_TYPE_AND && reg_first))
        vie_update_register(gpr, vie->reg, result, size);   /* 2B / 23: never a byte op */
    else if (x86_insn_writes(vie))
        *val = result;
    return 0;
}

/* 0F BA /4: bt r/m16|32|64, imm8 -- the bit into CF; the other flags are
 * left (ZF is unaffected, the rest undefined). */
static int emulate_bittest(const struct x86_insn *vie, u64 *rflags, const u64 *val)
{
    /* Intel SDM, Vol 2, Table 3-2: the offset is taken modulo the width */
    u64 bitoff = (u64)vie->immediate & ((u64)vie->opsize * 8U - 1U);

    if (((*val >> bitoff) & 1U) != 0U)
        *rflags |= PSL_C;
    else
        *rflags &= ~(u64)PSL_C;
    return 0;
}

/* 86 / 87: xchg r/m, r -- the memory's old value into the register. */
static int emulate_xchg(u64 gpr[16], const struct x86_insn *vie, u64 *val)
{
    u8 size = vie_opsize(vie);
    u64 old = *val & size2mask[size];

    *val = vie_read_reg(gpr, vie, size);
    vie_write_reg(gpr, vie, old, size);
    return 0;
}

/*
 * STOS (AA / AB) stores RAX at ES:RDI; MOVS (A4 / A5) moves DS:RSI to
 * ES:RDI, *val carrying the element from the caller's read to its write.
 * Each steps its index registers by the element size, down when DF is
 * set. REP runs one element per exit: RCX counts down and *repeat keeps
 * RIP on the instruction until it reaches 0 (ACRN: vcpu_retain_rip).
 */
static int emulate_string(u64 gpr[16], const struct x86_insn *vie, u64 rflags,
                          u64 *val, bool *repeat)
{
    /* update the Memory Operand byte size if necessary */
    u8 opsize = vie_opsize(vie);
    u64 mask = size2mask[vie->addrsize];
    u64 step = (rflags & PSL_D) != 0U ? (u64)0U - opsize : (u64)opsize;

    /* The count register is %rcx, %ecx or %cx depending on the address
     * size of the instruction. */
    if (vie->rep != 0U && (gpr[REG_RCX] & mask) == 0U) {
        *val = 0U;
        return -1;      /* nothing to move: no access can have faulted */
    }
    *val = (vie->op_type == VIE_OP_TYPE_STOS ? gpr[REG_RAX] : *val) & size2mask[opsize];
    vie_update_register(gpr, REG_RDI, gpr[REG_RDI] + step, vie->addrsize);
    if (vie->op_type == VIE_OP_TYPE_MOVS)
        vie_update_register(gpr, REG_RSI, gpr[REG_RSI] + step, vie->addrsize);
    if (vie->rep != 0U) {
        u64 rcx = gpr[REG_RCX] - 1U;

        vie_update_register(gpr, REG_RCX, rcx, vie->addrsize);
        /* Repeat the instruction if the count register is not zero. */
        *repeat = (rcx & mask) != 0U;
    }
    return 0;
}

int x86_insn_emulate(const struct x86_insn *vie, u64 gpr[16], u64 *rflags,
                     u64 *val, bool *repeat)
{
    *repeat = false;
    switch (vie->op_type) {
    case VIE_OP_TYPE_MOV:
        return emulate_mov(gpr, vie, val);
    case VIE_OP_TYPE_MOVSX:
    case VIE_OP_TYPE_MOVZX:
        return emulate_movx(gpr, vie, val);
    case VIE_OP_TYPE_STOS:
    case VIE_OP_TYPE_MOVS:
        return emulate_string(gpr, vie, *rflags, val, repeat);
    case VIE_OP_TYPE_SUB:
    case VIE_OP_TYPE_CMP:
    case VIE_OP_TYPE_AND:
    case VIE_OP_TYPE_OR:
    case VIE_OP_TYPE_TEST:
        return emulate_alu(gpr, vie, rflags, val);
    case VIE_OP_TYPE_BITTEST:
        return emulate_bittest(vie, rflags, val);
    case VIE_OP_TYPE_XCHG:
        return emulate_xchg(gpr, vie, val);
    default:
        return -1;
    }
}
