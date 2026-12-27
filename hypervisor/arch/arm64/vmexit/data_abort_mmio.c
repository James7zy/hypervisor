/* SPDX-License-Identifier: BSD-3-Clause */
#include "insn_decode.h"
#include <mmio.h>
#include <vm.h>
#include <vm_config.h>
#include <io_req.h>
#include "data_abort.h"

/* ESR_EL2 ISS fields for a Data Abort (EC = 0x24). */
#define ISS_ISV(iss)  (((iss) >> 24) & 0x1U)   /* Instruction Syndrome Valid */
#define ISS_SAS(iss)  (((iss) >> 22) & 0x3U)   /* Access size 00..11 -> 1/2/4/8 */
#define ISS_SSE(iss)  (((iss) >> 21) & 0x1U)   /* load: sign-extend */
#define ISS_SRT(iss)  (((iss) >> 16) & 0x1FU)  /* Transfer register 0..31 */
#define ISS_SF(iss)   (((iss) >> 15) & 0x1U)   /* load: into an X register */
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
    /* level 0 too: an IPA past the input size (VTCR_EL2.T0SZ) faults
     * there whatever the start level */
    bool translation = info.fsc >= 0x04 && info.fsc <= 0x07;
    bool access_flag = info.fsc >= 0x09 && info.fsc <= 0x0b;
    bool permission = info.fsc >= 0x0c && info.fsc <= 0x0f;
    bool address_size = info.fsc <= 0x03;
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
    /* a cache maintenance op there, or on a read-only page: no device has
     * a line to clean (KVM skips it too); on a walk the table itself is
     * missing */
    info.cmo_skip = info.ec == 0x24 && !s1ptw && cm &&
                    ((translation && info.ipa_valid) || permission);
    /* What a guest's access to an address it may not use causes. An
     * address-size fault could also be a Stage-2 descriptor of EL2's own
     * past the PA size. Any other status parks: an external abort (on the
     * Stage-2 walk too), TLB conflict and access flag are the hardware's
     * or EL2's; alignment and an exclusive or atomic a Device page does
     * not support are the guest's, but no abort of ours would mean more. */
    info.guest_sea = translation || permission || address_size;
    return info;
}

static u64 *base_reg(struct arch_regs *regs, u8 rn)
{
    return rn == GPR_ZR ? &regs->sp_el1 : &regs->x[rn];
}

/* The access's bytes of a value: what a store gives the device or the DM,
 * as KVM's vcpu_data_guest_to_host (little-endian guests only). */
static u64 width_mask(u64 v, u8 size)
{
    return size == 8U ? v : v & ((1ULL << (8U * size)) - 1ULL);
}

/* What a load of `size` bytes leaves in its register, as KVM's
 * kvm_handle_mmio_return: the device's or the DM's value cut to the access,
 * sign-extended for LDRS*, 32 bits for a W register. Every load path. */
static u64 load_value(u64 raw, u8 size, bool sign, bool xreg)
{
    u32 sh = 64U - 8U * size;
    u64 v = width_mask(raw, size);

    if (sign && size < 8U)
        v = (u64)((s64)(v << sh) >> sh);
    return xreg ? v : (u64)(u32)v;
}

static u64 insn_value(const struct insn_access *d, u64 raw)
{
    return load_value(raw, d->size, d->sign_extend, d->reg_size == 8U);
}

static bool mmio_dispatch_one(struct vm *m, u64 addr, u8 size, bool is_write,
                              u64 data, u64 *result)
{
    struct mmio_access acc = {
        .addr = addr,
        .size = size,
        .is_write = is_write,
        .data = data,
    };

    if (mmio_bus_dispatch(m, &acc) != 0)
        return false;
    if (!is_write)
        *result = acc.data;
    return true;
}

/*
 * no region covers the IPA. A user VM's request goes to the Service
 * VM through its io_req page and this vCPU blocks until HC_IO_REQ_DONE.
 * Returns false (caller fails closed) for the Service VM itself, a missing
 * page or a busy slot; on success it unwinds (noreturn), and so it does
 * when another pCPU stopped this vCPU meanwhile: no abort for it then.
 */
