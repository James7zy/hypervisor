/* SPDX-License-Identifier: BSD-3-Clause */
#include <mmio.h>
#include <setjmp.h>
#include <string.h>
#include <io_req.h>
#include <vm.h>
#include <vm_config.h>
#include "data_abort.h"
#include "host_test.h"

int tests_run;
int tests_failed;
static int calls;
static int handler_result;
static int fail_on_call = -1;
static struct mmio_access captured;
static struct mmio_access log_acc[4];
static u64 handler_data = 0xabcdef;

/* the forwarding path needs a vCPU. Host tests construct one
 * instead of relying on current_vcpu(), and supply the blocking primitives. */
/* the Service VM's upcall line, as the board config gives it; VM1 is
 * one a device model launched, which serves its whole address space. */
const struct vm_config vm_configs[NR_VMS] = { [0] = { .upcall_irq = 96 },
                                             [1] = { .load_order = VM_LOAD_POST_LAUNCHED } };
static struct vcpu tvcpu;
static int put_calls;
static jmp_buf io_blocked;

void vcpu_arch_put(struct vcpu *v)
{
    (void)v;
    put_calls++;
}

void hv_restore(void)
{
    longjmp(io_blocked, 1);
}

/* the real vm_service_upcall (vm.c) pulses through the virq
 * core; count the pulses it sends on the Service VM's upcall line. */
static int upcalls;

int virq_pulse(struct vm *m, u32 virq, u8 src)
{
    if (m == &vm[0] && virq == 96U && src == VIRQ_SRC_HV)
        upcalls++;
    return 0;
}

int virq_claim(struct vm *m, u32 virq, u8 src, bool level)
{
    (void)m; (void)virq; (void)src; (void)level;
    return 0;
}

static int call_abort(struct arch_regs *regs, const struct abort_snapshot *fault)
{
    tvcpu = (struct vcpu){ .owner = &vm[0], .state = VCPU_RUNNING };
    return mmio_handle_data_abort(&tvcpu, regs, fault);
}

/* VM1's abort with its vCPU stopped by another pCPU: not handled here, and
 * a forward it reaches unwinds (hv_restore) instead of blocking. */
static bool stopped_abort(struct arch_regs *regs, const struct abort_snapshot *fault)
{
    tvcpu = (struct vcpu){ .owner = &vm[1], .state = VCPU_OFF };
    if (setjmp(io_blocked))
        return true;
    return mmio_handle_data_abort(&tvcpu, regs, fault) != 0;
}

static int call_abort_guest(struct arch_regs *regs,
                            const struct abort_snapshot *fault)
{
    tvcpu = (struct vcpu){ .owner = &vm[1], .state = VCPU_RUNNING };
    return mmio_handle_data_abort(&tvcpu, regs, fault);
}

/* the test supplies the instruction fetch the arch file provides on
 * target, so the whole ISV=0 path (decode, address check, bus, writeback) is
 * exercised on the host. */
static u32 fetched_insn;
static bool fetch_ok = true;
static bool fetch_seen;
static u64 fetched_va;

bool guest_insn_fetch(u64 va, u32 *insn)
{
    fetched_va = va;
    fetch_seen = true;
    if (!fetch_ok)
        return false;
    *insn = fetched_insn;
    return true;
}

int printk(const char *fmt, ...)
{
    (void)fmt;
    return 0;
}

static int spy(struct mmio_access *acc, void *ctx)
{
    int idx = calls;

    (void)ctx;
    if (idx < 4)
        log_acc[idx] = *acc;
    calls++;
    captured = *acc;
    if (idx == fail_on_call)
        return -1;
    acc->data = handler_data;
    return handler_result;
}

/* An A64 data abort: IL set, as for every A64 one (and RES1 with ISV clear). */
static struct abort_snapshot snapshot(u32 fsc)
{
    return (struct abort_snapshot) {
        .esr = (0x24ULL << 26) | (1ULL << 25) | (1U << 24) | (2U << 22) |
               (3U << 16) | fsc,
        .far = 0x1080, .hpfar = 0x10, .elr = 0x8000,
    };
}

/* ISV=0 Data Abort: clear the syndrome markers, set WnR from the instruction
 * direction, and carry the faulting VA (FAR) separately from the IPA
 * (HPFAR[39:4] + FAR[11:0]). Valid translations preserve the page offset. */
static struct abort_snapshot insn_snapshot(u32 fsc, bool write, u64 ipa, u64 va)
{
    struct abort_snapshot fault = snapshot(fsc);

    fault.esr &= ~((1ULL << 24) | (1ULL << 6));
    if (write)
        fault.esr |= 1ULL << 6;
    fault.far = va;
    fault.hpfar = ((ipa >> 12) & 0xfffffffffULL) << 4;
    return fault;
}

static void rejected(struct abort_snapshot fault)
{
    struct arch_regs regs = { .x = { 1, 2, 3, 4 }, .elr_el2 = fault.elr };
    struct arch_regs before = regs;
    calls = 0;
    TEST_ASSERT(call_abort(&regs, &fault) != 0);
    TEST_ASSERT(calls == 0);
    TEST_ASSERT(memcmp(&regs, &before, sizeof(regs)) == 0);
}

/* Real assembler words (GAS, aarch64-none-linux-gnu 13.3). */
enum {
    INSN_STR_W0_X1_POST4   = 0xb8004420U,  /* str  w0, [x1], #4       */
    INSN_LDR_X4_X2_PRE8    = 0xf8408c44U,  /* ldr  x4, [x2, #8]!      */
    INSN_LDR_W5_X1_POST4   = 0xb8404425U,  /* ldr  w5, [x1], #4       */
    INSN_STR_W0_SP_PREM4   = 0xb81fcfe0U,  /* str  w0, [sp, #-4]!     */
    INSN_STP_W0_W1_PRE4    = 0x29808440U,  /* stp  w0, w1, [x2, #4]!  */
    INSN_LDP_W3_W4_POST8   = 0x28c11043U,  /* ldp  w3, w4, [x2], #8   */
    INSN_LDP_W3_W4_OFF4    = 0x29409043U,  /* ldp  w3, w4, [x2, #4]   */
    INSN_STP_W0_W1_OFFM4   = 0x293f8440U,  /* stp  w0, w1, [x2, #-4]  */
    INSN_LDPSW_X6_X7_POST8 = 0x68c11c46U,  /* ldpsw x6, x7, [x2], #8  */
    INSN_LDRSW_X4_PRE4     = 0xb8804c44U,  /* ldrsw x4, [x2, #4]!     */
    INSN_LDRSH_W4_POST2    = 0x78c02444U,  /* ldrsh w4, [x2], #2      */
    INSN_STR_WZR_X1_POST4  = 0xb800443fU,  /* str  wzr, [x1], #4      */
    INSN_LDR_XZR_X2_POST8  = 0xf840845fU,  /* ldr  xzr, [x2], #8      */
    INSN_LDP_X3_X4_PRE16   = 0xa9c11043U,  /* ldp  x3, x4, [x2, #16]! */
    INSN_STP_X0_X1_POST16  = 0xa8810440U,  /* stp  x0, x1, [x2], #16  */
    INSN_STRB_W0_X1_POST1  = 0x38001420U,  /* strb w0, [x1], #1       */
    INSN_LDRB_W5_X2_POST1  = 0x38401445U,  /* ldrb w5, [x2], #1       */
    INSN_STRH_W0_X1_POST2  = 0x78002420U,  /* strh w0, [x1], #2       */
    INSN_LDRH_W5_X2_POST2  = 0x78402445U,  /* ldrh w5, [x2], #2       */
    INSN_STR_X0_X1_POST8   = 0xf8008420U,  /* str  x0, [x1], #8       */
};

struct icase {
    const char *name;
    u32 insn;
    bool write;
    u64 ipa;        /* faulting IPA (dispatch address) */
    u64 va;         /* faulting VA (FAR; base register domain) */
    u64 base;
    u8 rn;          /* 31 = SP */
    u8 rt;
    u8 rt2;         /* single-register cases: 0 */
    u64 rtval;
    u64 rt2val;
    u64 data;       /* handler's load value */
    int ncalls;
    u64 a0, a1;
    u8 size;
    u64 d0, d1;     /* expected store data per element */
    u64 out_rt, out_rt2, out_base;
    bool check_rt, check_rt2;
};

