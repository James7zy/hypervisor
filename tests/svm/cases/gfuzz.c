/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "gfuzz": the EL2 entries an unprivileged VM reaches, with
 * pseudo-random arguments (xorshift, fixed seed GFUZZ_SEED: a failure
 * prints the seed, the vCPU and the step that replay it).
 *
 * Profile svm_xvm; one source, built twice (-DXVM_ID=0/1). VM1 fuzzes on
 * both vCPUs, GFUZZ_STEPS steps each. A step writes one or two
 * instructions into a per-vCPU code slot and runs them with x0..x7 set
 * and canaries in x8..x29:
 *  - HVC / SMC #imm, a function ID that is known, has a known owner or is
 *    random, random or edge x1..x7;
 *  - MRS of any Op0 2/3 encoding but ICC_IAR0/IAR1/NMIAR1 (they
 *    acknowledge), one in four a reserved ID register;
 *  - MSR to the ID, IMPLEMENTATION DEFINED (QEMU only), PMU, breakpoint /
 *    watchpoint, RAS and LOR spaces, and ICC_DIR / SGI1R / ASGI1R / SGI0R;
 *  - DC ISW / CSW / CISW with a random operand;
 *  - MRS then MSR of the same register, of those HCR_EL2.TVM traps once
 *    a set/way operation has run: the value read is written back;
 *  - loads and stores of every width, sign-extending, pre/post-index,
 *    unscaled, pairs (also across a page), exclusives, acquire/release,
 *    LSE LDADD, SIMD Q/D and LD1/ST1, DC ZVA/CIVAC/CVAC, to the vUART,
 *    GICD, every GICR frame, the ITS frame, PCIe and the holes around
 *    RAM and past the IPA space, at region and page ends, 1/8 misaligned;
 *  - a branch into those regions: an instruction fetch from a hole;
 *  - WFI with the virtual timer armed, on vCPU1, whose WFI traps.
 *
 * Checked for each step:
 *  - an exception only of an allowed class -- UNDEF for MRS/MSR/memory,
 *    but with FEAT_IDST, for an MRS of the ID space, EC 0x18 and that
 *    instruction's ISS;
 *    for memory the external abort EL2 injects -- not for an aligned
 *    single or pair access inside one page of the vGIC or vUART window,
 *    which EL2 emulates -- or an EL1 alignment,
 *    address size or exclusive/atomic fault; for the fetch an instruction
 *    abort, external or address size, at the target -- once, at the
 *    instruction, with x0..x29 as they were;
 *  - x8..x29 and the registers an instruction does not write unchanged
 *    (SMCCC: x4..x29 across a call; x30 and SP, or the return fails);
 *  - a completed read changed its destination (preloaded at random);
 *  - reserved ID registers, the vUART's undecoded offsets and the GICR
 *    frames after VM1's last vCPU read as zero; the ID registers without
 *    any exception;
 *  - a call with #0 returns the x0 the ABI gives: NOT_SUPPORTED for a
 *    function SMCCC_ARCH_FEATURES / PSCI_FEATURES does not list or of an
 *    owner EL2 does not serve, the version from SMCCC/PSCI_VERSION, both
 *    FEATURES answers, HC_EPERM for a Service VM hypercall or VM_QUERY of
 *    VM0, HC_ENODEV for an unknown VM, HC_ENOSYS for an unknown hypercall;
 *  - a 2 s watchdog (vtimer; PPI 27 set up again after the scene's own
 *    GIC writes) reports an instruction that never completes; vCPU0
 *    reports a vCPU1 that makes no progress for 5 s.
 *
 * VM0 is the bystander: its vCPU0 shares pCPU0 with VM1's vCPU1 until
 * that vCPU is off (CPU_OFF when its steps are done, seen through
 * HC_VM_QUERY), at most GFUZZ_SECS, and checks its GPRs, FP file, thread
 * registers, a 1 ms virtual timer (>= 100/s, no stray interrupt) and
 * that it is never kept off its pCPU for a second.
 *
 * Left out, because they legally end or stop a vCPU or the VM: PSCI
 * CPU_SUSPEND, CPU_OFF, SYSTEM_OFF/OFF2, SYSTEM_RESET, SYSTEM_RESET2 type
 * 0, SYSTEM_SUSPEND, CPU_FREEZE, CPU_DEFAULT_SUSPEND, CPU_ON of vCPU1,
 * HC_GUEST_DONE. Writes to the vUART DR (they print), ACTLR_EL1, the OS
 * lock, DBGPRCR and MDSCR_EL1. A nonzero HVC/SMC immediate is used, its
 * answer not checked; nor are the SIMD destinations of loads. No SMC
 * reaches firmware: VM1 is no TEE client.
 *
 * Run: make test-qemu-gfuzz [GFUZZ_SEED=n GFUZZ_STEPS=n GFUZZ_SECS=n
 *      GFUZZ_CPU=cortex-a72 SVM_TEST_TIMEOUT=s]
 */
#include "../svm_lib.h"
#include "../svm_fp.h"

#ifndef XVM_ID
#error "build with -DXVM_ID=0 or 1"
#endif

#ifndef GFUZZ_SEED
#define GFUZZ_SEED  1
#endif
#ifndef GFUZZ_STEPS
#define GFUZZ_STEPS 1500
#endif
#ifndef GFUZZ_SECS
#define GFUZZ_SECS  20
#endif

/* The guest-physical map: what a board changes here, besides svm_lib's UART and GIC. */
#ifdef CONFIG_BOARD_RK3588
#define UART        0xFEB50000UL
#define GICD        0xFE600000UL
#define GICR        0xFE680000UL
#define GICR_FRAMES 8UL                         /* one per pCPU (VGICR_SIZE) */
#define GITS        0xFE640000UL
#define HOLES       { 0xF4000000UL, 0x200000UL },  /* PCIe config */            \
                    { 0xF4200000UL, 0xE00000UL },  /* PCIe BAR space */         \
                    { 0xF0000000UL, 0x10000000UL } /* device space */
#else
#define UART        0x09000000UL
#define GICD        0x08000000UL
#define GICR        0x080A0000UL
#define GICR_FRAMES 4UL
#define GITS        0x08080000UL
#define HOLES       { 0x3F000000UL, 0x1000000UL },  /* PCIe ECAM */             \
                    { 0x10000000UL, 0x2EFF0000UL }, /* PCIe BAR space */        \
                    { 0x0UL, 0x40000000UL }         /* device space */
