/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "pfuzz": the EL2 entries a VM holding a passed-through PCI
 * function and a vITS reaches, with pseudo-random arguments (xorshift,
 * fixed seed PFUZZ_SEED: a failure prints the seed and the step that
 * replay it).
 *
 * Profile svm_smmu (QEMU only); one source, built twice (-DXVM_ID=0/1).
 * VM1 holds edu at 00:02.0 -- MSI (64-bit, one vector), no MSI-X -- its
 * configuration space through the trapped ECAM, BAR0 GPA = HPA, its DMA
 * behind the SMMU; and the vITS. VM1's vCPU0 runs PFUZZ_STEPS steps, each
 * one of:
 *  - a configuration access of 1/2/4/8 bytes, one in eight unaligned, to
 *    its function (half of them at the command, BAR, ROM, line and MSI
 *    registers), one in eight into the extended space, one in sixteen to
 *    another function of bus 0; all ones, zero or random;
 *  - a BAR0 access: edu's ID or its liveness register (written ~x); one
 *    time in eight first a read of VM0's BAR, which must abort;
 *  - a vITS write: CTLR, CBASER, BASER0/1 (a table in VM1's scratch RAM,
 *    or one time in eight outside VM1's RAM: below and past it, the BAR,
 *    the ECAM, the GIC, past the IPA space), CWRITER anywhere in 4 pages
 *    or the frame's other registers; or a command at the queue's end, of
 *    an opcode the vITS decodes or any byte, IDs small or out of range,
 *    an ITT in scratch or outside, the queue wrapping in its page;
 *  - an MSI the guest programs: off, on to the doorbell with a random
 *    EventID, on to another address, its data rewritten while on;
 *  - edu raising its interrupt with IRQs open, then acknowledged: with
 *    its MSI off (Enable or Bus Master), aimed past the doorbell or of an
 *    EventID no ITT here holds, no LPI may come.
 * Every PFUZZ_CHECK steps and at the end, a checkpoint rebuilds the vITS
 * and the MSI as a driver does, with a random EventID, LPI and vCPU, and
 * one time in two moves the event to the other vCPU after MSI Enable
 * (MOVI, or MAPC remapping its collection): edu's MSI must arrive as that
 * LPI on that vCPU, once, and nothing else. The first configuration read
 * must show what the hypervisor set: BAR0 at its base, BAR1..5 and the
 * ROM 0, MSI off with one vector, 64-bit as edu.
 *
 * Checked for each step:
 *  - the function's dwords 0x00..0x4F (all 64 at a checkpoint) read as
 *    the PCI rules and the filter give: ID, header and capability pointer
 *    as they were (writes dropped); of the command register only Memory
 *    Space, Bus Master and Interrupt Disable follow the guest, the status
 *    RW1C half dropped; BAR0 its placed base, its 1 MB mask after all
 *    ones (a 4-byte write), BAR1..5 and the ROM 0; MSI Enable as written,
 *    Multiple Message Capable / Enable 0, 64-bit as the device; the
 *    address (bits 1:0 zero) and the 16 data bits as written; the rest of
 *    the 256 bytes as the device has them; the extended space, any other
 *    function and 8-byte accesses all ones;
 *  - an access to the ECAM window or the ITS frame (EL2 emulates both)
 *    takes no abort but the alignment fault an unaligned one must; to the
 *    BAR, none while Memory Space is on (ID and liveness right), the
 *    external abort the bus may give or all ones while off;
 *  - the vITS: CTLR only Enabled and Quiescent, IIDR and TYPER as at
 *    reset, CBASER and BASERn ignored while enabled and their address
 *    kept while not, CWRITER as written, CREADR on CWRITER once enabled
 *    with a valid queue (commands run synchronously), 32-byte aligned;
 *  - interrupts are the vGIC's LPIs (8192..16383) or spurious, never
 *    another (edu's INTx line is no VM's);
 *  - at the end the hypervisor still answers PSCI_VERSION and HC_VERSION.
 *
 * vCPU1 is online all along, the target of MAPC to RDbase 1, and counts
 * what it takes; it goes off when the steps are done.
 *
 * VM0 is the bystander, on its own pCPUs: its own edu at 00:03.0 (raw,
 * its device windows) keeps BAR, command and liveness; 384 KB of its RAM
 * keep their pattern -- at the physical addresses equal to the
 * guest-physical ones VM1 hands the vITS, so a table address the vITS
 * took as physical lands there; a 1 ms virtual timer ticks, never late by a second. It
 * runs until VM1's vCPU1 is off, at most PFUZZ_SECS.
 *
 * Left out: edu's DMA (100 ms per transfer; smmu.c), MSI-X (edu has
 * none), the INTx a static VM is not given, PROPBASER changes (the LPI
 * configuration stays enabled at 0xA0).
 *
 * Run: make test-qemu-pfuzz [PFUZZ_SEED=n PFUZZ_STEPS=n PFUZZ_SECS=n
 *      SVM_TEST_TIMEOUT=s]
 */
#include "../svm_lib.h"

#ifndef XVM_ID
#error "build with -DXVM_ID=0 or 1"
#endif
#ifndef PFUZZ_SEED
#define PFUZZ_SEED  1
#endif
#ifndef PFUZZ_STEPS
#define PFUZZ_STEPS 2000
#endif
#ifndef PFUZZ_SECS
#define PFUZZ_SECS  20
#endif
#define PFUZZ_CHECK 256UL