static const struct icase icases[] = {
    { "isv0_post_store", INSN_STR_W0_X1_POST4, true, 0x1080, 0x1080, 0x1080, 1, 0, 0,
      0xaaaabbbb12345678ULL, 0, 0, 1, 0x1080, 0, 4, 0x12345678, 0,
      0xaaaabbbb12345678ULL, 0, 0x1084, true, false },
    { "isv0_pre_load", INSN_LDR_X4_X2_PRE8, false, 0x1008, 0x1008, 0x1000, 2, 4, 0,
      0, 0, 0x1122334455667788ULL, 1, 0x1008, 0, 8, 0, 0,
      0x1122334455667788ULL, 0, 0x1008, true, false },
    { "isv0_post_ldr_w", INSN_LDR_W5_X1_POST4, false, 0x1080, 0x1080, 0x1080, 1, 5, 0,
      0, 0, 0xdeadbeefcafebabeULL, 1, 0x1080, 0, 4, 0, 0,
      0xcafebabeULL, 0, 0x1084, true, false },
    { "isv0_sp_pre_store", INSN_STR_W0_SP_PREM4, true, 0x1080, 0x1080, 0x1084, 31, 0, 0,
      0xa5a5a5a5, 0, 0, 1, 0x1080, 0, 4, 0xa5a5a5a5, 0,
      0xa5a5a5a5, 0, 0x1080, true, false },
    { "isv0_pair_pre_store", INSN_STP_W0_W1_PRE4, true, 0x1080, 0x1080, 0x107c, 2, 0, 1,
      0x11111111, 0x22222222, 0, 2, 0x1080, 0x1084, 4,
      0x11111111, 0x22222222, 0x11111111, 0x22222222, 0x1080, true, true },
    { "isv0_pair_post_load", INSN_LDP_W3_W4_POST8, false, 0x1080, 0x1080, 0x1080, 2, 3, 4,
      0, 0, 0x55667788, 2, 0x1080, 0x1084, 4, 0, 0,
      0x55667788, 0x55667788, 0x1088, true, true },
    { "isv0_pair_offset_load", INSN_LDP_W3_W4_OFF4, false, 0x1080, 0x1080, 0x107c, 2, 3, 4,
      0, 0, 0x99aabbcc, 2, 0x1080, 0x1084, 4, 0, 0,
      0x99aabbcc, 0x99aabbcc, 0x107c, true, true },
    { "isv0_pair_offset_store", INSN_STP_W0_W1_OFFM4, true, 0x1080, 0x1080, 0x1084, 2, 0, 1,
      0x3333, 0x4444, 0, 2, 0x1080, 0x1084, 4,
      0x3333, 0x4444, 0x3333, 0x4444, 0x1084, true, true },
    { "isv0_ldpsw", INSN_LDPSW_X6_X7_POST8, false, 0x1080, 0x1080, 0x1080, 2, 6, 7,
      0, 0, 0x80000001, 2, 0x1080, 0x1084, 4, 0, 0,
      0xffffffff80000001ULL, 0xffffffff80000001ULL, 0x1088, true, true },
    { "isv0_ldrsw", INSN_LDRSW_X4_PRE4, false, 0x1084, 0x1084, 0x1080, 2, 4, 0,
      0, 0, 0x80000002, 1, 0x1084, 0, 4, 0, 0,
      0xffffffff80000002ULL, 0, 0x1084, true, false },
    { "isv0_ldrsh_wt", INSN_LDRSH_W4_POST2, false, 0x1080, 0x1080, 0x1080, 2, 4, 0,
      0, 0, 0x8003, 1, 0x1080, 0, 2, 0, 0,
      0xffff8003, 0, 0x1082, true, false },
    { "isv0_strb", INSN_STRB_W0_X1_POST1, true, 0x1080, 0x1080, 0x1080, 1, 0, 0,
      0x1234, 0, 0, 1, 0x1080, 0, 1, 0x34, 0,
      0x1234, 0, 0x1081, true, false },
    { "isv0_ldrb", INSN_LDRB_W5_X2_POST1, false, 0x1080, 0x1080, 0x1080, 2, 5, 0,
      0, 0, 0x1ff, 1, 0x1080, 0, 1, 0, 0,
      0xff, 0, 0x1081, true, false },
    { "isv0_strh", INSN_STRH_W0_X1_POST2, true, 0x1080, 0x1080, 0x1080, 1, 0, 0,
      0x5a5a1234, 0, 0, 1, 0x1080, 0, 2, 0x1234, 0,
      0x5a5a1234, 0, 0x1082, true, false },
    { "isv0_ldrh", INSN_LDRH_W5_X2_POST2, false, 0x1080, 0x1080, 0x1080, 2, 5, 0,
      0, 0, 0x1ffff, 1, 0x1080, 0, 2, 0, 0,
      0xffff, 0, 0x1082, true, false },
    { "isv0_str_zr", INSN_STR_WZR_X1_POST4, true, 0x1080, 0x1080, 0x1080, 1, 31, 0,
      0, 0, 0, 1, 0x1080, 0, 4, 0, 0,
      0, 0, 0x1084, false, false },
    { "isv0_ldr_zr", INSN_LDR_XZR_X2_POST8, false, 0x1080, 0x1080, 0x1080, 2, 31, 0,
      0, 0, 0x1234, 1, 0x1080, 0, 8, 0, 0,
      0, 0, 0x1088, false, false },
    { "isv0_pair64_pre_load", INSN_LDP_X3_X4_PRE16, false, 0x1080, 0x1080, 0x1070, 2, 3, 4,
      0, 0, 0x0102030405060708ULL, 2, 0x1080, 0x1088, 8, 0, 0,
      0x0102030405060708ULL, 0x0102030405060708ULL, 0x1080, true, true },
    { "isv0_pair64_post_store", INSN_STP_X0_X1_POST16, true, 0x1080, 0x1080, 0x1080, 2, 0, 1,
      0xaaaaaaaaaaaaaaaaULL, 0xbbbbbbbbbbbbbbbbULL, 0, 2, 0x1080, 0x1088, 8,
      0xaaaaaaaaaaaaaaaaULL, 0xbbbbbbbbbbbbbbbbULL,
      0xaaaaaaaaaaaaaaaaULL, 0xbbbbbbbbbbbbbbbbULL, 0x1090, true, true },

    /* Non-identity Stage-1 mappings: the GPR/FAR domain is a VA, the bus
     * domain is the IPA. A Linux-style ioremap VA must not leak to the bus,
     * and the writeback must stay in the VA domain. */
    { "isv0_post_store_va", INSN_STR_W0_X1_POST4, true,
      0x1080, 0xffff800000001080ULL, 0xffff800000001080ULL, 1, 0, 0,
      0x12345678, 0, 0, 1, 0x1080, 0, 4, 0x12345678, 0,
      0x12345678, 0, 0xffff800000001084ULL, true, false },
    { "isv0_pre_load_va", INSN_LDR_X4_X2_PRE8, false,
      0x1008, 0xffff800000001008ULL, 0xffff800000001000ULL, 2, 4, 0,
      0, 0, 0x1122334455667788ULL, 1, 0x1008, 0, 8, 0, 0,
      0x1122334455667788ULL, 0, 0xffff800000001008ULL, true, false },
    { "isv0_pair_post_load_va", INSN_LDP_W3_W4_POST8, false,
      0x1080, 0xffff800000001080ULL, 0xffff800000001080ULL, 2, 3, 4,
      0, 0, 0x55667788, 2, 0x1080, 0x1084, 4, 0, 0,
      0x55667788, 0x55667788, 0xffff800000001088ULL, true, true },
};