#endif
#define GICR_STRIDE 0x20000UL
#define SGI_FRAME(cpu) (GICR + (unsigned long)(cpu) * GICR_STRIDE + 0x10000UL)
#define VM1_VCPUS   2UL
#define RAM         0x40200000UL                /* tests/svm/svm.lds, 2 MB */
#define RAM_END     0x40400000UL

#define CANARY      0xC0DE000000000000UL
#define BY_SEED     0xB5000000UL
#define NS          (~0UL)                      /* SMCCC NOT_SUPPORTED */
#define HC_RC(e)    ((unsigned long)(long)(e))
#define N(a)        (sizeof(a) / sizeof((a)[0]))

struct rec { unsigned long n, esr, elr, far, other, pad[3]; };   /* 64 bytes */
volatile struct rec fz_rec[2];
static volatile unsigned char vcpu1_stack[0x2000] __attribute__((aligned(16), used));

/* Sync at EL1h: record, then step over -- an instruction abort returns
 * to the slot's caller (x30) instead. IRQ: svm_lib's entry, for the
 * watchdog. Any other vector (SError: PSTATE.A is clear) is recorded.
 * Both keep every register. */
__asm__(
    "   .section .text.fzvec, \"ax\"\n"
    "   .align 11\n"
    "fz_vectors:\n"
    "   .rept 4\n   .align 7\n   b fz_other\n   .endr\n"
    "   .align 7\n   b fz_sync\n"
    "   .align 7\n   b svm_irq_entry\n"
    "   .rept 10\n   .align 7\n   b fz_other\n   .endr\n"
    "   .text\n"
    "fz_slot_rec:\n"                            /* x17 = &fz_rec[cpu] */
    "   mrs x16, mpidr_el1\n   and x16, x16, #1\n"
    "   adrp x17, fz_rec\n   add x17, x17, :lo12:fz_rec\n"
    "   add x17, x17, x16, lsl #6\n   ret\n"
    "fz_sync:\n"
    "   stp x16, x17, [sp, #-32]!\n   stp x18, x30, [sp, #16]\n"
    "   bl fz_slot_rec\n"
    "   ldr x18, [x17]\n   add x18, x18, #1\n   str x18, [x17]\n"
    "   mrs x18, esr_el1\n   str x18, [x17, #8]\n"
    "   mrs x16, far_el1\n   str x16, [x17, #24]\n"
    "   mrs x16, elr_el1\n   str x16, [x17, #16]\n"
    "   add x16, x16, #4\n"
    "   lsr x18, x18, #26\n   cmp x18, #0x21\n   b.ne 1f\n"
    "   ldr x16, [sp, #24]\n"
    "1: msr elr_el1, x16\n"
    "   ldp x18, x30, [sp, #16]\n   ldp x16, x17, [sp], #32\n"
    "   eret\n"
    "fz_other:\n"
    "   stp x16, x17, [sp, #-32]!\n   stp x18, x30, [sp, #16]\n"
    "   bl fz_slot_rec\n"
    "   mov x18, #1\n   str x18, [x17, #32]\n"
    "   ldp x18, x30, [sp, #16]\n   ldp x16, x17, [sp], #32\n"
    "   eret\n"
    /* fz_exec(io, slot): x0..x7 = io[0..7], x8..x29 = canaries, run the
     * slot with IRQs open, io[0..29] = x0..x29 after it. */
    "   .global fz_exec\n"
    "fz_exec:\n"
    "   stp x29, x30, [sp, #-112]!\n"
    "   stp x19, x20, [sp, #16]\n   stp x21, x22, [sp, #32]\n"
    "   stp x23, x24, [sp, #48]\n   stp x25, x26, [sp, #64]\n"
    "   stp x27, x28, [sp, #80]\n   stp x0, x1, [sp, #96]\n"
    "   mov x30, x0\n"
    "   .irp i,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29\n"
    "   mov x\\i, #\\i\n   movk x\\i, #0xC0DE, lsl #48\n"
    "   .endr\n"
    "   ldp x0, x1, [x30]\n   ldp x2, x3, [x30, #16]\n"
    "   ldp x4, x5, [x30, #32]\n   ldp x6, x7, [x30, #48]\n"
    "   ldr x30, [sp, #104]\n"
    "   msr daifclr, #2\n   blr x30\n   msr daifset, #2\n"
    "   ldr x30, [sp, #96]\n"
    "   stp x0, x1, [x30]\n   stp x2, x3, [x30, #16]\n"
    "   stp x4, x5, [x30, #32]\n   stp x6, x7, [x30, #48]\n"
    "   stp x8, x9, [x30, #64]\n   stp x10, x11, [x30, #80]\n"
    "   stp x12, x13, [x30, #96]\n   stp x14, x15, [x30, #112]\n"
    "   stp x16, x17, [x30, #128]\n   stp x18, x19, [x30, #144]\n"
    "   stp x20, x21, [x30, #160]\n   stp x22, x23, [x30, #176]\n"
    "   stp x24, x25, [x30, #192]\n   stp x26, x27, [x30, #208]\n"
    "   stp x28, x29, [x30, #224]\n"
    "   ldp x19, x20, [sp, #16]\n   ldp x21, x22, [sp, #32]\n"
    "   ldp x23, x24, [sp, #48]\n   ldp x25, x26, [sp, #64]\n"
    "   ldp x27, x28, [sp, #80]\n   ldp x29, x30, [sp], #112\n"
    "   ret\n"
    "   .ltorg\n"
    "   .global fz_secondary\n"
    "fz_secondary:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =vcpu1_stack + 0x2000\n"
    "   mov sp, x0\n"
    "   b fuzz_vcpu\n");
extern char fz_vectors[], fz_secondary[];
void fz_exec(unsigned long *io, const unsigned int *slot);
void fuzz_vcpu(void) __attribute__((noreturn, used));

enum { K_CALL, K_MRS, K_MSR, K_SYS, K_TVM, K_MEM, K_FETCH, K_WFI };

/* each vCPU's code slot alone in its page: no other store lands in a page it runs */
static unsigned int fz_slot[2][1024] __attribute__((aligned(4096)));

struct fz {
    unsigned int *slot;
    unsigned long io[30], in[8], seed, step, x0_after, want, freq, t0, t1;
    unsigned int may, wr, kind, cpu, rz, check, emu, idst;
    unsigned long undef, sea, align, other;
};
static struct fz fzs[2] = { { .slot = fz_slot[0] }, { .slot = fz_slot[1] } };
static volatile unsigned int fz_done[2], fz_failed[2], gic_dirty[2] = { 1U, 1U };

