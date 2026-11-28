/* SPDX-License-Identifier: TBD */
#include "insn_decode.h"
#include <mmio.h>
#include "data_abort.h"

/* ESR_EL2 ISS fields for a Data Abort (EC = 0x24). */
#define ISS_ISV(iss)  (((iss) >> 24) & 0x1U)   /* Instruction Syndrome Valid */
#define ISS_SAS(iss)  (((iss) >> 22) & 0x3U)   /* Access size 00..11 -> 1/2/4/8 */
#define ISS_SRT(iss)  (((iss) >> 16) & 0x1FU)  /* Transfer register 0..31 */
#define ISS_WNR(iss)  (((iss) >> 6)  & 0x1U)   /* Write not Read */

#define GPR_ZR 31U   /* transfer register 31 is the zero register */

/* SAS (00,01,10,11) -> access size in bytes (1,2,4,8). */
static u8 mmio_sas_to_bytes(u32 sas)
{
    return (u8)(1U << sas);
}

struct abort_info abort_classify(const struct abort_snapshot *fault)
{
    u32 iss = (u32)fault->esr;
    struct abort_info info = {
        .ec = (u32)(fault->esr >> 26) & 0x3fU,
        .fsc = iss & 0x3fU,
        .class_name = "unknown",
    };
    bool translation = info.fsc >= 0x05 && info.fsc <= 0x07;
    bool access_flag = info.fsc >= 0x09 && info.fsc <= 0x0b;
    bool permission = info.fsc >= 0x0d && info.fsc <= 0x0f;
    bool s1ptw = (iss & (1U << 7)) != 0;
    bool cm = (iss & (1U << 8)) != 0;

    if (info.ec != 0x24 && info.ec != 0x20)
        return info;
    if (translation)
        info.class_name = "translation";
    else if (access_flag)
        info.class_name = "access-flag";
    else if (permission)
        info.class_name = "permission";
    /* FnV is defined for synchronous external abort (not a universal flag). */
    info.far_valid = translation || access_flag || permission ||
                     (info.fsc == 0x10 && !(iss & (1U << 10)));
    info.wnr_valid = info.ec == 0x24 && (translation || access_flag || permission);
    if ((translation || access_flag) && !s1ptw) {
        /* Non-LPA2 FIPA: HPFAR[39:4] -> IPA[47:12], then profile bounds. */
        info.ipa = ((fault->hpfar & 0xfffffffff0ULL) << 8) |
                   (fault->far & 0xfffULL);
        info.ipa_valid = (fault->hpfar >> 40) == 0 && info.ipa < (1ULL << 39);
    }
    info.isv = ISS_ISV(iss) != 0;
    /* A translation fault with a valid IPA has a device behind it or not;
     * the ISV=1 path reads the syndrome, the ISV=0 path fetches and decodes. */
    info.mmio_allowed = info.ec == 0x24 && translation &&
                        !s1ptw && !cm && info.ipa_valid;
    return info;
}

static u64 *base_reg(struct arch_regs *regs, u8 rn)
{
    return rn == GPR_ZR ? &regs->sp_el1 : &regs->x[rn];
}

/* Truncate the device's value to the access width, then apply the
 * instruction's sign/zero extension into the destination register width. */
static u64 insn_value(const struct insn_access *d, u64 raw)
{
    u32 bits = (u32)d->size * 8U;
    u64 mask = d->size == 8U ? ~0ULL : (1ULL << bits) - 1ULL;

    raw &= mask;
    if (d->sign_extend) {
        s64 v = (s64)(raw << (64U - bits)) >> (64U - bits);

        return d->reg_size == 4U ? (u64)(u32)(s32)v : (u64)v;
    }
    return raw;
}

static bool mmio_dispatch_one(u64 addr, u8 size, bool is_write, u64 data,
                              u64 *result)
{
    struct mmio_access acc = {
        .addr = addr,
        .size = size,
        .is_write = is_write,
        .data = data,
    };

    if (mmio_bus_dispatch(&acc) != 0)
        return false;
    if (!is_write)
        *result = acc.data;
    return true;
}