static void run_icase(const struct icase *c)
{
    struct abort_snapshot fault = insn_snapshot(7, c->write, c->ipa, c->va);
    struct arch_regs regs;
    int rc;

    memset(&regs, 0, sizeof(regs));
    regs.elr_el2 = fault.elr;
    regs.spsr_el2 = 0x3c5 | SPSR_EL2_SS;   /* EL1h: Rn=31 means SP_EL1; stepped */
    if (c->rn == 31)
        regs.sp_el1 = c->base;
    else
        regs.x[c->rn] = c->base;
    if (c->rt != 31)
        regs.x[c->rt] = c->rtval;
    if (c->ncalls == 2 && c->rt2 != 31)
        regs.x[c->rt2] = c->rt2val;

    fetched_insn = c->insn;
    fetch_ok = true;
    fetch_seen = false;
    handler_data = c->data;
    calls = 0;

    rc = call_abort(&regs, &fault);
    TEST_ASSERT(rc == 0);
    TEST_ASSERT(fetch_seen && fetched_va == fault.elr);
    TEST_ASSERT(calls == c->ncalls);
    TEST_ASSERT(log_acc[0].addr == c->a0);
    TEST_ASSERT(log_acc[0].size == c->size);
    TEST_ASSERT(log_acc[0].is_write == c->write);
    if (c->ncalls == 2) {
        TEST_ASSERT(log_acc[1].addr == c->a1);
        TEST_ASSERT(log_acc[1].size == c->size);
        TEST_ASSERT(log_acc[1].is_write == c->write);
    }
    if (c->write) {
        TEST_ASSERT(log_acc[0].data == c->d0);
        if (c->ncalls == 2)
            TEST_ASSERT(log_acc[1].data == c->d1);
    }
    if (c->check_rt)
        TEST_ASSERT(regs.x[c->rt] == c->out_rt);
    if (c->check_rt2)
        TEST_ASSERT(regs.x[c->rt2] == c->out_rt2);
    if (c->rn == 31)
        TEST_ASSERT(regs.sp_el1 == c->out_base);
    else
        TEST_ASSERT(regs.x[c->rn] == c->out_base);
    TEST_ASSERT(regs.elr_el2 == fault.elr + 4 && regs.spsr_el2 == 0x3c5ULL);
}

/* ISV=0 must fail closed: no bus call, no register or ELR change. */
static void rejected_insn(u32 insn, bool write, u64 ipa, u64 va, u64 base,
                          u8 rn, u64 spsr)
{
    struct abort_snapshot fault = insn_snapshot(7, write, ipa, va);
    struct arch_regs regs;
    struct arch_regs before;

    memset(&regs, 0, sizeof(regs));
    regs.elr_el2 = fault.elr;
    regs.spsr_el2 = spsr;
    if (rn == 31)
        regs.sp_el1 = base;
    else
        regs.x[rn] = base;
    before = regs;

    fetched_insn = insn;
    fetch_ok = true;
    fetch_seen = false;
    calls = 0;

    TEST_ASSERT(call_abort(&regs, &fault) != 0);
    TEST_ASSERT(calls == 0);
    TEST_ASSERT(memcmp(&regs, &before, sizeof(regs)) == 0);
}

static void test_isv0_success(void)
{
    for (unsigned i = 0; i < sizeof(icases) / sizeof(icases[0]); i++)
        run_icase(&icases[i]);

    /* the decoded access goes to the FAULTING VM's bus. The spy is
     * VM0's only; the same instruction from VM1 finds no device there and
     * fails closed (the decode path never forwards). */
    const struct icase *c = &icases[0];
    struct abort_snapshot fault = insn_snapshot(7, c->write, c->ipa, c->va);
    struct arch_regs regs;

    memset(&regs, 0, sizeof(regs));
    regs.elr_el2 = fault.elr;
    regs.spsr_el2 = 0x3c5;
    regs.x[c->rn] = c->base;
    fetched_insn = c->insn;
    fetch_ok = true;
    calls = 0;
    TEST_ASSERT(stopped_abort(&regs, &fault) && calls == 0);
}

static void test_isv0_rejects(void)
{
    /* FAR is the VA; a mismatch with the decoded first access VA (second
     * pair element, stale/wrong snapshot) is rejected before any bus call. */
    rejected_insn(INSN_STR_W0_X1_POST4, true, 0x1088, 0x1088, 0x1080, 1, 0x3c5);
    rejected_insn(INSN_LDP_W3_W4_POST8, false, 0x1084, 0x1084, 0x1080, 2, 0x3c5);
    rejected_insn(INSN_LDP_W3_W4_OFF4, false, 0x1084, 0x1084, 0x107c, 2, 0x3c5);

    /* Rn=31 outside EL1h: the frame has no SP_EL0, so fail closed instead of
     * writing SP_EL1. */
    rejected_insn(INSN_STR_W0_SP_PREM4, true, 0x1080, 0x1080, 0x1084, 31, 0x0);

    /* Access crosses a 4 KB stage-1 page: the second part's IPA is not
     * necessarily first->ipa + size. */
    rejected_insn(INSN_STR_X0_X1_POST8, true, 0x1ffc, 0x1ffc, 0x1ffc, 1, 0x3c5);

    /* Instruction fetch failed (AT S12E1R fault, execute-only page, ...). */
    {
        struct abort_snapshot fault = insn_snapshot(7, true, 0x1080, 0x1080);
        struct arch_regs regs;
        struct arch_regs before;

        memset(&regs, 0, sizeof(regs));
        regs.elr_el2 = fault.elr;
        regs.x[1] = 0x1080;
        before = regs;
        fetched_insn = INSN_STR_W0_X1_POST4;
        fetch_ok = false;
        fetch_seen = false;
        calls = 0;
        TEST_ASSERT(call_abort(&regs, &fault) != 0);
        TEST_ASSERT(fetch_seen);
        TEST_ASSERT(calls == 0);
        TEST_ASSERT(memcmp(&regs, &before, sizeof(regs)) == 0);
        fetch_ok = true;
    }

    /* Decode rejects: unsigned-offset LDR (ISV=1 form) and WnR contradiction. */
    rejected_insn(0xf9400440U, false, 0x1080, 0x1080, 0x1080, 1, 0x3c5);
    rejected_insn(INSN_STR_W0_X1_POST4, false, 0x1080, 0x1080, 0x1080, 1, 0x3c5);
    rejected_insn(INSN_LDR_X4_X2_PRE8, true, 0x1008, 0x1008, 0x1000, 2, 0x3c5);

    /* From AArch32 (an EL0 program, PSTATE.nRW set) the word at ELR is an
     * A32 or T32 one: A32 0xb8900422 is "ldmialt r0, {r1, r5, r10}", in A64
     * "ldrsw x2, [x1], #-256", whose FAR would match. Never decoded as A64. */
    rejected_insn(0xb8900422U, false, 0x1080, 0x1080, 0x1080, 1, 0x80000010);
    rejected_insn(INSN_LDR_W5_X1_POST4, false, 0x1080, 0x1080, 0x1080, 1, 0x30);   /* T32 */
}

/* A pair whose first element dispatched and second failed must not commit
 * Rt/Rt2 or the base, even though the device saw the first access. */
static void test_isv0_partial_pair(void)
{
    struct abort_snapshot fault = insn_snapshot(7, false, 0x1080, 0x1080);
    struct arch_regs regs;
    struct arch_regs before;

    memset(&regs, 0, sizeof(regs));
    regs.elr_el2 = fault.elr;
    regs.spsr_el2 = 0x3c5;
    regs.x[2] = 0x1080;
    before = regs;

    fetched_insn = INSN_LDP_W3_W4_POST8;
    fetch_ok = true;
    calls = 0;
    handler_data = 0x1234;
    fail_on_call = 1;

    TEST_ASSERT(call_abort(&regs, &fault) != 0);
    TEST_ASSERT(calls == 2);   /* the first element reached the device */
    TEST_ASSERT(memcmp(&regs, &before, sizeof(regs)) == 0);

    fail_on_call = -1;
}