static void puthex(unsigned long v)
{
    char s[19] = "0x";

    for (int i = 0; i < 16; i++)
        s[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 0xFUL];
    s[18] = '\0';
    svm_puts(s);
}

static void putdec(unsigned long v)
{
    char s[21];
    int i = 20;

    s[i] = '\0';
    do {
        s[--i] = (char)('0' + v % 10UL);
        v /= 10UL;
    } while (v != 0UL);
    svm_puts(&s[i]);
}

static unsigned long now(void)
{
    unsigned long t;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
    return t;
}

static unsigned long rnd(struct fz *f)
{
    f->seed ^= f->seed << 13;
    f->seed ^= f->seed >> 7;
    f->seed ^= f->seed << 17;
    return f->seed;
}

static const unsigned long edges[] = {
    0, 1, ~0UL, 0x7FFFFFFFUL, 0x80000000UL, 0xFFFFFFFFUL, 0x8000000000000000UL,
    0xFFFUL, 0x1000UL, RAM, RAM_END, GICD, UART,
};

static unsigned long arg(struct fz *f)
{
    unsigned long r = rnd(f);

    return (r & 3UL) == 0UL ? edges[(r >> 2) % N(edges)] : rnd(f);
}

static int listed(const unsigned int *l, unsigned int n, unsigned int v)
{
    for (unsigned int i = 0; i < n; i++)
        if (l[i] == v)
            return 1;
    return 0;
}

/* what PSCI_FEATURES lists: EL2 implements no other PSCI function */
static const unsigned int psci_impl[] = {
    0x84000000U, 0x84000001U, 0xC4000001U, 0x84000002U, 0x84000003U, 0xC4000003U,
    0x84000004U, 0xC4000004U, 0x84000006U, 0x84000008U, 0x84000009U, 0x8400000AU,
    0x84000012U, 0xC4000012U,
};
/* HC_SETUP_SBUF: debug builds, the only ones a scene prints from */
static const unsigned int service_hc[] = {
    HC_VM_PAUSE, HC_VM_RESUME, HC_VM_CREATE, HC_VM_START, HC_VM_RESET, HC_VM_DESTROY,
    HC_VM_SET_AFFINITY, HC_VM_SET_MMIO_WINDOW, HC_IO_REQ_PAGE, HC_IO_REQ_DONE,
    HC_VM_MEM_REGION, HC_VM_GPA2HPA, HC_SETUP_SBUF, HC_IRQ_OWNER_QUERY, HC_VM_IRQLINE,
    HC_VM_INJECT_MSI, HC_PTDEV_ASSIGN, HC_PTDEV_RELEASE, HC_VM_IRQ_THROTTLE,
    HC_DEV_ASSIGN, HC_DEV_DEASSIGN,
};

/* *want = the x0 the ABI gives VM1 for W0 = fid and x1; 0: not fixed */
static int abi_x0(unsigned int fid, unsigned long x1, unsigned long *want)
{
    unsigned int q = (unsigned int)x1, nr = fid & 0xFFFFU;

    *want = NS;
    if (fid == 0x80000000U) {                                   /* SMCCC_VERSION */
        *want = 0x10001UL;
    } else if (fid == 0x80000001U) {                            /* ARCH_FEATURES */
        *want = q == 0x80000000U || q == 0x80000001U ? 0UL : NS;
    } else if (fid == 0x84000000U) {                            /* PSCI_VERSION */
        *want = 0x10001UL;
    } else if (fid == 0x8400000AU) {                            /* PSCI_FEATURES */
        *want = listed(psci_impl, N(psci_impl), q) || q == 0x80000000U ? 0UL : NS;
    } else if (listed(psci_impl, N(psci_impl), fid) || fid == 0x8600FF01U) {
        return 0;                                               /* answers vary */
    } else if ((fid >> 16) == 0x8600U && (nr >> 8) != 0xFFU) {   /* hypercall ABI */
        if (nr == HC_VERSION)
            *want = 0UL;
        else if (nr == HC_VM_QUERY)
            *want = x1 > 1UL ? HC_RC(HC_ENODEV) : x1 == 1UL ? 0UL : HC_RC(HC_EPERM);
        else
            *want = HC_RC(listed(service_hc, N(service_hc), nr) ? HC_EPERM : HC_ENOSYS);
    }
    return 1;
}

/* the function IDs EL2 knows, the ones it must refuse, other owners' */
static const unsigned int fids[] = {
    0x80000000U, 0x80000001U, 0x80000002U, 0x80008000U, 0x80007FFFU, 0x80003FFFU,
    0x84000000U, 0x84000003U, 0xC4000003U, 0x84000004U, 0xC4000004U, 0x84000005U,
    0x84000006U, 0x84000007U, 0x8400000AU, 0x84000012U, 0xC4000012U, 0x84000050U,
    0x84000051U, 0xC4000051U, 0x84000052U, 0xC4000053U, 0xC5000020U, 0xC5000021U,
    0x8600FF00U, 0x8600FF01U, 0x8600FF03U, 0x82000000U, 0xC2000001U, 0x83000000U,
    0xB2000000U, 0xBF00FF01U, 0x32000000U, 0x3F000001U,
    SVM_HC(HC_VERSION), SVM_HC(HC_VM_QUERY), SVM_HC(HC_VM_QUERY), SVM_HC(HC_VM_PAUSE),
    SVM_HC(HC_VM_RESUME), SVM_HC(HC_VM_CREATE), SVM_HC(HC_VM_START), SVM_HC(HC_VM_RESET),
    SVM_HC(HC_VM_DESTROY), SVM_HC(HC_VM_SET_AFFINITY), SVM_HC(HC_VM_SET_MMIO_WINDOW),
    SVM_HC(HC_IO_REQ_PAGE), SVM_HC(HC_IO_REQ_DONE), SVM_HC(HC_VM_MEM_REGION),
    SVM_HC(HC_VM_GPA2HPA), SVM_HC(HC_SETUP_SBUF), SVM_HC(HC_IRQ_OWNER_QUERY),
    SVM_HC(HC_VM_IRQLINE), SVM_HC(HC_VM_INJECT_MSI), SVM_HC(HC_PTDEV_ASSIGN),
    SVM_HC(HC_PTDEV_RELEASE), SVM_HC(HC_VM_IRQ_THROTTLE), SVM_HC(HC_DEV_ASSIGN),
    SVM_HC(HC_DEV_DEASSIGN),
};
static const unsigned char owners[] = {
    0x80, 0x84, 0xC4, 0x85, 0xC5, 0x86, 0xC6, 0x82, 0xB2, 0x3F,
};