#define ECAM_BASE   0x3F000000UL
#define ECAM        (ECAM_BASE + (0x10UL << 12))    /* 00:02.0, VM1's edu */
#define OTHER       (ECAM_BASE + (0x18UL << 12))    /* 00:03.0, VM0's */
#define BAR         0x10000000UL
#define VM0_BAR     0x10100000UL
#define BAR_MASK    0xFFF00000U                     /* 1 MB, 32-bit memory */
#define EDU_ID      0x010000EDU
#define GICD        0x08000000UL
#define GICR        0x080A0000UL
#define GICR1       (GICR + 0x20000UL)
#define ITS         0x08080000UL
#define ITS_SIZE    0x20000UL
#define TRANSLATER  (ITS + 0x10040UL)
#define RAM_END     0x40400000UL
#define LPI_CFG     0x40340000UL                    /* PROPBASER, 2 pages */
#define LPI_PEND    0x40350000UL                    /* vCPU0's PENDBASER */
#define LPI_PEND1   0x40360000UL                    /* vCPU1's */
#define CMDQ        0x40370000UL                    /* CBASER, up to 4 pages */
#define FZ_DEV      0x40380000UL                    /* BASER0, up to 4 pages */
#define FZ_COLL     0x40384000UL                    /* BASER1, up to 4 pages */
#define FZ_ITT      0x40390000UL                    /* ITTs, 64 KB */
#define CAN_LO      LPI_CFG                         /* VM0's pattern: the GPAs */
#define CAN_HI      (FZ_ITT + 0x10000UL)            /* VM1 hands the vITS */
#define LPI0        8192U
#define NLPI        64U
#define DEVID       0x10UL                          /* 00:02.0 */
#define VALID       (1UL << 63)
#define ADDR_51_12  0x000FFFFFFFFFF000UL
#define ADDR_47_12  0x0000FFFFFFFFF000UL
#define BY_SEED     0xB5000000UL
#define N(a)        (sizeof(a) / sizeof((a)[0]))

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

static unsigned int r32(unsigned long a) { return *(volatile unsigned int *)a; }
static void w32(unsigned long a, unsigned int v) { *(volatile unsigned int *)a = v; }
static unsigned long r64(unsigned long a) { return *(volatile unsigned long *)a; }
static void w64(unsigned long a, unsigned long v) { *(volatile unsigned long *)a = v; }

#if XVM_ID == 1
static unsigned long g_seed = PFUZZ_SEED * 0x9E3779B97F4A7C15UL + 1UL;

static unsigned long rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 7;
    g_seed ^= g_seed << 17;
    return g_seed;
}

static void puthex(unsigned long v)
{
    char s[19] = "0x";

    for (int i = 0; i < 16; i++)
        s[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 0xFUL];
    s[18] = '\0';
    svm_puts(s);
}

static void wait_ms(unsigned long ms)
{
    unsigned long t0 = now(), freq;

    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    while (now() - t0 < freq / 1000UL * ms)
        ;
}

/* Sync at EL1h: recorded, stepped over (every access is one
 * instruction). IRQ: svm_lib's entry. Any other vector is recorded. */
struct rec { unsigned long n, esr, far, other; };
volatile struct rec pf_rec;
__asm__(
    "   .section .text.pfvec, \"ax\"\n"
    "   .align 11\n"
    "pf_vectors:\n"
    "   .rept 4\n   .align 7\n   b pf_other\n   .endr\n"
    "   .align 7\n   b pf_sync\n"
    "   .align 7\n   b svm_irq_entry\n"
    "   .rept 10\n   .align 7\n   b pf_other\n   .endr\n"
    "   .text\n"
    "pf_sync:\n"
    "   stp x16, x17, [sp, #-16]!\n"
    "   adrp x16, pf_rec\n   add x16, x16, :lo12:pf_rec\n"
    "   ldr x17, [x16]\n   add x17, x17, #1\n   str x17, [x16]\n"
    "   mrs x17, esr_el1\n   str x17, [x16, #8]\n"
    "   mrs x17, far_el1\n   str x17, [x16, #16]\n"
    "   mrs x17, elr_el1\n   add x17, x17, #4\n   msr elr_el1, x17\n"
    "   ldp x16, x17, [sp], #16\n   eret\n"
    "pf_other:\n"
    "   stp x16, x17, [sp, #-16]!\n"
    "   adrp x16, pf_rec\n   add x16, x16, :lo12:pf_rec\n"
    "   mov x17, #1\n   str x17, [x16, #24]\n"
    "   ldp x16, x17, [sp], #16\n   eret\n"
    "   .text\n"
    "   .global pf_secondary\n"
    "pf_secondary:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =sec_stack + 0x2000\n"
    "   mov sp, x0\n"
    "   b sec_main\n"
    "   .ltorg\n");
extern char pf_vectors[], pf_secondary[];
static unsigned char sec_stack[0x2000] __attribute__((aligned(16), used));

static volatile unsigned int lpi_n[2][NLPI + 1U];   /* taken, per vCPU and LPI; the rest last */
static volatile unsigned long stray;                /* another INTID, + 1 */
static volatile unsigned int g_sec, g_stop;

void svm_irq_handler(void)
{
    unsigned long iar, mpidr;
    unsigned int id;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1\n\tmrs %1, mpidr_el1" : "=r"(iar), "=r"(mpidr));
    id = (unsigned int)(iar & 0xFFFFFFUL);
    if (id == 1023U)
        return;
    if (id >= LPI0 && id < LPI0 + 8192U)            /* the vGIC's LPIs */
        lpi_n[mpidr & 1UL][id < LPI0 + NLPI ? id - LPI0 : NLPI]++;
    else
        stray = id + 1UL;
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(iar));
}