static void test_forwarding(void)
{
    struct io_req_page *page = io_req_page_get(1);
    struct acrn_io_request *slot;
    struct acrn_mmio_request req = { .direction = ACRN_IOREQ_DIR_WRITE,
                                     .address = 0x20, .size = 4 };
    struct abort_snapshot fault = snapshot(7);
    struct arch_regs regs = { .x = { 1, 2, 3, 4 }, .elr_el2 = fault.elr };
    /* Unregistered IPA 0x09010000, inside the PL011 2 MB hole. */
    fault.hpfar = 0x90100ULL;
    fault.far = 0x09010000ULL;

    TEST_ASSERT(page != NULL);
    if (page == NULL)
        return;
    io_req_page_init(page);
    vm[1].id = 1;
    put_calls = 0;
    upcalls = 0;

    /* Guest, no region: publish, BLOCK_IO, unwind. The save belongs to the
     * scheduler's switch-away (a put here masked CNTV and could be
     * re-entered without a resume). */
    tvcpu = (struct vcpu){ .owner = &vm[1], .state = VCPU_RUNNING };
    if (!setjmp(io_blocked)) {
        (void)mmio_handle_data_abort(&tvcpu, &regs, &fault);
        TEST_ASSERT(0);   /* hv_restore must not return */
    }
    TEST_ASSERT(tvcpu.state == VCPU_BLOCKED_IO);
    TEST_ASSERT(tvcpu.io_wait.active);
    TEST_ASSERT(tvcpu.io_wait.rt == 3);
    TEST_ASSERT(!tvcpu.io_wait.is_write);
    TEST_ASSERT(tvcpu.arch.io_esr == fault.esr);   /* how far its completion steps */
    TEST_ASSERT(put_calls == 0);
    TEST_ASSERT(tvcpu.stats.mmio == 1);   /* forwarded MMIO counted */
    TEST_ASSERT(upcalls == 1);            /* Service VM told */
    slot = &page->slot[0];
    TEST_ASSERT(io_req_state(slot) == ACRN_IOREQ_STATE_PENDING);
    TEST_ASSERT(slot->reqs.mmio.address == 0x09010000ULL);
    TEST_ASSERT(slot->reqs.mmio.size == 4);
    TEST_ASSERT(slot->reqs.mmio.direction == ACRN_IOREQ_DIR_READ);
    io_req_release(slot);

    /* Service VM: never forwarded, never blocked. */
    put_calls = 0;
    TEST_ASSERT(call_abort(&regs, &fault) != 0);
    TEST_ASSERT(put_calls == 0);
    TEST_ASSERT(io_req_state(&page->slot[0]) == ACRN_IOREQ_STATE_FREE);

    /* Slot busy: publish fails, fail closed. */
    slot = io_req_publish(page, 0, &req, 0);
    TEST_ASSERT(slot != NULL);
    if (slot == NULL)
        return;
    put_calls = 0;
    TEST_ASSERT(call_abort_guest(&regs, &fault) != 0);
    TEST_ASSERT(put_calls == 0);
    TEST_ASSERT(upcalls == 1);            /* nothing published, no upcall */
    TEST_ASSERT(tvcpu.state == VCPU_RUNNING);
    TEST_ASSERT(!tvcpu.io_wait.active);
    io_req_release(slot);

    /* State CAS fails (another pCPU stopped it): release the slot, clear
     * the wait, and unwind as a stopped vCPU does -- no abort for it. */
    tvcpu = (struct vcpu){ .owner = &vm[1], .state = VCPU_OFF };
    if (!setjmp(io_blocked)) {
        (void)mmio_handle_data_abort(&tvcpu, &regs, &fault);
        TEST_ASSERT(0);   /* hv_restore must not return */
    }
    TEST_ASSERT(tvcpu.state == VCPU_OFF);
    TEST_ASSERT(!tvcpu.io_wait.active && tvcpu.stats.mmio == 0);
    TEST_ASSERT(upcalls == 1);            /* nothing to answer */
    TEST_ASSERT(io_req_state(&page->slot[0]) == ACRN_IOREQ_STATE_FREE);

    /* A 16-bit T32 access: its own ESR, IL clear, is kept for the step. */
    struct abort_snapshot t16 = fault;
    t16.esr &= ~ESR_EL2_IL;
    regs.spsr_el2 = 0x1F0ULL;
    tvcpu = (struct vcpu){ .owner = &vm[1], .state = VCPU_RUNNING };
    if (!setjmp(io_blocked)) {
        (void)mmio_handle_data_abort(&tvcpu, &regs, &t16);
        TEST_ASSERT(0);   /* hv_restore must not return */
    }
    TEST_ASSERT(tvcpu.state == VCPU_BLOCKED_IO && tvcpu.io_wait.active);
    TEST_ASSERT(tvcpu.arch.io_esr == t16.esr);
    io_req_release(&page->slot[0]);
}

/* Which unbacked accesses wait for a device model: all of a VM one
 * launched; a static VM's only inside the windows its config declares
 * (the DM's devices in its tree), whole; a real-time VM's never (its DM
 * serves no io_req). Any other fails closed: -1, the caller's external
 * abort, nothing published, no upcall, the vCPU still running. */
static void test_forward_windows(void)
{
    static const struct vm_config stat = { .arch.fwd_win = { { 0x09010000, 0x1000 } } };
    static const struct vm_config rt = { .load_order = VM_LOAD_POST_LAUNCHED, .rt = true };
    /* slot 0 unused, slot 1 up to the top of the address space */
    static const struct vm_config top = { .arch.fwd_win = { { 0, 0 }, { 0x2000000000, 0 - 0x2000000000ULL } } };
    static const struct { const struct vm_config *c; u64 ipa; bool fwd; } cases[] = {
        { &stat, 0x09010000ULL, true },
        { &stat, 0x09010ffcULL, true },             /* its last word */
        { &stat, 0x09010ffeULL, false },            /* across its end */
        { &stat, 0x09011000ULL, false },
        { &stat, 0x2000000000ULL, false },          /* nothing there */
        { &vm_configs[1], 0x2000000000ULL, true },  /* its DM answers all ones */
        { &rt, 0x09010000ULL, false },
        { &top, 0x2000000000ULL, true },            /* base + size wraps to 0 */
        { &top, 0x1ffffffffcULL, false },
    };
    struct io_req_page *page = io_req_page_get(1);

    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct abort_snapshot fault = snapshot(7);
        struct arch_regs regs = { .x = { 1, 2, 3, 4 }, .elr_el2 = fault.elr };
        volatile bool blocked = false;
        volatile int rc = 0;

        fault.hpfar = cases[i].ipa >> 8;
        fault.far = cases[i].ipa;
        io_req_page_init(page);
        vm[1].config = cases[i].c;
        upcalls = 0;
        tvcpu = (struct vcpu){ .owner = &vm[1], .state = VCPU_RUNNING };
        if (!setjmp(io_blocked))
            rc = mmio_handle_data_abort(&tvcpu, &regs, &fault);
        else
            blocked = true;
        TEST_ASSERT(blocked == cases[i].fwd);
        TEST_ASSERT(upcalls == (cases[i].fwd ? 1 : 0));
        if (cases[i].fwd) {
            TEST_ASSERT(tvcpu.state == VCPU_BLOCKED_IO && tvcpu.io_wait.active);
            TEST_ASSERT(page->slot[0].reqs.mmio.address == cases[i].ipa);
        } else {
            TEST_ASSERT(rc == -1 && tvcpu.state == VCPU_RUNNING && !tvcpu.io_wait.active);
            TEST_ASSERT(io_req_state(&page->slot[0]) == ACRN_IOREQ_STATE_FREE);
            TEST_ASSERT(tvcpu.stats.mmio == 0 && regs.elr_el2 == fault.elr);
        }
    }
    io_req_page_init(page);
    vm[1].config = &vm_configs[1];
}

/* An access carries its own width, as KVM's kvm_handle_mmio_return and
 * vcpu_data_guest_to_host do it: a load cuts the device's (or the DM's)
 * value to the access, sign-extends it for LDRS* (ESR SSE) and keeps 32
 * bits for a W register (SF clear); a store gives the device and the DM
 * only the access's bytes of its register. One rule on the three load
 * paths -- ISV=1 at a device, ISV=0 decoded, a forwarded load's completion
 * -- and on the store paths. */
struct wcase {
    u8 sas;             /* ESR SAS: 1 << sas bytes */
    bool sse, sf;
    u64 raw, want;      /* the device's value, the register's */
    u32 isv0;           /* the same load as a writeback form, into x4 from [x2] */
};

static const struct wcase wcases[] = {
    { 0, false, false, 0xffffffffffffff80ULL, 0x80, 0x38401444U },            /* ldrb  w4 */
    { 0, true,  false, 0xffffffffffffff80ULL, 0xffffff80ULL, 0x38c01444U },   /* ldrsb w4 */
    { 0, true,  true,  0xffffffffffffff80ULL, 0xffffffffffffff80ULL, 0x38801444U }, /* ldrsb x4 */
    { 0, true,  true,  0xab7fULL, 0x7fULL, 0x38801444U },
    { 1, false, false, 0x12348180ULL, 0x8180ULL, 0x78402444U },               /* ldrh  w4 */
    { 1, true,  false, 0x12348180ULL, 0xffff8180ULL, 0x78c02444U },           /* ldrsh w4 */
    { 1, true,  true,  0x12348180ULL, 0xffffffffffff8180ULL, 0x78802444U },   /* ldrsh x4 */
    { 2, false, false, 0xdeadbeef80000001ULL, 0x80000001ULL, 0xb8404444U },   /* ldr   w4 */
    { 2, true,  true,  0xdeadbeef80000001ULL, 0xffffffff80000001ULL, 0xb8804444U }, /* ldrsw x4 */
    { 3, false, true,  0x8000000000000001ULL, 0x8000000000000001ULL, 0xf8408444U }, /* ldr x4 */
};