/* PSCI calls that end or stop a vCPU or the VM (bit 30, SMC64, cleared) */
static int stops(unsigned int fid)
{
    static const unsigned int stop[] = { 0x84000001U, 0x84000002U, 0x84000008U, 0x84000009U,
                                         0x8400000BU, 0x8400000CU, 0x8400000EU, 0x84000015U };

    return listed(stop, N(stop), fid & ~0x40000000U) || fid == SVM_HC(HC_GUEST_DONE);
}

static unsigned int gen_call(struct fz *f, unsigned long r)
{
    unsigned int fid, imm = ((r >> 12) & 3UL) == 0UL ? (unsigned int)(rnd(f) & 0xFFFFUL) : 0U;

    switch ((r >> 2) & 3UL) {
    case 0: case 1: fid = fids[(r >> 4) % N(fids)]; break;
    case 2: fid = ((unsigned int)owners[(r >> 4) % N(owners)] << 24) |
                  (unsigned int)(rnd(f) & 0xFFFFUL); break;
    default: fid = (unsigned int)rnd(f); break;
    }
    if (stops(fid))
        fid = 0x84000000U;
    f->in[0] = ((r >> 8) & 7UL) == 0UL ? (rnd(f) << 32) | fid : fid;
    if ((fid & ~0x40000000U) == 0x84000012U && (unsigned int)f->in[1] == 0U)
        f->in[1] |= 1UL;                        /* RESET2 type 0 resets */
    if ((fid & ~0x40000000U) == 0x84000003U &&
        ((fid & 0x40000000U) ? f->in[1] : (unsigned int)f->in[1]) == 1UL)
        f->in[1] = 0UL;                         /* not vCPU1: ALREADY_ON for self */
    f->may = 0x0FU;                             /* SMCCC: x0..x3 results */
    f->check = imm == 0U && abi_x0(fid, f->in[1], &f->want);
    return (((r >> 11) & 1UL) ? 0xD4000003U : 0xD4000002U) | (imm << 5);   /* SMC : HVC */
}

/* Op0 2/3 encoding fields into an MRS (read) or MSR (write) word */
static unsigned int sysreg(unsigned int op0, unsigned int op1, unsigned int crn,
                           unsigned int crm, unsigned int op2, unsigned int rt, int read)
{
    return (read ? 0xD5300000U : 0xD5100000U) | ((op0 - 2U) << 19) | (op1 << 16) |
           (crn << 12) | (crm << 8) | (op2 << 5) | rt;
}

/* reserved encodings of the ID space (CRm << 3 | op2): RAZ */
static const unsigned char id_rsvd[] = {
    0x1B, 0x1F, 0x23, 0x26, 0x2B, 0x2E, 0x2F, 0x34, 0x35, 0x36, 0x37, 0x3D, 0x3E, 0x3F,
};

static unsigned int gen_mrs(struct fz *f, unsigned long r, unsigned int rt)
{
    unsigned int op1 = (r >> 3) & 7U, crn = (r >> 6) & 15U, crm = (r >> 10) & 15U;
    unsigned int op2 = (r >> 14) & 7U, op0 = 2U + (r & 1U);

    if ((r >> 20) % 4UL == 0UL) {
        unsigned int e = id_rsvd[(r >> 22) % N(id_rsvd)];

        f->rz = 1U;
        return sysreg(3U, 0U, 0U, e >> 3, e & 7U, rt, 1);
    }
    if (op0 == 3U && op1 == 0U && crn == 12U &&
        ((crm == 8U && op2 == 0U) || (crm == 12U && op2 == 0U) || (crm == 9U && op2 == 5U)))
        op2 = 1U;                               /* not ICC_IAR0/IAR1/NMIAR1: they ack */
    return sysreg(op0, op1, crn, crm, op2, rt, 1);
}

static unsigned int gen_msr(unsigned long r, unsigned int rt)
{
    static const unsigned int icc[4] = { 1U, 5U, 6U, 7U };   /* DIR, SGI1R, ASGI1R, SGI0R */
    unsigned int crm = (r >> 9) & 15U, op2 = (r >> 13) & 7U;

    switch ((r >> 3) % 7UL) {
    case 0:  return sysreg(3U, 0U, 0U, crm, op2, rt, 0);                     /* ID */
#ifdef CONFIG_BOARD_QEMU_VIRT
    case 1:  return sysreg(3U, (r >> 6) & 7U, (r & (1UL << 20)) ? 15U : 11U, crm, op2, rt, 0);
#endif
    case 2:  return sysreg(3U, 3U, 9U, 12U + crm % 3U, op2, rt, 0);         /* PMU */
    case 3:  return sysreg(2U, 0U, 0U, crm, 4U + (op2 & 3U), rt, 0);        /* B/W VR CR */
    case 4:  return sysreg(3U, 0U, 5U, 3U + crm % 3U, op2, rt, 0);          /* RAS */
    case 5:  return sysreg(3U, 0U, 12U, 11U, icc[op2 & 3U], rt, 0);         /* ICC */
    default: return sysreg(3U, 0U, 10U, 4U, op2, rt, 0);                    /* LOR */
    }
}

static unsigned int gen_sys(unsigned long r)
{
    static const unsigned int crm[3] = { 6U, 10U, 14U };   /* DC ISW, CSW, CISW */

    return 0xD5080000U | (7U << 12) | (crm[(r >> 3) % 3UL] << 8) | (2U << 5) |
           (1U + (unsigned int)((r >> 5) % 7UL));
}

/* the registers HCR_EL2.TVM traps: SCTLR, TTBR0/1, TCR, AFSR0/1, ESR,
 * FAR, MAIR, AMAIR, CONTEXTIDR (CRn << 7 | CRm << 3 | op2) */
static const unsigned short tvm_regs[] = {
    0x080, 0x100, 0x101, 0x102, 0x288, 0x289, 0x290, 0x300, 0x510, 0x518, 0x681,
};

static void gen_tvm(struct fz *f, unsigned long r, unsigned int rt)
{
    unsigned int e = tvm_regs[(r >> 3) % N(tvm_regs)];

    f->slot[0] = sysreg(3U, 0U, e >> 7, (e >> 3) & 15U, e & 7U, rt, 1);
    f->slot[1] = sysreg(3U, 0U, e >> 7, (e >> 3) & 15U, e & 7U, rt, 0);
}