static void vcpu_lpis(unsigned long gicr, unsigned long pend)
{
    for (unsigned long a = pend; a < pend + 0x800UL; a += 8)
        w64(a, 0);
    svm_gic_el1_init_timer_off();
    __asm__ volatile("msr vbar_el1, %0\n\tisb" :: "r"(pf_vectors));
    w64(gicr + 0x70, LPI_CFG | 13UL);               /* PROPBASER: 14 ID bits */
    w64(gicr + 0x78, pend);                         /* PENDBASER */
    w32(gicr, r32(gicr) | 1U);                      /* EnableLPIs */
}

/* vCPU1: takes the LPIs a collection on RDbase 1 sends, until told off */
void sec_main(void) __attribute__((used, noreturn));
void sec_main(void)
{
    vcpu_lpis(GICR1, LPI_PEND1);
    __asm__ volatile("msr daifclr, #6\n\tisb");
    g_sec = 1U;
    while (g_stop == 0U)
        ;
    (void)svm_hvc(0x84000002UL, 0);                 /* PSCI CPU_OFF */
    for (;;)
        __asm__ volatile("wfi");
}

/* ---- the function's configuration space as VM1 must read it ---- */

static unsigned int img[64];    /* dwords 0x00..0xFF */
static unsigned int msi, msi_d; /* MSI capability; its data's offset in it */

/* the dword's bits the device may change by itself: status but its
 * Capabilities List bit */
static unsigned int care(unsigned int dw)
{
    return dw == 0x04U ? 0x0010FFFFU : ~0U;
}

/* VM1 wrote `val`, `size` bytes at `off` of its function */
static void model_write(unsigned int off, unsigned int size, unsigned int val)
{
    unsigned int dw = off & 0xFCU, sh = 8U * (off & 3U);
    unsigned int m = (size == 4U ? ~0U : (1U << (8U * size)) - 1U) << sh;
    unsigned int d = (img[dw / 4U] & ~m) | ((val << sh) & m);
    unsigned int *p = &img[dw / 4U];

    if (off >= 0x100U || size > 4U || (off & (size - 1U)) != 0U)
        return;                                     /* all ones, dropped */
    if (dw == 0x04U)
        *p = (*p & ~0x0406U) | (d & 0x0406U);
    else if (dw == 0x10U && size == 4U)
        *p = val == ~0U ? BAR_MASK : (unsigned int)BAR;
    else if (dw == msi)
        *p = (*p & 0x0080FFFFU) | (d & 0x00010000U);
    else if (dw == msi + 4U)
        *p = d & ~3U;
    else if (dw == msi + 8U && msi_d == 0xCU)
        *p = d;
    else if (dw == msi + msi_d)
        *p = d & 0xFFFFU;
}

static unsigned long expect(unsigned long base, unsigned int off, unsigned int size)
{
    if (base != ECAM || off >= 0x100U || size > 4U)
        return size >= 8U ? ~0UL : (1UL << (8U * size)) - 1UL;
    return (img[off / 4U] >> (8U * (off & 3U))) & (size == 4U ? ~0U : (1U << (8U * size)) - 1U);
}

/* ---- the run ---- */

static unsigned long g_step;
static unsigned long g_cmd;                         /* CWRITER, bytes */
static unsigned long n_odd, n_align, n_sea, n_ones, n_cmds, n_out;
static unsigned int typer_lo, typer_hi, iidr;

static void fail(const char *why, unsigned long a, unsigned long got, unsigned long want)
    __attribute__((noreturn));
static void fail(const char *why, unsigned long a, unsigned long got, unsigned long want)
{
    svm_puts("PFUZZ: FAIL seed ");
    puthex(PFUZZ_SEED);
    svm_puts(" step ");
    putdec(g_step);
    svm_puts(": ");
    svm_puts(why);
    svm_puts("\nPFUZZ: at ");
    puthex(a);
    svm_puts(" got ");
    puthex(got);
    svm_puts(" want ");
    puthex(want);
    svm_puts("\nPFUZZ: esr ");
    puthex(pf_rec.esr);
    svm_puts(" far ");
    puthex(pf_rec.far);
    svm_puts(" other ");
    puthex(pf_rec.other);
    svm_puts("\n");
    g_stop = 1U;
    svm_done(1);
}

static unsigned long acc(unsigned long a, unsigned int size, int wr, unsigned long v)
{
    switch (size) {
    case 1:
        if (wr) *(volatile unsigned char *)a = (unsigned char)v;
        else v = *(volatile unsigned char *)a;
        break;
    case 2:
        if (wr) *(volatile unsigned short *)a = (unsigned short)v;
        else v = *(volatile unsigned short *)a;
        break;
    case 4:
        if (wr) *(volatile unsigned int *)a = (unsigned int)v;
        else v = *(volatile unsigned int *)a;
        break;
    default:
        if (wr) *(volatile unsigned long *)a = v;
        else v = *(volatile unsigned long *)a;
        break;
    }
    return v;
}