/* an ISV=1 data abort on IPA 0x1080 (VM0's spy) or 0x09010000 (nothing:
 * forwarded) */
static struct abort_snapshot isv1_fault(u8 sas, bool sse, bool sf, u8 srt, bool wr, bool fwd)
{
    struct abort_snapshot f = snapshot(7);

    f.esr = (0x24ULL << 26) | ESR_EL2_IL | (1ULL << 24) | ((u64)sas << 22) |
            ((u64)sse << 21) | ((u64)srt << 16) | ((u64)sf << 15) | ((u64)wr << 6) | 7U;
    if (fwd) {
        f.hpfar = 0x90100ULL;
        f.far = 0x09010000ULL;
    }
    return f;
}

/* VM1's forwarded access: blocked with its request published, the frame
 * the completion will see in tvcpu.regs. */
static struct acrn_io_request *forward(struct arch_regs *regs, const struct abort_snapshot *f)
{
    struct io_req_page *page = io_req_page_get(1);

    io_req_page_init(page);
    tvcpu = (struct vcpu){ .owner = &vm[1], .state = VCPU_RUNNING };
    if (!setjmp(io_blocked)) {
        (void)mmio_handle_data_abort(&tvcpu, regs, f);
        TEST_ASSERT(0);   /* hv_restore must not return */
    }
    tvcpu.regs = *regs;
    TEST_ASSERT(tvcpu.state == VCPU_BLOCKED_IO && tvcpu.io_wait.active);
    return &page->slot[0];
}

static void test_access_width(void)
{
    for (u32 i = 0; i < sizeof(wcases) / sizeof(wcases[0]); i++) {
        const struct wcase *c = &wcases[i];
        struct abort_snapshot f = isv1_fault(c->sas, c->sse, c->sf, 4, false, false);
        struct arch_regs regs = { .x = { [4] = 0x5555 }, .elr_el2 = f.elr, .spsr_el2 = 0x3c5ULL };

        /* ISV=1, at a device */
        handler_data = c->raw;
        calls = 0;
        TEST_ASSERT(call_abort(&regs, &f) == 0 && calls == 1);
        TEST_ASSERT(captured.size == (1U << c->sas) && regs.x[4] == c->want);

        /* ISV=0, decoded */
        f = insn_snapshot(7, false, 0x1080, 0x1080);
        regs = (struct arch_regs){ .x = { [2] = 0x1080, [4] = 0x5555 }, .elr_el2 = f.elr,
                                   .spsr_el2 = 0x3c5ULL };
        fetched_insn = c->isv0;
        fetch_ok = true;
        TEST_ASSERT(call_abort(&regs, &f) == 0);
        TEST_ASSERT(captured.size == (1U << c->sas) && regs.x[4] == c->want);

        /* forwarded: the DM's answer through the completion */
        f = isv1_fault(c->sas, c->sse, c->sf, 4, false, true);
        regs = (struct arch_regs){ .x = { [4] = 0x5555 }, .elr_el2 = f.elr, .spsr_el2 = 0x3c5ULL };
        struct acrn_io_request *slot = forward(&regs, &f);

        TEST_ASSERT(slot->reqs.mmio.size == (1U << c->sas));
        vcpu_arch_io_complete(&tvcpu, c->raw);
        TEST_ASSERT(tvcpu.regs.x[4] == c->want && tvcpu.regs.elr_el2 == f.elr + 4);
        TEST_ASSERT(!tvcpu.io_wait.active);
        io_req_release(slot);
    }

    /* stores: the access's bytes of x1, at a device, decoded and forwarded */
    static const u32 stores[4] = { 0x38000401U, 0x78000401U, 0xb8000401U, 0xf8000401U };
    const u64 x1 = 0xaaaabbbbccccddeeULL;

    for (u8 sas = 0; sas < 4; sas++) {
        u64 want = sas == 3U ? x1 : x1 & ((1ULL << (8U << sas)) - 1U);
        struct abort_snapshot f = isv1_fault(sas, false, false, 1, true, false);
        struct arch_regs regs = { .x = { [0] = 0x1080, [1] = x1 }, .elr_el2 = f.elr,
                                  .spsr_el2 = 0x3c5ULL };

        TEST_ASSERT(call_abort(&regs, &f) == 0);
        TEST_ASSERT(captured.is_write && captured.data == want && regs.x[1] == x1);

        f = insn_snapshot(7, true, 0x1080, 0x1080);   /* strb/strh/str w1/str x1, [x0], #0 */
        fetched_insn = stores[sas];
        fetch_ok = true;
        TEST_ASSERT(call_abort(&regs, &f) == 0);
        TEST_ASSERT(captured.is_write && captured.size == (1U << sas) && captured.data == want);

        f = isv1_fault(sas, false, false, 1, true, true);
        regs = (struct arch_regs){ .x = { [1] = x1 }, .elr_el2 = f.elr, .spsr_el2 = 0x3c5ULL };
        struct acrn_io_request *slot = forward(&regs, &f);

        TEST_ASSERT(slot->reqs.mmio.direction == ACRN_IOREQ_DIR_WRITE &&
                    slot->reqs.mmio.value == want);
        vcpu_arch_io_complete(&tvcpu, 0x1234);        /* a write's answer is not a value */
        TEST_ASSERT(tvcpu.regs.x[1] == x1 && tvcpu.regs.elr_el2 == f.elr + 4);
        io_req_release(slot);
    }

    /* the completion steps as the access was: a 16-bit T32 ldrh in an ITE
     * EQ block (IL clear): 2 bytes, ITSTATE 0x0C -> 0x18, SF clear */
    struct abort_snapshot f = isv1_fault(1, false, false, 4, false, true);
    f.esr &= ~ESR_EL2_IL;
    struct arch_regs regs = { .elr_el2 = f.elr, .spsr_el2 = 0x1F0ULL | (0x03ULL << 10) };
    struct acrn_io_request *slot = forward(&regs, &f);

    vcpu_arch_io_complete(&tvcpu, 0xffff8180ULL);
    TEST_ASSERT(tvcpu.regs.x[4] == 0x8180ULL && tvcpu.regs.elr_el2 == f.elr + 2);
    TEST_ASSERT(tvcpu.regs.spsr_el2 == (0x1F0ULL | (0x06ULL << 10)) && !tvcpu.io_wait.active);
    /* answered twice (a stale DONE): the second changes nothing */
    vcpu_arch_io_complete(&tvcpu, 0x1ULL);
    TEST_ASSERT(tvcpu.regs.x[4] == 0x8180ULL && tvcpu.regs.elr_el2 == f.elr + 2);
    io_req_release(slot);

    /* a load into XZR (SRT 31) writes no register: x[31] would be SP_EL1 */
    f = isv1_fault(3, false, true, 31, false, true);
    regs = (struct arch_regs){ .sp_el1 = 0x5000, .elr_el2 = f.elr, .spsr_el2 = 0x3c5ULL };
    slot = forward(&regs, &f);
    vcpu_arch_io_complete(&tvcpu, 0x1234ULL);
    TEST_ASSERT(tvcpu.regs.sp_el1 == 0x5000 && tvcpu.regs.elr_el2 == f.elr + 4);
    io_req_release(slot);
}

/* An exception into the guest's EL1 (guest_exc_vector / guest_exc_pstate,
 * used to inject UNDEF): every mode, and the PSTATE bits kept, set and
 * cleared, against KVM's enter_exception64. */