/* where loads, stores and branches go: devices and holes, never RAM */
static const struct { unsigned long base, size; } regions[] = {
    { UART, 0x1000UL },
    { GICD, 0x10000UL },
    { GICR, GICR_FRAMES * GICR_STRIDE },        /* also frames past VM1's vCPUs */
    { GITS, 0x20000UL },                        /* VM1 has no vITS: a hole */
    HOLES,
    { 0x40000000UL, RAM - 0x40000000UL - 0x1000UL },            /* below RAM */
    { RAM_END + 0x1000UL, (1UL << 39) - RAM_END - 0x1000UL },   /* above RAM */
    { 1UL << 39, (1UL << 48) - (1UL << 39) },   /* past the IPA and PA spaces */
};

/* CTLR, IIDR, TYPER, STATUSR, WAKER, PIDR2; IGROUPR0, I{S,C}ENABLER0,
 * I{S,C}PENDR0, I{S,C}ACTIVER0, IPRIORITYR, ICFGR0/1, IGRPMODR0 */
static const unsigned int gicr_regs[] = {
    0x0U, 0x4U, 0x8U, 0x10U, 0x14U, 0xFFE8U, 0x10080U, 0x10100U, 0x10180U, 0x10200U,
    0x10280U, 0x10300U, 0x10380U, 0x10400U, 0x10418U, 0x1041CU, 0x10C00U, 0x10C04U, 0x10D00U,
};

static int within(unsigned long a, unsigned long n, unsigned long base, unsigned long size)
{
    return a >= base && a + n <= base + size;
}

/* RAZ: the frames after VM1's vCPUs, the vUART's undecoded offsets */
static int raz(unsigned long a, unsigned long n)
{
    return within(a, n, GICR + VM1_VCPUS * GICR_STRIDE, (GICR_FRAMES - VM1_VCPUS) * GICR_STRIDE) ||
           within(a, n, UART + 0x4UL, 0x14UL) || within(a, n, UART + 0x4CUL, 0xFE0UL - 0x4CUL);
}

/* a window EL2 emulates for VM1, the access inside one page: a single or
 * pair load/store (ISV=1, or the ISV=0 forms EL2 decodes) is served */
static int emulated(unsigned long a, unsigned long n)
{
    return (within(a, n, GICD, 0x10000UL) || within(a, n, GICR, GICR_FRAMES * GICR_STRIDE) ||
            within(a, n, UART, 0x1000UL)) && (a & 0xFFFUL) + n <= 0x1000UL;
}

static unsigned long target(unsigned long q, unsigned int *reg)
{
    *reg = (unsigned int)((q >> 52) % N(regions));
    return regions[*reg].base + q % regions[*reg].size;
}

static unsigned int gen_mem(struct fz *f, unsigned long r, unsigned int rt)
{
    unsigned long q = rnd(f), addr;
    unsigned int s = (r >> 4) & 3U, ld = (r >> 6) & 1U, sf = (r >> 7) & 1U;
    unsigned int rt2 = rt % 7U + 1U, reg;
    unsigned int form = (r >> 11) % 12UL, bytes = 1U << s, insn;
    long off = 0;

    if (form == 4U || form == 5U || form == 11U)
        bytes = sf ? 16U : 8U;
    else if (form == 8U || form == 9U)
        bytes = 16U;
    addr = target(q, &reg);
    if (reg == 2U && ((q >> 46) & 3UL) != 0UL)  /* a redistributor register */
        addr = GICR + ((q >> 48) % GICR_FRAMES) * GICR_STRIDE + gicr_regs[(q >> 20) % N(gicr_regs)];
    if (((q >> 40) & 7UL) == 0UL)
        addr = regions[reg].base + regions[reg].size - bytes / 2U;   /* region end */
    else if (form == 11U)
        addr = (addr | 0xFFFUL) + 1UL - bytes / 2U;                   /* page edge */
    else if (((q >> 43) & 7UL) != 0UL)
        addr &= ~(unsigned long)(bytes - 1U);
    if ((!ld || form == 10U) && addr < UART + 0x40UL && addr + bytes > UART)
        addr = UART + 0x40UL;                   /* DR prints (DC ZVA: a block) */
    if ((!ld || form == 10U) && (within(addr, 1, GICD, 0x10000UL) ||
                                 within(addr, 1, GICR, GICR_FRAMES * GICR_STRIDE)))
        gic_dirty[0] = gic_dirty[1] = 1U;

    f->may = f->wr = ld ? 1U << rt : 0U;
    f->rz = ld && raz(addr, bytes);
    f->emu = form <= 5U && (addr & (bytes - 1U)) == 0UL && emulated(addr, bytes);
    switch (form) {
    case 0:     /* LDR/STR, unsigned offset 0 */
        insn = (s << 30) | 0x39000000U | (ld << 22) | rt;
        break;
    case 1:     /* LDRSB/H/W into X */
        insn = ((s < 3U ? s : 2U) << 30) | 0x39800000U | rt;
        f->may = f->wr = 1U << rt;
        f->rz = raz(addr, 1U << (s < 3U ? s : 2U));
        break;
    case 2:     /* pre- or post-index, imm9 */
    case 3:     /* unscaled, imm9 */
        off = (long)((r >> 20) & 0x1FFUL) - 256L;
        insn = (s << 30) | 0x38000000U | (ld << 22) | (((unsigned int)off & 0x1FFU) << 12) |
               (form == 3U ? 0U : ((r >> 29) & 1UL) ? 3U << 10 : 1U << 10) | rt;
        f->in[0] = form == 2U && ((r >> 29) & 1UL) == 0UL ? addr : addr - (unsigned long)off;
        f->x0_after = form == 3U ? f->in[0] : addr + (((r >> 29) & 1UL) ? 0UL : (unsigned long)off);
        return insn;
    case 4:     /* LDP/STP, signed offset */
    case 5:     /* LDP/STP, pre- or post-index */
    case 11:    /* across a page */
        off = ((long)((r >> 20) & 0x7FUL) - 64L) * (sf ? 8L : 4L);
        insn = (sf ? 0xA9000000U : 0x29000000U) | (ld << 22) |
               ((((unsigned int)off / (sf ? 8U : 4U)) & 0x7FU) << 15) | (rt2 << 10) | rt;
        if (form == 5U)
            insn ^= ((r >> 29) & 1UL) ? 0x00800000U : 0x01800000U;   /* pre : post */
        f->in[0] = form == 5U && ((r >> 29) & 1UL) == 0UL ? addr : addr - (unsigned long)off;
        f->x0_after = form == 5U ? addr + (((r >> 29) & 1UL) ? 0UL : (unsigned long)off)
                                 : f->in[0];
        f->may = f->wr = ld ? (1U << rt) | (1U << rt2) : 0U;
        return insn;
    case 6:     /* exclusive (a store's status in rt2), acquire/release */
        if ((r >> 20) & 1UL)
            insn = (s << 30) | (ld ? 0x085F7C00U : 0x08007C00U | (rt2 << 16)) | rt;
        else
            insn = (s << 30) | (ld ? 0x08DFFC00U : 0x089FFC00U) | rt;
        if (!ld && ((r >> 20) & 1UL))
            f->may = f->wr = 1U << rt2;
        break;
    case 7:     /* LSE LDADD */
        insn = (s << 30) | 0x38200000U | (rt2 << 16) | rt;
        f->may = f->wr = 1U << rt;
        break;
    case 8:     /* SIMD Q or D, unsigned offset 0 */
        insn = (sf ? (ld ? 0x3DC00000U : 0x3D800000U) : (ld ? 0xFD400000U : 0xFD000000U)) | rt;
        f->may = f->wr = 0U;
        break;
    case 9:     /* LD1/ST1 {vT.16b} */
        insn = (ld ? 0x4C407000U : 0x4C007000U) | rt;
        f->may = f->wr = 0U;
        break;
    default: {  /* DC ZVA, CIVAC, CVAC */
        static const unsigned int cmo[3] = { 0xD50B7420U, 0xD50B7E20U, 0xD50B7A20U };

        insn = cmo[(r >> 20) % 3UL];
        f->may = f->wr = 0U;
        break;
    }
    }
    f->in[0] = addr;
    f->x0_after = addr;
    return insn;
}