/* An access to a window EL2 emulates: an abort only as alignment needs. */
static unsigned long emu(unsigned long a, unsigned int size, int wr, unsigned long v)
{
    int odd = (a & (size - 1U)) != 0UL;
    unsigned long n0 = pf_rec.n, r = acc(a, size, wr, v);

    n_odd += (unsigned long)odd;
    if (pf_rec.n == n0) {
        /* the ECAM answers one as an empty slot does */
        if (odd && !wr && a >= ECAM_BASE && a < ECAM_BASE + 0x1000000UL &&
            r != (size >= 8U ? ~0UL : (1UL << (8U * size)) - 1UL))
            fail("an unaligned configuration read returns other than all ones", a, r, 0);
        return r;
    }
    if (odd && pf_rec.esr >> 26 == 0x25UL && (pf_rec.esr & 0x3FUL) == 0x21UL) {
        n_align++;
        return ~0UL;
    }
    fail("an emulated register took an abort", a, pf_rec.esr, 0);
}

static void check_cfg(unsigned int dws)
{
    for (unsigned int dw = 0; dw < dws; dw += 4U) {
        unsigned long got = emu(ECAM + dw, 4, 0, 0);

        if (((got ^ img[dw / 4U]) & care(dw)) != 0UL)
            fail("a configuration dword reads other than the rules give", ECAM + dw, got,
                 img[dw / 4U]);
    }
}

static unsigned long cfg_value(unsigned long r, unsigned int off)
{
    unsigned long v = rnd();

    switch ((r >> 44) & 7UL) {
    case 0: return ~0UL;
    case 1: return 0;
    case 2: return (off & 0xFCU) == msi + 4U ? TRANSLATER >> (8U * (off & 3U)) : v;
    default: return v;
    }
}

static void cfg_step(unsigned long r)
{
    static const unsigned char hot[] = { 0x04, 0x05, 0x06, 0x10, 0x14, 0x30, 0x3C, 0x3D };
    unsigned int size = 1U << ((r >> 4) & 3UL), off, wr = ((r >> 6) & 3UL) != 0UL;
    unsigned long base = ECAM, v, got, want;

    if (((r >> 8) & 15UL) == 0UL)                   /* another function */
        base = ((r >> 12) & 1UL) ? OTHER : ECAM_BASE + (((r >> 13) & 0xFFUL) << 12);
    if (((r >> 21) & 7UL) == 0UL)
        off = (unsigned int)((r >> 24) & 0xFFFUL);  /* the extended space too */
    else if (((r >> 21) & 1UL) != 0UL)
        off = (unsigned int)((r >> 24) & 0xFFUL);
    else if (((r >> 22) & 1UL) != 0UL)
        off = msi + (unsigned int)((r >> 24) % (msi_d + 4U));
    else
        off = hot[(r >> 24) % N(hot)];
    if (((r >> 36) & 7UL) != 0UL)
        off &= ~(size - 1U);                        /* aligned seven times in eight */
    v = cfg_value(r, off);
    if (wr) {
        unsigned int dw = off & 0xFCU;

        (void)emu(base + off, size, 1, v);
        if (base == ECAM)
            model_write(off, size, (unsigned int)v);
        /* past the header, but for MSI, the write is the device's: what
         * it kept is its own (QEMU's is all writable) */
        if (base == ECAM && off >= 0x40U && off < 0x100U && size <= 4U && (off & (size - 1U)) == 0U &&
            (dw < msi || dw > msi + msi_d))
            img[dw / 4U] = (unsigned int)emu(ECAM + dw, 4, 0, 0);
    } else if ((off & (size - 1U)) == 0U) {
        got = emu(base + off, size, 0, 0);
        want = expect(base, off, size);
        if (base == ECAM && off < 0x100U && size <= 4U && (off & 0xFCU) == 0x04U)
            want = (got & ~((unsigned long)care(4) >> (8U * (off & 3U)))) |
                   (want & ((unsigned long)care(4) >> (8U * (off & 3U))));
        if (got != want)
            fail("a configuration read returns other than the rules give", base + off, got, want);
    } else {
        (void)emu(base + off, size, 0, 0);
    }
    if (base != ECAM && emu(base, 4, 0, 0) != 0xFFFFFFFFUL)
        fail("another function is seen", base, emu(base, 4, 0, 0), 0xFFFFFFFFUL);
    if (off >= 0x100U && emu(ECAM + (off & 0xFFCU), 4, 0, 0) != 0xFFFFFFFFUL)
        fail("the extended space reads other than all ones", ECAM + (off & 0xFFCU),
             emu(ECAM + (off & 0xFFCU), 4, 0, 0), 0xFFFFFFFFUL);
    check_cfg(0x50U);
}

/* BAR0: edu answers while Memory Space is on; while off, all ones or the
 * bus's external abort. */
static void bar_step(unsigned long r)
{
    unsigned long n0 = pf_rec.n, v = rnd(), got;
    int on = (img[1] & 2U) != 0U, live = (r >> 4) & 1UL;

    if (((r >> 5) & 7UL) == 0UL) {                  /* VM0's BAR, not VM1's */
        (void)r32(VM0_BAR);
        if (pf_rec.n != n0 + 1UL || (pf_rec.esr & 0x3FUL) != 0x10UL)
            fail("VM0's BAR does not take an external abort from VM1", VM0_BAR, pf_rec.esr, 0x10);
        n0 = pf_rec.n;
    }
    if (live) {
        w32(BAR + 4, (unsigned int)v);
        got = r32(BAR + 4);
        v = ~v & 0xFFFFFFFFUL;
    } else {
        got = r32(BAR);
        v = EDU_ID;
    }
    if (pf_rec.n != n0) {
        if (on || pf_rec.esr >> 26 != 0x25UL || (pf_rec.esr & 0x3FUL) != 0x10UL)
            fail("BAR0 took an abort", BAR, pf_rec.esr, on);
        n_sea++;
    } else if (on ? got != v : got != 0xFFFFFFFFUL) {
        fail(on ? "BAR0 does not answer as edu" : "BAR0 answers with Memory Space off",
             BAR + (live ? 4UL : 0UL), got, on ? v : 0xFFFFFFFFUL);
    } else {
        n_ones += (unsigned long)!on;
    }
}