static void test_guest_exc(void)
{
    const u64 span = 1ULL << 23, dssbs = 1ULL << 44;

    for (u64 m = 0; m < 32ULL; m++) {
        u64 want = (m == 5ULL) ? 0x200ULL : (m == 4ULL) ? 0x000ULL :
                   ((m & 0x10ULL) != 0ULL) ? 0x600ULL : 0x400ULL;
        TEST_ASSERT(guest_exc_vector(0xF00003C0ULL | m) == want);
    }
    /* NZCV, DIT, PAN kept; SS, IL, UAO, SSBS, BTYPE, mode, DAIF rebuilt */
    const u64 all = 0xF1F03FFFULL | (1ULL << 21) | (1ULL << 20) | (1ULL << 23);
    TEST_ASSERT(guest_exc_pstate(all, span) ==
                (0xF0000000ULL | (1ULL << 24) | (1ULL << 22) | 0x3C5ULL));
    /* EL1h, DAIF masked from a bare PSTATE */
    TEST_ASSERT(guest_exc_pstate(0, span) == 0x3C5ULL);
    /* SPAN clear sets PAN; DSSBS sets SSBS */
    TEST_ASSERT(guest_exc_pstate(0, 0) == ((1ULL << 22) | 0x3C5ULL));
    TEST_ASSERT(guest_exc_pstate(0, span | dssbs) == ((1ULL << 12) | 0x3C5ULL));
    TEST_ASSERT(guest_exc_pstate(SPSR_EL2_SS | 0x4ULL, span) == 0x3C5ULL);
}

/* Past a trapped or emulated instruction, as KVM's kvm_skip_instr32: an
 * A64 or A32 one is 4 bytes, a T32 one 2 or 4 by the syndrome's IL; in a
 * T32 IT block ITSTATE (PSTATE[26:25] IT[1:0], [15:10] IT[7:2]) advances,
 * and clears after the block's last instruction. SS cleared as before, and
 * an A64 one's BTYPE, as KVM's kvm_skip_instr. */
static void test_guest_skip(void)
{
    const u64 il = 1ULL << 25, a32 = 0x1D0ULL, t32 = 0x1F0ULL;   /* usr, AIF masked */
    struct arch_regs r = { .elr_el2 = 0x8000 };

    /* A64: 4 whatever PSTATE[26:25] and [15:10] hold: TCO and SSBS stay,
     * BTYPE is 0 after any instruction but an indirect branch */
    r.spsr_el2 = 0x3C5ULL | (1ULL << 25) | (7ULL << 10) | SPSR_EL2_SS;
    guest_skip_insn(&r, il);
    TEST_ASSERT(r.elr_el2 == 0x8004 && r.spsr_el2 == (0x3C5ULL | (1ULL << 25) | (1ULL << 12)));
    guest_skip_insn(&r, 0);                     /* only T32 reads IL */
    TEST_ASSERT(r.elr_el2 == 0x8008 && r.spsr_el2 == (0x3C5ULL | (1ULL << 25) | (1ULL << 12)));
    r = (struct arch_regs){ .elr_el2 = 0x8000, .spsr_el2 = a32 | SPSR_EL2_SS };
    guest_skip_insn(&r, il);
    TEST_ASSERT(r.elr_el2 == 0x8004 && r.spsr_el2 == a32);
    r = (struct arch_regs){ .elr_el2 = 0x8000, .spsr_el2 = t32 };
    guest_skip_insn(&r, 0);                     /* a 16-bit T32 one */
    TEST_ASSERT(r.elr_el2 == 0x8002 && r.spsr_el2 == t32);
    guest_skip_insn(&r, il);                    /* a 32-bit T32 one */
    TEST_ASSERT(r.elr_el2 == 0x8006 && r.spsr_el2 == t32);

    /* ITE EQ: IT 0x0C, then 0x18 (the else slot, NE), then out of the block */
    r = (struct arch_regs){ .elr_el2 = 0x8000, .spsr_el2 = t32 | (0x03ULL << 10) };
    guest_skip_insn(&r, 0);
    TEST_ASSERT(r.elr_el2 == 0x8002 && r.spsr_el2 == (t32 | (0x06ULL << 10)));
    guest_skip_insn(&r, il);
    TEST_ASSERT(r.elr_el2 == 0x8006 && r.spsr_el2 == t32);
    /* ITE GT: IT 0xCC -> 0xD8 (LE), the base condition IT[7:5] kept */
    r = (struct arch_regs){ .elr_el2 = 0x8000, .spsr_el2 = t32 | (0x33ULL << 10) };
    guest_skip_insn(&r, 0);
    TEST_ASSERT(r.spsr_el2 == (t32 | (0x36ULL << 10)));
    /* ITTTT EQ: IT 0x01 -> 0x02, IT[1:0] moving from bit 25 to bit 26 */
    r = (struct arch_regs){ .elr_el2 = 0x8000, .spsr_el2 = t32 | (1ULL << 25) | 0xF0000000ULL };
    guest_skip_insn(&r, 0);
    TEST_ASSERT(r.spsr_el2 == (t32 | (1ULL << 26) | 0xF0000000ULL));
    /* IT 0x06 -> 0x0C: IT[1] (bit 26) clears */
    r = (struct arch_regs){ .elr_el2 = 0x8000, .spsr_el2 = t32 | (1ULL << 26) | (0x01ULL << 10) };
    guest_skip_insn(&r, 0);
    TEST_ASSERT(r.spsr_el2 == (t32 | (0x03ULL << 10)));
    /* IT 0x14 -> 0x08: IT[4] is the slot's, not the base condition's */
    r = (struct arch_regs){ .elr_el2 = 0x8000, .spsr_el2 = t32 | (0x05ULL << 10) };
    guest_skip_insn(&r, 0);
    TEST_ASSERT(r.spsr_el2 == (t32 | (0x02ULL << 10)));
}

static bool cond_holds(u32 cond, u32 nzcv)
{
    bool n = nzcv & 8U, z = nzcv & 4U, c = nzcv & 2U, v = nzcv & 1U, r;

    switch (cond >> 1) {
    case 0: r = z; break;
    case 1: r = c; break;
    case 2: r = n; break;
    case 3: r = v; break;
    case 4: r = c && !z; break;
    case 5: r = n == v; break;
    case 6: r = !z && n == v; break;
    default: return true;                       /* AL */
    }
    return (cond & 1U) != 0U ? !r : r;
}

/* Whether a trapped AArch32 instruction passed its condition, as KVM's
 * kvm_condition_valid32: a CP14/CP15/CP10 access (EC 0x03-0x06, 0x08, 0x0C)
 * by ESR CV/COND, else (CV clear, T32) by the IT block's condition; anything
 * else (WFx, an abort, an A64 exit) is taken as passed. */
static void test_guest_cond(void)
{
    const u64 cv = 1ULL << 24, t32 = 0x1F0ULL;
    const u32 ecs[] = { 0x03, 0x04, 0x05, 0x06, 0x08, 0x0C };

    for (u32 e = 0; e < sizeof(ecs) / sizeof(ecs[0]); e++)
        for (u32 cond = 0; cond < 15U; cond++)   /* 0xF: not reported */
            for (u32 nzcv = 0; nzcv < 16U; nzcv++) {
                u64 esr = ((u64)ecs[e] << 26) | (1ULL << 25) | cv | ((u64)cond << 20);

                TEST_ASSERT(guest_cond_pass(esr, 0x1D0ULL | ((u64)nzcv << 28)) ==
                            cond_holds(cond, nzcv));
            }
    /* CV clear, T32 in an IT block: IT[7:4] the condition (0x18: NE) */
    const u64 cp14 = (0x05ULL << 26) | (1ULL << 25);
    TEST_ASSERT(!guest_cond_pass(cp14, t32 | (0x06ULL << 10) | (4ULL << 28)));  /* Z */
    TEST_ASSERT(guest_cond_pass(cp14, t32 | (0x06ULL << 10)));
    TEST_ASSERT(guest_cond_pass(cp14, t32 | (4ULL << 28)));                     /* no IT */
    TEST_ASSERT(guest_cond_pass(cp14, t32));               /* no IT: COND 0 is no EQ */
    /* COND 0xF, which no CPU should report: refused, as KVM's cc_map */
    for (u32 nzcv = 0; nzcv < 16U; nzcv++)
        TEST_ASSERT(!guest_cond_pass(cp14 | cv | (0xFULL << 20), 0x1D0ULL | ((u64)nzcv << 28)));
    /* not a conditional class: the ISS bits there are something else */
    TEST_ASSERT(guest_cond_pass((0x01ULL << 26) | cv | (0x0ULL << 20), 0x1D0ULL));
    TEST_ASSERT(guest_cond_pass((0x24ULL << 26) | cv | (0x1ULL << 20), 0x1D0ULL | (4ULL << 28)));
    TEST_ASSERT(guest_cond_pass((0x18ULL << 26) | cv | (0x1ULL << 20), 0x3C5ULL | (4ULL << 28)));
}