/*
 * Apply one decoded ISV=0 access. The GPRs hold virtual addresses; the abort
 * carries the faulting VA (FAR) and the faulting IPA (HPFAR+offset). They
 * differ for any non-identity Stage-1 mapping, so validate the VA against
 * FAR and dispatch at the IPA. The fault IPA is authoritative for the first
 * element; a pair second-element fault or a stale snapshot is rejected
 * rather than replayed. Register state is committed only after every
 * element dispatched.
 */
static bool mmio_handle_insn(struct arch_regs *regs, const struct insn_access *d,
                             const struct abort_snapshot *fault,
                             const struct abort_info *info)
{
    u64 *rn;
    u64 base, first_va;
    u64 values[2] = { 0, 0 };
    u32 count = d->pair ? 2U : 1U;
    u32 bytes = (u32)d->size * count;

    /* Rn=31 selects the stack pointer by the interrupted PSTATE. The trap
     * frame saves only SP_EL1, which is the one for EL1h; EL0t/EL1t would
     * need SP_EL0. Fail closed instead of writing the wrong stack pointer. */
    if (d->rn == GPR_ZR && (regs->spsr_el2 & 0xfULL) != 0x5ULL)
        return false;

    rn = base_reg(regs, d->rn);
    base = *rn;
    first_va = d->post_index ? base : base + (u64)(s64)d->offset;

    if (!info->far_valid || fault->far != first_va)
        return false;

    /* Both pair elements must stay in one 4 KB Stage-1 page: only then is
     * the second element's IPA first->ipa + size without translating again.
     * A single access must not cross the page either. */
    if ((first_va & 0xfffULL) + bytes > 0x1000ULL)
        return false;

    for (u32 i = 0; i < count; i++) {
        u8 rt = i ? d->rt2 : d->rt;
        u64 data = (d->is_write && rt != GPR_ZR) ? regs->x[rt] : 0;

        if (!mmio_dispatch_one(info->ipa + (u64)i * d->size, d->size,
                               d->is_write, data, &values[i]))
            return false;
    }

    if (!d->is_write) {
        if (d->rt != GPR_ZR)
            regs->x[d->rt] = insn_value(d, values[0]);
        if (d->pair && d->rt2 != GPR_ZR)
            regs->x[d->rt2] = insn_value(d, values[1]);
    }
    if (d->writeback)
        *rn = d->post_index ? base + (u64)(s64)d->offset : first_va;
    return true;
}

int mmio_handle_data_abort(struct arch_regs *regs, const struct abort_snapshot *fault)
{
    u32 iss = (u32)fault->esr;
    struct abort_info info = abort_classify(fault);

    if (!info.mmio_allowed)
        return -1;

    if (!info.isv) {
        struct insn_access d;
        u32 insn;

        if (!guest_insn_fetch(fault->elr, &insn))
            return -1;
        if (!insn_decode(iss, insn, &d))
            return -1;
        if (!mmio_handle_insn(regs, &d, fault, &info))
            return -1;
        regs->elr_el2 += 4;
        return 0;
    }

    u32 srt = ISS_SRT(iss);

    struct mmio_access acc;
    acc.addr     = info.ipa;
    acc.offset   = 0;   /* filled in by mmio_bus_dispatch */
    acc.size     = mmio_sas_to_bytes(ISS_SAS(iss));
    acc.is_write = (ISS_WNR(iss) != 0U);
    acc.data     = 0;

    if (acc.is_write) {
        /* Source GPR -> data. SRT=31 is the zero register. */
        acc.data = (srt == 31U) ? 0ULL : regs->x[srt];
    }

    /* No region, or the device failed: caller logs DFSC + parks. */
    if (mmio_bus_dispatch(&acc) != 0)
        return -1;

    if (!acc.is_write && srt != 31U) {
        /* Load: device result -> destination GPR. */
        regs->x[srt] = acc.data;
    }

    /* Advance past the faulting load/store; el1_sync_handler erets back. */
    regs->elr_el2 += 4;
    return 0;
}