/* this vCPU's GIC as svm_lib sets it up, PPI 27 at priority 0xA0 and
 * inactive: the watchdog's and the WFI's wake source */
static void gic_ready(unsigned int cpu)
{
    svm_gic_el1_init();                         /* also points VBAR at svm_vectors */
    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(fz_vectors));
    *(volatile unsigned char *)(SGI_FRAME(cpu) + 0x400UL + 27UL) = 0xA0U;
    *(volatile unsigned int *)(SGI_FRAME(cpu) + 0x380UL) = 1U << 27;
}

static void wfi_step(struct fz *f)
{
    unsigned long iar;

    gic_ready(f->cpu);
    __asm__ volatile("msr cntv_tval_el0, %0\n\tmsr cntv_ctl_el0, %1\n\tisb\n\twfi\n\t"
                     "msr cntv_ctl_el0, xzr\n\tisb" :: "r"(f->freq / 5000UL), "r"(1UL));
    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    if ((iar & 0xFFFFFFUL) != 1023UL)
        __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tmsr ICC_DIR_EL1, %0\n\tisb" :: "r"(iar));
}

static void report(struct fz *f, const char *why)
{
    volatile struct rec *e = &fz_rec[f->cpu];

    svm_puts("GFUZZ: FAIL vCPU");
    putdec(f->cpu);
    svm_puts(" seed ");
    puthex(GFUZZ_SEED);
    svm_puts(" step ");
    putdec(f->step);
    svm_puts(": ");
    svm_puts(why);
    svm_puts("\nGFUZZ: insn ");
    puthex(((unsigned long)f->slot[1] << 32) | f->slot[0]);
    if (f->check) {
        svm_puts(" want x0 ");
        puthex(f->want);
    }
    svm_puts("\nGFUZZ: esr ");
    puthex(e->esr);
    svm_puts(" elr ");
    puthex(e->elr);
    svm_puts(" far ");
    puthex(e->far);
    for (int i = 0; i < 8; i++) {
        svm_puts(i % 4 == 0 ? "\nGFUZZ: in " : " ");
        puthex(f->in[i]);
    }
    for (int i = 0; i < 30; i++) {
        svm_puts(i % 4 == 0 ? "\nGFUZZ: out " : " ");
        puthex(f->io[i]);
    }
    svm_puts("\n");
    fz_failed[f->cpu] = 1U;
}

/* the ESR_EL1 FEAT_IDST gives an MRS of the ID space (op0 3, op1 0, 1 or 3,
 * CRn 0, CRm 0 to 7) that takes an exception; 0 for any other instruction */
static unsigned long idst_esr(unsigned int insn)
{
    unsigned int op1 = (insn >> 16) & 7U;

    if ((insn & 0xFFF8F800U) != 0xD5380000U || (op1 != 0U && op1 != 1U && op1 != 3U))
        return 0UL;
    return (0x18UL << 26) | (1UL << 25) | (3UL << 20) | (((insn >> 5) & 7UL) << 17) |
           ((unsigned long)op1 << 14) | ((insn & 31UL) << 5) | (((insn >> 8) & 15UL) << 1) | 1UL;
}

/* the step's outcome against what the architecture and the ABI allow */
static const char *judge(struct fz *f, unsigned long n0)
{
    volatile struct rec *e = &fz_rec[f->cpu];
    unsigned long ec = e->esr >> 26, fsc = e->esr & 0x3FUL;

    for (unsigned int i = 8; i < 30; i++)
        if (f->io[i] != (CANARY | i))
            return "x8..x29 changed";
    if (e->other != 0UL)
        return "an exception at another vector";
    if (e->n == n0) {
        if (f->kind == K_FETCH)
            return "a branch into a hole came back";
        for (unsigned int i = 0; i < 8; i++)
            if ((f->may & (1U << i)) == 0U && f->io[i] != (i == 0U ? f->x0_after : f->in[i]))
                return "a register it does not write changed";
        for (unsigned int i = 0; i < 8; i++)
            if ((f->wr & (1U << i)) != 0U && f->io[i] == f->in[i])
                return "a completed read left its register as it was";
        for (unsigned int i = 0; f->rz && i < 8; i++)
            if ((f->may & (1U << i)) != 0U && f->io[i] != 0UL)
                return "a RAZ register or offset did not read as zero";
        if (f->check && f->io[0] != f->want)
            return "a call returned an x0 the ABI does not give";
        return NULL;
    }
    if (e->n != n0 + 1UL)
        return "more than one exception";
    if (e->elr != (f->kind == K_FETCH ? f->in[0] : (unsigned long)f->slot))
        return "an exception outside the instruction";
    for (unsigned int i = 0; i < 8; i++)
        if (f->io[i] != f->in[i])
            return "a faulting instruction changed a register";
    if (f->kind == K_FETCH) {
        if (ec != 0x21UL || (fsc != 0x10UL && fsc > 3UL) || e->far != f->in[0])
            return "a fetch from a hole took another abort";
        f->sea++;
        return NULL;
    }
    if (f->rz && f->kind == K_MRS)
        return "a reserved ID register did not read as zero but took an exception";
    if (f->idst && idst_esr(f->slot[0]) != 0UL) {
        if (e->esr != idst_esr(f->slot[0]))
            return "an MRS of the ID space took another syndrome than FEAT_IDST's";
        f->undef++;
        return NULL;
    }
    if (ec == 0UL && (f->kind == K_MRS || f->kind == K_MSR || f->kind == K_MEM)) {
        f->undef++;
        return NULL;
    }
    if (ec == 0x25UL && f->kind == K_MEM) {
        if (fsc == 0x10UL && f->emu)
            return "an access EL2 emulates took an external abort";
        if (fsc == 0x10UL)
            f->sea++;
        else if (fsc == 0x21UL)
            f->align++;
        else if (fsc <= 3UL || fsc == 0x35UL)
            f->other++;
        else
            return "a data abort of this status";
        return NULL;
    }
    return "an exception of this class";
}