/* A Stage-2 abort nothing backs reaches the guest as a synchronous external
 * abort (DFSC/IFSC 0x10), as KVM's inject_abt64: EC by the abort and the mode it
 * came from, IL as trapped; WnR kept for a data access (unknown on a walk);
 * every other ISS field (ISV, SAS, SRT, CM, S1PTW, EA, the stage-2 FSC) cleared. */
static void test_guest_sea(void)
{
    const u64 il = 1ULL << 25, wnr = 1ULL << 6, s1ptw = 1ULL << 7;
    const u64 dabt = (0x24ULL << 26) | il | (1ULL << 24) | (3ULL << 22) | (5ULL << 16);

    for (u64 m = 0; m < 32ULL; m++) {
        u64 cur = (m == 4ULL || m == 5ULL) ? 1ULL : 0ULL;   /* EL1t/EL1h, else EL0 */

        TEST_ASSERT(guest_sea_esr(dabt | 0x06ULL, m) == (((0x24ULL | cur) << 26) | il | 0x10ULL));
        TEST_ASSERT(guest_sea_esr((0x20ULL << 26) | il | 0x07ULL, m) ==
                    (((0x20ULL | cur) << 26) | il | 0x10ULL));
    }
    /* a write: WnR kept; permission, access-flag and translation alike */
    TEST_ASSERT(guest_sea_esr(dabt | wnr | 0x0fULL, 0x3C5ULL) == 0x96000050ULL);
    TEST_ASSERT(guest_sea_esr(dabt | wnr | 0x0bULL, 0x0ULL) == 0x92000050ULL);
    /* the stage-1 walk's read of a table: WnR, S1PTW, EA and CM dropped */
    TEST_ASSERT(guest_sea_esr(dabt | wnr | s1ptw | (1ULL << 9) | (1ULL << 8) | 0x05ULL,
                              0x3C5ULL) == 0x96000010ULL);
    /* IL as trapped (a 16-bit T32 access from AArch32 EL0) */
    TEST_ASSERT(guest_sea_esr((0x24ULL << 26) | 0x06ULL, 0x10ULL) == 0x90000010ULL);
    /* an instruction abort has no WnR */
    TEST_ASSERT(guest_sea_esr((0x20ULL << 26) | il | wnr | 0x06ULL, 0x5ULL) == 0x86000010ULL);

    /* the guest's vector table itself cannot be fetched: injecting again would
     * re-enter the same fault for good, so that one parks */
    const u64 vbar = 0x40210800ULL, iabt = (0x20ULL << 26) | il | 0x06ULL;

    TEST_ASSERT(guest_sea_loops(iabt, vbar + 0x200ULL, vbar));
    TEST_ASSERT(guest_sea_loops(iabt, vbar, vbar));
    TEST_ASSERT(guest_sea_loops(iabt, vbar + 0x7fcULL, vbar));
    TEST_ASSERT(!guest_sea_loops(iabt, vbar + 0x800ULL, vbar));
    TEST_ASSERT(!guest_sea_loops(iabt, vbar - 4ULL, vbar));
    TEST_ASSERT(!guest_sea_loops(dabt | 0x06ULL, vbar + 0x200ULL, vbar));   /* a load from it */
    /* the stage-1 walk to the vector parks too; a fetch elsewhere on a walk does not */
    TEST_ASSERT(guest_sea_loops(iabt | s1ptw, vbar + 0x400ULL, vbar));
    TEST_ASSERT(!guest_sea_loops(iabt | s1ptw, vbar + 0x1000ULL, vbar));
    /* VBAR_EL1[10:0] are RES0: the table starts at the aligned base */
    TEST_ASSERT(guest_sea_loops(iabt, vbar + 0x10ULL, vbar | 0x100ULL));
    TEST_ASSERT(!guest_sea_loops(iabt, vbar + 0x800ULL, vbar | 0x7ffULL));
    /* at the top of the address space, no wrap into the table */
    TEST_ASSERT(guest_sea_loops(iabt, ~0ULL - 3ULL, ~0x7ffULL));
    TEST_ASSERT(!guest_sea_loops(iabt, 0ULL, ~0x7ffULL));
}

/* A VM's fault reports: the first 8 print, then one in 1024 (a count
 * wrapping to 0 prints too), on two counts -- the faults its guest is
 * given an abort for, and the parking ones -- that leave each other alone. */
static void test_report_throttle(void)
{
    struct vm *m = &vm[1];

    m->fault_reports = 0;
    m->fault_parks = 0;
    for (u32 n = 1; n <= 8U; n++)
        TEST_ASSERT(abort_report_prints(m, true) && m->fault_reports == n);
    TEST_ASSERT(!abort_report_prints(m, true) && m->fault_reports == 9U);
    for (u32 n = 1; n <= 8U; n++)                   /* the other kind still prints */
        TEST_ASSERT(abort_report_prints(m, false) && m->fault_parks == n);
    TEST_ASSERT(!abort_report_prints(m, false) && m->fault_reports == 9U && m->fault_parks == 9U);
    TEST_ASSERT(vm[0].fault_reports == 0U && vm[0].fault_parks == 0U);   /* another VM's own */
    TEST_ASSERT(abort_report_prints(&vm[0], true) && abort_report_prints(&vm[0], false));
    while (m->fault_reports < 1023U)
        TEST_ASSERT(!abort_report_prints(m, true));
    TEST_ASSERT(abort_report_prints(m, true) && m->fault_reports == 1024U);
    TEST_ASSERT(!abort_report_prints(m, true) && m->fault_parks == 9U);
    m->fault_parks = ~0U;
    TEST_ASSERT(abort_report_prints(m, false) && m->fault_parks == 0U);
    m->fault_reports = 0;
    m->fault_parks = 0;
    vm[0].fault_reports = 0;
    vm[0].fault_parks = 0;
}

/* A cache maintenance op (CM) at an IPA nothing maps, or on a read-only
 * page, is skipped, as KVM does: ELR past the A64 instruction, single-step's
 * pending bit cleared, no device called, the registers otherwise untouched,
 * handled. A CM on a stage-1 walk, on an access-flag fault, past the IPA
 * space or from an instruction abort is not. */
static void test_cmo_skip(void)
{
    const u64 cm = 1ULL << 8;
    struct abort_snapshot fault = insn_snapshot(7, false, 0x9000, 0x9000);
    struct arch_regs regs = { .x = { 1, 2, 3 }, .elr_el2 = fault.elr, .spsr_el2 = SPSR_EL2_SS | 0x5ULL };
    struct arch_regs before = regs;

    fault.esr |= cm | (1ULL << 25);
    calls = 0;
    TEST_ASSERT(abort_classify(&fault).cmo_skip && !abort_classify(&fault).mmio_allowed);
    TEST_ASSERT(call_abort(&regs, &fault) == 0 && calls == 0);
    TEST_ASSERT(regs.elr_el2 == fault.elr + 4ULL && regs.spsr_el2 == 0x5ULL);
    regs.elr_el2 = before.elr_el2;
    regs.spsr_el2 = before.spsr_el2;
    TEST_ASSERT(memcmp(&regs, &before, sizeof(regs)) == 0);
    fault = snapshot(7); fault.esr |= cm; fault.hpfar = 0x90;
    TEST_ASSERT(abort_classify(&fault).cmo_skip);   /* ISV as trapped: still a CM */
    for (u32 fsc = 0x0d; fsc <= 0x0f; fsc++) {      /* a read-only page, any level */
        fault = snapshot(fsc); fault.esr |= cm | (1ULL << 6);
        regs = before;
        TEST_ASSERT(call_abort(&regs, &fault) == 0 && regs.elr_el2 == fault.elr + 4ULL);
    }
    fault = snapshot(7); fault.esr |= cm | (1ULL << 7); rejected(fault);
    fault = snapshot(0xf); fault.esr |= cm | (1ULL << 7); rejected(fault);
    fault = snapshot(0xb); fault.esr |= cm; rejected(fault);            /* access flag: mapped */
    fault = snapshot(0x10); fault.esr |= cm; rejected(fault);           /* an external abort */
    fault = snapshot(7); fault.esr |= cm; fault.hpfar |= 1ULL << 39; rejected(fault);
    fault = snapshot(7); fault.esr = (fault.esr & ~(0x3fULL << 26)) | (0x20ULL << 26) | cm; rejected(fault);
}