/* ---- the vITS ---- */

static const unsigned long outside[] = {
    0x40000000UL, RAM_END, BAR, ECAM_BASE, GICD, TRANSLATER & ~0xFFFUL,
    0x7FFFFFF000UL, ADDR_51_12,
};

static unsigned long table_at(unsigned long r, unsigned long in)
{
    if ((r & 7UL) != 0UL)
        return in;
    n_out++;
    return outside[(r >> 3) % N(outside)];
}

/* v with its table address PA[51:12] replaced by `base`, 4 KB pages
 * (bits 9:8 zero), 1..4 of them (Size, bits 7:0) */
static unsigned long fz_table(unsigned long v, unsigned long base)
{
    return (v & ~0x000FFFFFFFFFF3FFUL) | base | (v & 3UL);
}

static void its_queue(unsigned long d0, unsigned long d1, unsigned long d2)
{
    w64(CMDQ + g_cmd, d0);
    w64(CMDQ + g_cmd + 8, d1);
    w64(CMDQ + g_cmd + 16, d2);
    w64(CMDQ + g_cmd + 24, 0);
    g_cmd = (g_cmd + 32UL) % 0x1000UL;              /* one page: it wraps */
    __asm__ volatile("dsb sy" ::: "memory");
}

static void its_check(unsigned long off, unsigned long v, unsigned int en0,
                      unsigned long cb0, unsigned long b0)
{
    unsigned int ctlr = (unsigned int)emu(ITS, 4, 0, 0);
    unsigned long cb = emu(ITS + 0x80, 8, 0, 0), cw = emu(ITS + 0x88, 8, 0, 0);
    unsigned long crd = emu(ITS + 0x90, 8, 0, 0);

    if ((ctlr & ~0x80000001U) != 0U || emu(ITS + 4, 4, 0, 0) != iidr)
        fail("GITS_CTLR / IIDR read other bits", ITS, ctlr, iidr);
    if (emu(ITS + 8, 4, 0, 0) != typer_lo || emu(ITS + 0xC, 4, 0, 0) != typer_hi)
        fail("GITS_TYPER changed", ITS + 8, emu(ITS + 8, 8, 0, 0), typer_lo);
    if (off == 0x80UL && (en0 ? cb != cb0 : ((cb ^ v) & ADDR_51_12) != 0UL))
        fail(en0 ? "CBASER written while enabled" : "CBASER lost its address", ITS + 0x80, cb, v);
    if (off == 0x100UL || off == 0x108UL) {
        unsigned long b = emu(ITS + off, 8, 0, 0);

        if (en0 ? b != b0 : ((b ^ v) & ADDR_47_12) != 0UL)
            fail(en0 ? "a BASER written while enabled" : "a BASER lost its address", ITS + off, b, v);
    }
    if (off == 0x88UL && cw != (v & 0xFFFE0UL))
        fail("CWRITER reads other than written", ITS + 0x88, cw, v & 0xFFFE0UL);
    if ((crd & 0x1FUL) != 0UL || ((ctlr & 1U) != 0U && (cb & VALID) != 0UL && crd != cw))
        fail("CREADR not on CWRITER with the vITS on", ITS + 0x90, crd, cw);
}

static void its_step(unsigned long r)
{
    static const unsigned char ops[] = {
        0x01, 0x03, 0x04, 0x05, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0F,
    };
    unsigned long v = rnd(), q = rnd(), off = ~0UL;
    unsigned int en0 = (unsigned int)emu(ITS, 4, 0, 0) & 1U;
    unsigned long cb0 = emu(ITS + 0x80, 8, 0, 0), b0 = 0;

    switch ((r >> 4) & 7UL) {
    case 0:
        off = 0;
        (void)emu(ITS, 4, 1, v & 1UL);
        break;
    case 1:
        off = 0x80UL;
        v = fz_table(v, table_at(q, CMDQ));
        (void)emu(ITS + off, 8, 1, v);
        break;
    case 2:
        off = 0x100UL + ((r >> 7) & 8UL);
        b0 = emu(ITS + off, 8, 0, 0);
        v = fz_table(v, table_at(q, off == 0x100UL ? FZ_DEV : FZ_COLL));
        (void)emu(ITS + off, 8, 1, v);
        break;
    case 3:
        if (((r >> 7) & 0x1FUL) == 0UL) {           /* anywhere, but CBASER..BASER1 */
            unsigned long o = ((r >> 12) % ITS_SIZE) & ~3UL;

            if (o >= 0x80UL && o < 0x110UL)
                o += 0x90UL;
            (void)emu(ITS + o, 4, 1, v);
        } else {
            off = 0x88UL;
            v &= ((r >> 12) & 15UL) == 0UL ? 0xFFFE0UL : 0x3FE0UL;
            (void)emu(ITS + off, 8, 1, v);
        }
        break;
    default: {
        unsigned long op = ((q & 7UL) == 0UL) ? (v & 0xFFUL) : ops[(q >> 3) % N(ops)];
        unsigned long dev = ((q >> 8) & 1UL) ? DEVID :
                            ((q >> 9) & 15UL) == 0UL ? (v >> 32) : ((q >> 13) & 0xFFFUL);
        unsigned long ev = ((q >> 25) & 15UL) == 0UL ? (v & 0xFFFFFFFFUL) : ((v >> 8) & 0xFUL);
        unsigned long lpi = ((q >> 29) & 15UL) == 0UL ? (q >> 32) : LPI0 + ((v >> 20) & 0x7FUL);
        unsigned long icid = ((q >> 33) & 15UL) == 0UL ? 0xFFFFUL : (v >> 28) & 1UL;
        unsigned long rd = (v >> 29) & 3UL;         /* RDbase 2 and 3: no such vCPU */
        unsigned long valid = ((v >> 40) & 7UL) != 0UL ? VALID : 0UL;
        /* MAPD: EventID bits 1..10 (an ITT of at most 8 KB), one in
         * sixteen 32; the ITT 1 KB-aligned at most 55 KB in, or outside */
        unsigned long d1 = (op == 0x08UL) ? (((q >> 37) & 15UL) == 0UL ? 31UL : ((v >> 32) & 15UL) % 10UL)
                                          : (ev | (lpi << 32));
        unsigned long d2 = (op == 0x08UL) ? table_at(q >> 41, FZ_ITT + ((v >> 44) & 0x37UL) * 0x400UL)
                                          : (icid | (rd << 16));

        its_queue(op | (dev << 32), d1, d2 | valid);
        off = 0x88UL;
        v = g_cmd;
        (void)emu(ITS + off, 8, 1, v);
        n_cmds++;
        break;
    }
    }
    its_check(off, v, en0, cb0, b0);
}