static void step(struct fz *f)
{
    unsigned long r = rnd(f), n0 = fz_rec[f->cpu].n;
    unsigned int rt;
    const char *why;

    for (int i = 0; i < 8; i++)
        f->in[i] = arg(f);
    f->kind = (unsigned int)((r & 0xFFFFUL) % 16UL);
    f->kind = f->kind < 3U ? K_CALL : f->kind < 5U ? K_MRS : f->kind < 7U ? K_MSR :
              f->kind < 8U ? K_SYS : f->kind < 9U ? K_TVM : f->kind < 14U ? K_MEM :
              f->kind < 15U ? K_FETCH : f->cpu == 1U ? K_WFI : K_MEM;
    r >>= 16;
    rt = 1U + (unsigned int)((r >> 24) % 7UL);
    f->x0_after = f->in[0];
    f->may = f->wr = f->rz = f->check = 0U;
    f->slot[1] = f->slot[2] = 0xD65F03C0U;      /* ret */
    if (gic_dirty[f->cpu]) {
        gic_dirty[f->cpu] = 0U;
        gic_ready(f->cpu);
    }
    if (f->kind == K_MRS || f->kind == K_TVM || f->kind == K_MEM) {
        f->in[rt] = rnd(f);                     /* a read must change them */
        f->in[rt % 7U + 1U] = rnd(f);
    }
    switch (f->kind) {
    case K_WFI:
        wfi_step(f);
        return;
    case K_CALL: f->slot[0] = gen_call(f, r); break;
    case K_MRS:  f->slot[0] = gen_mrs(f, r, rt); f->may = f->wr = 1U << rt; break;
    case K_MSR:  f->slot[0] = gen_msr(r, rt); gic_dirty[0] = gic_dirty[1] = 1U; break;
    case K_SYS:  f->slot[0] = gen_sys(r); break;
    case K_TVM:  gen_tvm(f, r, rt); f->may = f->wr = 1U << rt; break;
    case K_FETCH: {
        unsigned int reg;

        f->in[0] = f->x0_after = target(rnd(f), &reg) & ~3UL;
        f->slot[0] = 0xD61F0000U;               /* br x0 */
        break;
    }
    default:     f->slot[0] = gen_mem(f, r, rt); break;
    }
    for (int i = 0; i < 8; i++)
        f->io[i] = f->in[i];
    __asm__ volatile("dsb ish\n\tic iallu\n\tdsb ish\n\tisb" ::: "memory");
    __asm__ volatile("msr cntv_tval_el0, %0\n\tmsr cntv_ctl_el0, %1\n\tisb"
                     :: "r"(2UL * f->freq), "r"(1UL));      /* 2 s watchdog */
    fz_exec(f->io, f->slot);
    __asm__ volatile("msr cntv_ctl_el0, xzr\n\tisb");
    why = judge(f, n0);
    if (why != NULL)
        report(f, why);
}

void fuzz_vcpu(void)
{
    unsigned long mpidr, mmfr2;
    struct fz *f;

    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    f = &fzs[mpidr & 1UL];
    f->cpu = (unsigned int)(mpidr & 1UL);
    f->seed = GFUZZ_SEED * 0x9E3779B97F4A7C15UL + f->cpu + 1UL;
    __asm__ volatile("msr cpacr_el1, %0\n\tisb" :: "r"(3UL << 20));    /* FP/SIMD on */
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f->freq));
    __asm__ volatile("mrs %0, S3_0_C0_C7_2" : "=r"(mmfr2));     /* ID_AA64MMFR2_EL1 */
    f->idst = ((mmfr2 >> 36) & 0xFUL) != 0UL;   /* IDS */
    __asm__ volatile("msr daifclr, #4");        /* an SError would be seen */
    f->t0 = now();
    for (f->step = 0; f->step < GFUZZ_STEPS && !fz_failed[0] && !fz_failed[1]; f->step++)
        step(f);
    f->t1 = now();
    fz_done[f->cpu] = 1U;
    if (f->cpu == 1U) {                         /* the bystander's end */
        (void)svm_hvc(0x84000002UL, 0);         /* CPU_OFF */
        for (;;)
            __asm__ volatile("wfi");
    }
    /* vCPU1 makes no progress for 5 s: it is stuck (a hang or a park) */
    for (unsigned long t0 = 0, t, last = ~0UL; fz_done[1] == 0U && !fz_failed[1];) {
        t = now();
        if (fzs[1].step != last) {
            last = fzs[1].step;
            t0 = t;
        } else if (t - t0 > 5UL * f->freq) {
            svm_puts("GFUZZ: FAIL vCPU1 stopped at step ");
            putdec(last);
            svm_puts(" insn ");
            puthex(fzs[1].slot[0]);
            svm_puts("\n");
            fz_failed[1] = 1U;
            break;
        }
    }
    svm_puts(svm_hvc(PSCI_VERSION, 0) == 0x10001UL && svm_hvc(SVM_HC(HC_VERSION), 0) == 0UL
             ? "GFUZZ: hypervisor still answers\n"
             : "GFUZZ: FAIL the hypervisor stopped answering\n");
    if (fz_failed[0] == 0U && fz_failed[1] == 0U) {
        svm_puts("GFUZZ: all steps passed, 2 vCPUs x ");
        putdec(GFUZZ_STEPS);
        svm_puts(" seed ");
        puthex(GFUZZ_SEED);
        svm_puts(" in ");
        putdec((fzs[0].t1 - fzs[0].t0) * 1000UL / f->freq);
        svm_puts(" / ");
        putdec((fzs[1].t1 - fzs[1].t0) * 1000UL / f->freq);
        svm_puts(" ms: UNDEF ");
        putdec(fzs[0].undef + fzs[1].undef);
        svm_puts(", SEA ");
        putdec(fzs[0].sea + fzs[1].sea);
        svm_puts(", alignment ");
        putdec(fzs[0].align + fzs[1].align);
        svm_puts(", other aborts ");
        putdec(fzs[0].other + fzs[1].other);
        svm_puts("\n");
    }
    svm_done(fz_failed[0] | fz_failed[1]);
}