int main(void)
{
    test_guest_exc();
    test_guest_sea();
    test_guest_skip();
    test_guest_cond();
    test_report_throttle();
    test_cmo_skip();
    io_req_pages_init(2);
    vm[0].id = 0;
    vm[0].config = &vm_configs[0];
    vm[1].id = 1;
    vm[1].config = &vm_configs[1];
    TEST_ASSERT(mmio_bus_register(&vm[0], 0x1000, 0x1000, spy, NULL) == 0);
    /* 陈旧 HPFAR 指向真实注册的 spy；旧 ISV-only 路径会 dispatch 并改寄存器。 */
    rejected(snapshot(0x0f));

    struct abort_snapshot fault = snapshot(0x07);
    /* SS set (the guest stepping the access): cleared with the step past
     * it, every other SPSR bit kept. */
    struct arch_regs regs = { .elr_el2 = fault.elr, .spsr_el2 = 0x3c5ULL | SPSR_EL2_SS };
    calls = 0;
    TEST_ASSERT(call_abort(&regs, &fault) == 0);
    TEST_ASSERT(calls == 1 && captured.addr == 0x1080);
    TEST_ASSERT(captured.size == 4 && !captured.is_write);
    TEST_ASSERT(regs.x[3] == 0xabcdef && regs.elr_el2 == fault.elr + 4);
    TEST_ASSERT(regs.spsr_el2 == 0x3c5ULL);
    /* the same load as a 16-bit T32 one (IL clear): 2 bytes */
    struct abort_snapshot t16 = fault;
    t16.esr &= ~ESR_EL2_IL;
    regs = (struct arch_regs){ .elr_el2 = fault.elr, .spsr_el2 = 0x1F0ULL };
    TEST_ASSERT(call_abort(&regs, &t16) == 0);
    TEST_ASSERT(regs.x[3] == 0xabcdef && regs.elr_el2 == fault.elr + 2);
    TEST_ASSERT(regs.spsr_el2 == 0x1F0ULL);
    /* 同一地址从 VM1 触发，走的是 VM1 自己的总线——spy 只在 VM0 上，
     * 不能被调到（vCPU 已停：转发退出，不阻塞）。 */
    calls = 0;
    regs = (struct arch_regs){ .elr_el2 = fault.elr };
    TEST_ASSERT(stopped_abort(&regs, &fault) && calls == 0);
    /* 所有 FSC 精确白名单；FnV 在这些类别不是通用无效位。 */
    for (u32 fsc = 0; fsc < 64; fsc++) {
        fault = snapshot(fsc);
        if (fsc < 4 || fsc > 7)
            rejected(fault);
        struct abort_info info = abort_classify(&fault);
        TEST_ASSERT(info.mmio_allowed == (fsc >= 4 && fsc <= 7));
        TEST_ASSERT(info.ipa_valid == ((fsc >= 4 && fsc <= 7) ||
                                      (fsc >= 9 && fsc <= 11)));
        TEST_ASSERT(info.far_valid == ((fsc >= 4 && fsc <= 7) ||
                                      (fsc >= 9 && fsc <= 11) ||
                                      (fsc >= 12 && fsc <= 16)));
        /* the guest gets an abort for translation, permission and address
         * size, level 0 included; an external abort (on the walk too), TLB
         * conflict, access flag, alignment, an unsupported atomic and the
         * rest park */
        bool sea = fsc <= 7 || (fsc >= 12 && fsc <= 15);
        TEST_ASSERT(info.guest_sea == sea);
        fault.esr = (fault.esr & ~(0x3fULL << 26)) | (0x20ULL << 26);
        TEST_ASSERT(abort_classify(&fault).guest_sea == sea);           /* a fetch alike */
    }
    fault = snapshot(7); fault.esr |= 1U << 7;      /* stage-2 translation on the stage-1 walk */
    TEST_ASSERT(abort_classify(&fault).guest_sea);
    /* an IPA past the 39-bit input size faults at level 0 (a gate's
     * 0x8000000000: esr 0x93810004): an abort, never MMIO, nor a skipped
     * CMO -- KVM gives the guest an abort there too */
    fault = snapshot(4); fault.hpfar = 0x8000000000ULL >> 8; fault.far = 0;
    TEST_ASSERT(abort_classify(&fault).guest_sea && !abort_classify(&fault).ipa_valid);
    TEST_ASSERT(strcmp(abort_classify(&fault).class_name, "translation") == 0);
    rejected(fault);
    fault.esr |= 1ULL << 8;
    TEST_ASSERT(!abort_classify(&fault).cmo_skip && abort_classify(&fault).guest_sea);
    rejected(fault);
    for (u32 fsc = 0x10; fsc <= 0x17; fsc++)        /* external abort, on a walk at any level */
        TEST_ASSERT(!abort_classify(&(struct abort_snapshot){ .esr = snapshot(fsc).esr }).guest_sea);
    for (u32 fsc = 0x21; fsc <= 0x35; fsc++)        /* alignment, TLB conflict, atomics, IMPDEF */
        TEST_ASSERT(!abort_classify(&(struct abort_snapshot){ .esr = snapshot(fsc).esr }).guest_sea);
    fault = snapshot(7); fault.esr |= 1U << 7; rejected(fault);
    TEST_ASSERT(!abort_classify(&fault).ipa_valid);
    fault = snapshot(7); fault.esr &= ~(1U << 24); rejected(fault);
    fault = snapshot(7); fault.hpfar |= 1ULL << 31; rejected(fault);
    fault = snapshot(7); fault.hpfar |= 1ULL << 39; rejected(fault);
    fault = snapshot(7); fault.hpfar |= 1ULL << 40; rejected(fault);
    for (u32 fsc = 5; fsc <= 15; fsc++) {
        fault = snapshot(fsc); fault.esr &= ~(0x3fULL << 26);
        fault.esr |= 0x20ULL << 26; rejected(fault);
        TEST_ASSERT(!abort_classify(&fault).wnr_valid);
    }
    fault = snapshot(0x10); fault.esr |= 1U << 10;
    TEST_ASSERT(!abort_classify(&fault).far_valid);
    fault = snapshot(0xf); fault.esr |= 1U << 10;
    TEST_ASSERT(abort_classify(&fault).far_valid);
    TEST_ASSERT(!abort_classify(&fault).ipa_valid);
    fault = snapshot(7); fault.esr |= 1U << 10;
    TEST_ASSERT(abort_classify(&fault).mmio_allowed);
    /* 宽度/方向/零寄存器及失败不写回。 */
    for (u32 size = 0; size < 4; size++) {
        for (u32 wr = 0; wr < 2; wr++) {
            for (u32 zero = 0; zero < 2; zero++) {
                fault = snapshot(5 + size % 3);
                fault.esr &= ~((3U << 22) | (31U << 16));
                fault.esr |= (size << 22) | ((zero ? 31U : 3U) << 16) | (wr << 6);
                regs = (struct arch_regs){ .x = { 1, 2, 3, 4 }, .elr_el2 = fault.elr };
                calls = 0;
                TEST_ASSERT(call_abort(&regs, &fault) == 0);
                TEST_ASSERT(calls == 1 && captured.size == (1U << size));
                TEST_ASSERT(captured.is_write == (bool)wr);
                TEST_ASSERT(captured.data == (wr && !zero ? 4U : 0U));
                TEST_ASSERT(regs.x[3] == (!wr && !zero ? 0xabcdefU & ((2ULL << (8U * (1U << size) - 1U)) - 1U)
                                                     : 4U));
                TEST_ASSERT(regs.elr_el2 == fault.elr + 4);
                struct arch_regs before = regs;
                handler_result = -1;
                TEST_ASSERT(call_abort(&regs, &fault) != 0);
                TEST_ASSERT(memcmp(&regs, &before, sizeof(regs)) == 0);
                handler_result = 0;
            }
        }
    }
    fault = snapshot(7); fault.hpfar = 0x200;
    rejected(fault); /* valid IPA, no registered region */

    test_isv0_success();
    test_isv0_rejects();
    test_isv0_partial_pair();
    test_forwarding();
    test_forward_windows();
    test_access_width();

    printf("data_abort_test: %d assertions, %d failures\n", tests_run, tests_failed);
    return tests_failed != 0;
}