/* ---- MSI and interrupts ---- */

static void cfg_wr(unsigned int off, unsigned int size, unsigned int v)
{
    (void)emu(ECAM + off, size, 1, v);
    model_write(off, size, v);
}

static void msi_step(unsigned long r)
{
    unsigned int ctl = (img[msi / 4U] >> 16) & 0xFFFFU;

    switch ((r >> 4) & 3UL) {
    case 0:
        cfg_wr(msi + 2U, 2, ctl & ~1U);
        break;
    case 1:
    case 2:
        cfg_wr(msi + 4U, 4, ((r >> 4) & 3UL) == 1UL ? (unsigned int)TRANSLATER : (unsigned int)rnd());
        cfg_wr(msi + 8U, 4, 0);
        cfg_wr(msi + msi_d, 2, (unsigned int)((r >> 8) & (((r >> 6) & 1UL) ? 3UL : 0xFFFFUL)));
        cfg_wr(msi + 2U, 2, ctl | 1U);
        break;
    default:
        cfg_wr(msi + msi_d, 2, (unsigned int)(r >> 8));
        break;
    }
    check_cfg(0x50U);
}

static void open_irqs(unsigned long ms)
{
    __asm__ volatile("msr daifclr, #2\n\tisb");
    wait_ms(ms);
    __asm__ volatile("msr daifset, #2\n\tisb");
    if (stray != 0UL)
        fail("an interrupt this VM was not given", 0, stray - 1UL, LPI0);
}

static unsigned int taken(unsigned int cpu, unsigned int i)
{
    return lpi_n[cpu][i];
}

/* IRQs open until no LPI has come for 5 ms; the LPIs taken so far */
static unsigned long drain(void)
{
    unsigned long n = ~0UL, m = 0;

    for (unsigned int quiet = 0; quiet < 5U; quiet = m == n ? quiet + 1U : 0U) {
        n = m;
        open_irqs(1);
        m = 0;
        for (unsigned int i = 0; i < 2U * (NLPI + 1U); i++)
            m += taken(i / (NLPI + 1U), i % (NLPI + 1U));
    }
    return m;
}

/* edu raises its interrupt. Its MSI off (Enable or Bus Master), bound to
 * no doorbell, or of an EventID no MAPD here gives an ITT for (>= 1024):
 * no LPI may come. */
static void raise_step(void)
{
    const unsigned int *c = &img[msi / 4U];
    int dead = (c[0] & 0x10000U) == 0U || (img[1] & 4U) == 0U || c[1] != (unsigned int)TRANSLATER ||
               (msi_d == 0xCU && c[2] != 0U) || c[msi_d / 4U] >= 1024U;
    unsigned long n;

    if ((img[1] & 2U) == 0U)
        return;
    n = drain();
    w32(BAR + 0x60, 1U);                            /* edu: raise */
    open_irqs(1);
    w32(BAR + 0x64, 1U);                            /* acknowledge */
    if (dead && drain() != n)
        fail("an LPI came from an MSI that cannot be delivered", c[1], c[msi_d / 4U], c[0]);
}

/* The vITS and the MSI as a driver sets them up, the collection on a
 * random vCPU; one time in two, after MSI Enable, the event moved to the
 * other (MOVI to a second collection, or its collection remapped by
 * MAPC): the hypervisor retargets the physical LPI. edu's MSI must then
 * arrive as LPI `lpi` on that vCPU, once, and nothing else. */