static bool mmio_forward(struct vcpu *v, u64 ipa, u8 size, bool is_write,
                         u64 data, u8 rt, u64 esr)
{
    struct acrn_mmio_request req = {
        .direction = is_write ? ACRN_IOREQ_DIR_WRITE : ACRN_IOREQ_DIR_READ,
        .address = ipa,
        .size = size,
        .value = is_write ? data : 0,
    };
    struct io_req_page *page;
    struct acrn_io_request *slot;

    if (v == NULL || v->owner == NULL || vm_is_service(v->owner))
        return false;
    page = io_req_page_get(v->owner->id);
    if (page == NULL)
        return false;
    slot = io_req_publish(page, v->vcpu_idx, &req, 0);
    if (slot == NULL)
        return false;

    /* Publish the wait fields before the state CAS: the release CAS orders
     * them for the Service VM's completion handler. `active` atomic: that
     * handler may read it on a state it read before this. */
    v->io_wait.is_write = is_write;
    v->io_wait.rt = rt;
    v->arch.io_esr = esr;
    __atomic_store_n(&v->io_wait.active, true, __ATOMIC_RELAXED);
    if (vcpu_state_step(&v->state, VCPU_EV_BLOCK_IO) != 0) {
        __atomic_store_n(&v->io_wait.active, false, __ATOMIC_RELAXED);
        io_req_release(slot);
        hv_restore();   /* swept OFF mid-flight: unwind, as handle_wfx does */
    }

    /* No save here: the scheduler's switch-away saves a BLOCKED_IO
     * prev. Putting at the block site masks CNTV on a pCPU that may idle and
     * re-enter this vCPU through the self-re-pick branch, which skips
     * resume — the guest then ran with its timer masked forever. */
    v->stats.mmio++;   /* a forwarded access counts as MMIO handled */
    /* the request is published and this vCPU blocked: wake the
     * Service VM's consumer (it retries DONE on EBUSY if it races ahead).
     * ponytail: a Service VM that never enables the line (no HSM loaded)
     * keeps the edge pending, so its WFI cannot block and it spins (the
     * pending-but-disabled gap). Skip the pulse while the line is
     * disabled if a Service VM without an HSM ever forwards for long. */
    vm_service_upcall();
    hv_restore();
    return false;   /* not reached */
}

/* whether a device model may answer this access: any for a VM one
 * launched, unless real-time (its DM serves no io_req); for a static VM
 * only one wholly inside a declared window, nobody else would ever answer. */
static bool dm_serves(const struct vm *m, u64 ipa, u64 size)
{
    const struct vm_config *c = m->config;

    if (c->load_order == VM_LOAD_POST_LAUNCHED)
        return !c->rt;
    for (u32 w = 0U; w < sizeof(c->arch.fwd_win) / sizeof(c->arch.fwd_win[0]); w++) {
        u64 base = c->arch.fwd_win[w].base, len = c->arch.fwd_win[w].size;

        /* no ipa + size: it may wrap at the top of the address space */
        if (ipa >= base && size <= len && ipa - base <= len - size)
            return true;
    }
    return false;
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
static bool mmio_handle_insn(struct vm *m, struct arch_regs *regs,
                             const struct insn_access *d,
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
        u64 data = (d->is_write && rt != GPR_ZR) ? width_mask(regs->x[rt], d->size) : 0;

        if (!mmio_dispatch_one(m, info->ipa + (u64)i * d->size, d->size,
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

int mmio_handle_data_abort(struct vcpu *v, struct arch_regs *regs,
                           const struct abort_snapshot *fault)
{
    u32 iss = (u32)fault->esr;
    struct abort_info info = abort_classify(fault);

    if (info.cmo_skip) {
        guest_skip_insn(regs, fault->esr);
        return 0;
    }
    if (!info.mmio_allowed)
        return -1;

    if (!info.isv) {
        struct insn_access d;
        u32 insn;

        /* from AArch32 (EL0) the word at ELR is no A64 instruction */
        if ((regs->spsr_el2 & PSTATE_NRW) != 0ULL)
            return -1;
        if (!guest_insn_fetch(fault->elr, &insn))
            return -1;
        if (!insn_decode(iss, insn, &d))
            return -1;
        if (!mmio_handle_insn(v->owner, regs, &d, fault, &info))
            return -1;
        guest_skip_insn(regs, fault->esr);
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
        acc.data = (srt == 31U) ? 0ULL : width_mask(regs->x[srt], acc.size);
    }

    /* No region at all: forward a user VM's access to the Service VM if a
     * device model serves it, else fail closed. A registered handler that
     * failed still falls through to -1 (fail closed), so a misbehaving
     * device is never mistaken for "no device". */
    if (!mmio_bus_has(v->owner, info.ipa)) {
        if (dm_serves(v->owner, info.ipa, acc.size))
            (void)mmio_forward(v, info.ipa, acc.size, acc.is_write,
                               acc.is_write ? acc.data : 0, (u8)srt, fault->esr);
        return -1;
    }

    /* No handler, or the device failed: caller logs DFSC + parks. */
    if (mmio_bus_dispatch(v->owner, &acc) != 0)
        return -1;

    if (!acc.is_write && srt != 31U) {
        /* Load: device result -> destination GPR. */
        regs->x[srt] = load_value(acc.data, acc.size, ISS_SSE(iss) != 0U, ISS_SF(iss) != 0U);
    }

    /* Advance past the faulting load/store; el1_sync_handler erets back. */
    guest_skip_insn(regs, fault->esr);
    return 0;
}

/* consume a completed io_req. The vCPU is BLOCKED_IO, so its saved
 * frame is the one eret will use after sched_wake_io re-queues it; the
 * access's ESR says the load's width and sign and how far to step. */
void vcpu_arch_io_complete(struct vcpu *v, u64 value)
{
    u32 iss = (u32)v->arch.io_esr;

    if (!v->io_wait.active)
        return;
    if (!v->io_wait.is_write && v->io_wait.rt != GPR_ZR)
        v->regs.x[v->io_wait.rt] = load_value(value, mmio_sas_to_bytes(ISS_SAS(iss)),
                                              ISS_SSE(iss) != 0U, ISS_SF(iss) != 0U);
    guest_skip_insn(&v->regs, v->arch.io_esr);
    v->io_wait.active = false;
}