#if XVM_ID == 1
/* The watchdog: an instruction still not done after 2 s never will be
 * (a trap EL2 does not step over, or a vCPU it never runs again).
 * Any other interrupt is one the fuzzing raised: acknowledged. */
void svm_irq_handler(void)
{
    unsigned long iar, elr, mpidr;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1\n\tmrs %1, elr_el1\n\tmrs %2, mpidr_el1"
                     : "=r"(iar), "=r"(elr), "=r"(mpidr));
    if ((iar & 0xFFFFFFUL) == 1023UL)
        return;
    if ((iar & 0xFFFFFFUL) == 27UL) {
        __asm__ volatile("msr cntv_ctl_el0, xzr\n\tisb");
        if (elr == (unsigned long)fzs[mpidr & 1UL].slot) {
            report(&fzs[mpidr & 1UL], "the instruction does not complete");
            __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tmsr ICC_DIR_EL1, %0\n\tisb" :: "r"(iar));
            for (;;)
                __asm__ volatile("wfi");
        }
    }
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tmsr ICC_DIR_EL1, %0\n\tisb" :: "r"(iar));
}
#endif

/* ---- the bystander, VM0 vCPU0 ---- */
static volatile unsigned long by_ticks, by_stray;

#if XVM_ID == 0
void svm_irq_handler(void)
{
    unsigned long iar, freq;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    if ((iar & 0xFFFFFFUL) == 1023UL)
        return;
    if ((iar & 0xFFFFFFUL) == 27UL) {
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        __asm__ volatile("msr cntv_tval_el0, %0\n\tisb" :: "r"(freq / 1000UL));
        by_ticks++;
    } else {
        by_stray++;
    }
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tmsr ICC_DIR_EL1, %0\n\tisb" :: "r"(iar));
}
#endif

/* x19..x28 hold a pattern across a spin long enough to be switched out */
static unsigned long gpr_check(void)
{
    unsigned long bad;

    __asm__ volatile(
        ".irp i,19,20,21,22,23,24,25,26,27,28\n\t"
        "mov x\\i, #\\i\n\tmovk x\\i, #0xB5B5, lsl #48\n\t"
        ".endr\n\t"
        "mov x9, #20000\n"
        "1:\tsubs x9, x9, #1\n\tb.ne 1b\n\t"
        "mov %0, #0\n\t"
        ".irp i,19,20,21,22,23,24,25,26,27,28\n\t"
        "mov x9, #\\i\n\tmovk x9, #0xB5B5, lsl #48\n\t"
        "cmp x9, x\\i\n\tcinc %0, %0, ne\n\t"
        ".endr"
        : "=&r"(bad) :: "x9", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26",
          "x27", "x28", "cc");
    return bad;
}

/* VM1's online vCPUs: HC_VM_QUERY, of another VM for the Service VM only */
static unsigned long vm1_online(void)
{
    register unsigned long x0 __asm__("x0") = SVM_HC(HC_VM_QUERY);
    register unsigned long x1 __asm__("x1") = 1UL;

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1) :: "x2", "x3", "memory");
    return x0 == 0UL ? (x1 >> 17) & 0x7FFFUL : 0UL;
}

static void bystander(void)
{
    unsigned long freq, t0, last, t, gap = 0, tp, tpro, bad = 0, n, ms;
    int seen = 0, ended = 0;

    svm_gic_el1_init();
    __asm__ volatile("msr cpacr_el1, %0\n\tisb" :: "r"(3UL << 20));
    fp_stamp(BY_SEED, 0, 0);
    __asm__ volatile("msr tpidr_el1, %0\n\tmsr tpidrro_el0, %1" :: "r"(BY_SEED + 1UL),
                     "r"(BY_SEED + 2UL));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("msr cntv_tval_el0, %0\n\tmsr cntv_ctl_el0, %1\n\tisb"
                     :: "r"(freq / 1000UL), "r"(1UL));
    __asm__ volatile("msr daifclr, #2");
    t0 = last = now();
    do {
        bad += gpr_check() + fp_check(BY_SEED, 0, 0);
        __asm__ volatile("mrs %0, tpidr_el1\n\tmrs %1, tpidrro_el0" : "=r"(tp), "=r"(tpro));
        bad += (tp != BY_SEED + 1UL) + (tpro != BY_SEED + 2UL);
        n = vm1_online();
        seen |= n == VM1_VCPUS;
        ended = seen && n < VM1_VCPUS;          /* VM1's vCPU1 is off: its fuzz is over */
        t = now();
        if (t - last > gap)
            gap = t - last;
        last = t;
    } while (!ended && t - t0 < GFUZZ_SECS * freq);
    __asm__ volatile("msr daifset, #2\n\tmsr cntv_ctl_el0, xzr\n\tisb");
    ms = (t - t0) * 1000UL / freq;
    svm_puts("BYSTANDER: ");
    putdec(ms);
    svm_puts(ended ? " ms until VM1's vCPU1 was off, " : " ms, VM1's vCPU1 still on, ");
    putdec(by_ticks);
    svm_puts(" timer interrupts, longest gap ");
    putdec(gap * 1000UL / freq);
    svm_puts(" ms\n");
    svm_puts(bad == 0UL && by_stray == 0UL && ended && by_ticks >= ms / 10UL && gap < freq
             ? "BYSTANDER: intact\n" : "BYSTANDER: BAD\n");
    svm_done(bad);
}

void SVM_ENTRY _start(void)
{
    if (XVM_ID == 0)
        bystander();
    svm_puts("GFUZZ: VM1 starts, seed ");
    puthex(GFUZZ_SEED);
    svm_puts("\n");
    if (svm_hvc4(0xC4000003UL, 1, (unsigned long)fz_secondary, 0) != 0UL)
        svm_puts("GFUZZ: FAIL CPU_ON\n");
    fuzz_vcpu();
}