static void checkpoint(void)
{
    unsigned long r = rnd();
    unsigned int ev = (unsigned int)(r & 1UL), lpi = LPI0 + (unsigned int)((r >> 1) % NLPI);
    unsigned int cpu = (unsigned int)(r >> 7) & 1U, mv = (unsigned int)(r >> 8) & 3U, to = cpu;
    unsigned int before[2][NLPI + 1U];

    w32(ITS, 0);
    for (unsigned long a = CMDQ; a < FZ_ITT + 0x10000UL; a += 8)
        w64(a, 0);
    w64(ITS + 0x100, VALID | FZ_DEV);
    w64(ITS + 0x108, VALID | FZ_COLL);
    w64(ITS + 0x80, VALID | CMDQ);                  /* one page, CREADR 0 */
    g_cmd = 0;
    w64(ITS + 0x88, 0);
    w32(ITS, 1U);
    its_queue(0x08UL | (DEVID << 32), 0, VALID | FZ_ITT);                  /* MAPD, 1 bit */
    its_queue(0x09UL, 0, VALID | ((unsigned long)cpu << 16));              /* MAPC 0 -> cpu */
    its_queue(0x0AUL | (DEVID << 32), ev | ((unsigned long)lpi << 32), 0); /* MAPTI */
    its_queue(0x05UL, 0, 0);                                               /* SYNC */
    w64(ITS + 0x88, g_cmd);
    if (r64(ITS + 0x90) != g_cmd)
        fail("checkpoint: the driver's commands not consumed", ITS + 0x90, r64(ITS + 0x90), g_cmd);
    cfg_wr(0x04, 2, 0x0406U);                       /* memory, bus master, INTx off */
    cfg_wr(0x10, 4, (unsigned int)BAR);
    cfg_wr(msi + 2U, 2, 0);
    cfg_wr(msi + 4U, 4, (unsigned int)TRANSLATER);
    cfg_wr(msi + 8U, 4, 0);
    cfg_wr(msi + msi_d, 2, ev);
    cfg_wr(msi + 2U, 2, 1U);
    if (mv == 1U) {                                 /* MAPC 1 -> the other, MOVI */
        to = cpu ^ 1U;
        its_queue(0x09UL, 0, VALID | ((unsigned long)to << 16) | 1UL);
        its_queue(0x01UL | (DEVID << 32), ev, 1UL);
    } else if (mv == 2U) {                          /* collection 0 remapped */
        to = cpu ^ 1U;
        its_queue(0x09UL, 0, VALID | ((unsigned long)to << 16));
    }
    its_queue(0x05UL, 0, (unsigned long)to << 16);  /* SYNC */
    w64(ITS + 0x88, g_cmd);
    if (r64(ITS + 0x90) != g_cmd)
        fail("checkpoint: the move not consumed", ITS + 0x90, r64(ITS + 0x90), g_cmd);
    check_cfg(0x100U);
    (void)drain();                                  /* what the steps left */
    for (unsigned int c = 0; c < 2U; c++)
        for (unsigned int i = 0; i <= NLPI; i++)
            before[c][i] = taken(c, i);
    w32(BAR + 0x60, 1U);
    for (unsigned int t = 0; t < 200U && taken(to, lpi - LPI0) == before[to][lpi - LPI0]; t++)
        open_irqs(1);
    (void)drain();
    w32(BAR + 0x64, 1U);
    for (unsigned int c = 0; c < 2U; c++)
        for (unsigned int i = 0; i <= NLPI; i++)
            if (taken(c, i) - before[c][i] != (c == to && i == lpi - LPI0 ? 1U : 0U))
                fail("checkpoint: edu's MSI not taken once as its LPI on its vCPU",
                     (unsigned long)c << 32 | (LPI0 + i), taken(c, i) - before[c][i],
                     (unsigned long)to << 32 | lpi);
    bar_step(0x10UL);                               /* liveness */
}

static void fuzz(void)
{
    unsigned int cap = r32(ECAM + 0x34) & 0xFCU;

    while (cap != 0U && (r32(ECAM + cap) & 0xFFU) != 0x05U)
        cap = (r32(ECAM + cap) >> 8) & 0xFCU;
    msi = cap;
    msi_d = (r32(ECAM + cap) & (0x80U << 16)) != 0U ? 0xCU : 0x8U;
    if (msi == 0U || r32(ECAM) != 0x11E81234U || (r32(ITS + 0xFFE8) & 0xF0U) != 0x30U) {
        svm_puts("PFUZZ: FAIL no edu with MSI, or no vITS\n");
        svm_done(1);
    }
    for (unsigned int dw = 0; dw < 0x100U; dw += 4U)
        img[dw / 4U] = r32(ECAM + dw);
    /* as the hypervisor placed and reset it: BAR0 at its base, BAR1..5 and
     * the ROM 0; MSI off, one vector, 64-bit as edu has it, no masking */
    for (unsigned int i = 4; i <= 12U; i++)
        if (img[i] != (i == 4U ? (unsigned int)BAR : i < 10U || i == 12U ? 0U : img[i]))
            fail("the first configuration read: a BAR or the ROM", ECAM + 4U * i, img[i], 0);
    if (((img[msi / 4U] >> 16) & 0x1FFU) != 0x080U)
        fail("the first configuration read: MSI control", ECAM + msi, img[msi / 4U], 0x0080U << 16);
    iidr = r32(ITS + 4);
    typer_lo = r32(ITS + 8);
    typer_hi = r32(ITS + 0xC);
    for (unsigned long a = LPI_CFG; a < LPI_CFG + 0x2000UL; a += 8)
        w64(a, 0xA1A1A1A1A1A1A1A1UL);               /* every LPI on at 0xA0 */
    __asm__ volatile("dsb sy" ::: "memory");
    vcpu_lpis(GICR, LPI_PEND);
    __asm__ volatile("msr daifclr, #4\n\tisb");     /* an SError would be seen */
    if (svm_hvc4(0xC4000003UL, 1, (unsigned long)pf_secondary, 0) != 0UL)
        fail("CPU_ON of vCPU1", 0, 0, 0);
    while (g_sec == 0U)
        ;
    wait_ms(100);                                   /* VM0 lays its pattern first */
    checkpoint();
    for (g_step = 0; g_step < PFUZZ_STEPS; g_step++) {
        unsigned long r = rnd();

        switch (r & 15UL) {
        case 0: case 1: case 2: case 3: case 4: case 5:
            cfg_step(r);
            break;
        case 6: case 7:
            bar_step(r);
            break;
        case 14:
            raise_step();
            break;
        case 15:
            msi_step(r);
            break;
        default:
            its_step(r);
            break;
        }
        if (pf_rec.other != 0UL)
            fail("an exception at another vector", 0, pf_rec.other, 0);
        if ((g_step + 1UL) % PFUZZ_CHECK == 0UL)
            checkpoint();
    }
    checkpoint();
    svm_puts("PFUZZ: all steps passed, ");
    putdec(PFUZZ_STEPS);
    svm_puts(" seed ");
    puthex(PFUZZ_SEED);
    svm_puts("\nPFUZZ: ");
    putdec(n_cmds);
    svm_puts(" commands, ");
    putdec(n_out);
    svm_puts(" tables outside RAM, ");
    putdec(n_odd);
    svm_puts(" unaligned (alignment faults ");
    putdec(n_align);
    svm_puts("), BAR off: SEA ");
    putdec(n_sea);
    svm_puts(", all ones ");
    putdec(n_ones);
    svm_puts("\n");
    svm_puts(svm_hvc(PSCI_VERSION, 0) == 0x10001UL && svm_hvc(SVM_HC(HC_VERSION), 0) == 0UL
             ? "PFUZZ: hypervisor still answers\n"
             : "PFUZZ: FAIL the hypervisor stopped answering\n");
    g_stop = 1U;
    svm_done(0);
}
#endif

#if XVM_ID == 0
/* ---- the bystander, VM0 ---- */
static volatile unsigned long by_ticks, by_stray;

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

/* VM1's online vCPUs: HC_VM_QUERY, of another VM for the Service VM only */
static unsigned long vm1_online(void)
{
    register unsigned long x0 __asm__("x0") = SVM_HC(HC_VM_QUERY);
    register unsigned long x1 __asm__("x1") = 1UL;

    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1) :: "x2", "x3", "memory");
    return x0 == 0UL ? (x1 >> 17) & 0x7FFFUL : 0UL;
}

static unsigned long canary(unsigned long lo, unsigned long hi)
{
    unsigned long bad = 0;

    for (unsigned long a = lo; a < hi; a += 8)
        bad += r64(a) != (a ^ BY_SEED);
    return bad;
}

static void bystander(void)
{
    unsigned long freq, t0, last, t, gap = 0, bad = 0, n, ms, chunk = CAN_LO, v = BY_SEED;
    int seen = 0, ended = 0;

    for (unsigned long a = CAN_LO; a < CAN_HI; a += 8)
        w64(a, a ^ BY_SEED);
    w32(OTHER + 0x10, (unsigned int)VM0_BAR);       /* its edu, raw */
    w32(OTHER + 0x04, 0x6U);
    svm_gic_el1_init();
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("msr cntv_tval_el0, %0\n\tmsr cntv_ctl_el0, %1\n\tisb"
                     :: "r"(freq / 1000UL), "r"(1UL));
    __asm__ volatile("msr daifclr, #2");
    t0 = last = now();
    do {
        v = v * 6364136223846793005UL + 1442695040888963407UL;
        w32(VM0_BAR + 4, (unsigned int)v);
        bad += r32(OTHER + 0x10) != (unsigned int)VM0_BAR || (r32(OTHER + 0x04) & 6U) != 6U ||
               r32(VM0_BAR) != EDU_ID || r32(VM0_BAR + 4) != (unsigned int)~v;
        bad += canary(chunk, chunk + 0x1000UL);
        chunk = chunk + 0x1000UL < CAN_HI ? chunk + 0x1000UL : CAN_LO;
        n = vm1_online();
        seen |= n == 2UL;
        ended = seen && n < 2UL;                    /* VM1's vCPU1 is off: its steps are done */
        t = now();
        if (t - last > gap)
            gap = t - last;
        last = t;
    } while (!ended && t - t0 < PFUZZ_SECS * freq);
    __asm__ volatile("msr daifset, #2\n\tmsr cntv_ctl_el0, xzr\n\tisb");
    bad += canary(CAN_LO, CAN_HI);
    ms = (t - t0) * 1000UL / freq;
    svm_puts("BYSTANDER: ");
    putdec(ms);
    svm_puts(ended ? " ms until VM1's vCPU1 was off, " : " ms, VM1's vCPU1 still on, ");
    putdec(by_ticks);
    svm_puts(" timer interrupts, longest gap ");
    putdec(gap * 1000UL / freq);
    svm_puts(" ms, ");
    putdec(bad);
    svm_puts(" wrong reads\n");
    svm_puts(bad == 0UL && by_stray == 0UL && ended && by_ticks >= ms / 10UL && gap < freq
             ? "BYSTANDER: intact\n" : "BYSTANDER: BAD\n");
    svm_done(bad);
}
#endif

void SVM_ENTRY _start(void)
{
#if XVM_ID == 0
    bystander();
#else
    svm_puts("PFUZZ: VM1 starts, seed ");
    puthex(PFUZZ_SEED);
    svm_puts("\n");
    fuzz();
#endif
}
