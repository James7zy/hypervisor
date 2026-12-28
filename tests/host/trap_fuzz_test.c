/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host fuzz: the whole of handle_exit() (vmexit.c and what it calls:
 * data_abort*, insn_decode, setway, vdebug, id_filter, smc_route, vpsci,
 * io_req) against a model written from the ARM ARM and KVM's rules, not
 * from the code under test.
 *
 * Every step makes one exit the hardware can take under EL2's trap
 * configuration, from a random guest state, and works out the only state
 * the vCPU may be in afterwards: GPRs, SP, PC, PSTATE, every system
 * register, the debug shadow, HCR_EL2 and the run state (struct want).
 * match() compares all of it, so an exit that does something else besides
 * shows too. What a device, the DM, the vGIC or a hypercall was handed is
 * checked beside it, and every 64 steps that no other vCPU changed.
 *
 * The inline asm runs on a table of registers by name (trap_fuzz_asm.h).
 * vGIC, scheduler, hypercalls, OP-TEE and guest RAM are stubs that record.
 * smc_forward() names registers x86 lacks: the Makefile cuts it out of a
 * copy of vmexit.c and checks what it cut.
 *
 * Directed cases first, on fixed inputs; then the fuzz, seeds 1 to 3.
 * TRAP_FUZZ_SEED runs that seed alone, TRAP_FUZZ_STEPS sets the steps,
 * TRAP_FUZZ_DIRECTED=0 leaves the directed cases out. A failure prints the
 * seed and the step that replay it, and only the first of its kind.
 *
 * Not modelled: accesses the architecture leaves CONSTRAINED UNPREDICTABLE
 * (writeback into the transfer register), CPU_ON / CPU_OFF / SYSTEM_* /
 * CPU_SUSPEND (vpsci_test), fault statuses that are EL2's or the
 * hardware's (they stop the vCPU by design), an unknown EC. The fuzz lets
 * a WFI yield or block; test_wfi_wake checks which.
 */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <types.h>
#include <printk.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <sched.h>
#include <io_req.h>
#include <mmio.h>
#include <hypercall.h>
#include <vgic.h>
#include <arch/sysreg.h>
#include "optee_med.h"
#include "id_fields.h"

void handle_exit(struct arch_regs *r, u64 esr);
void handle_irq_exit(void);

#define NV      3U                      /* CONFIG_NR_VMS */
#define NCPU    2U                      /* vCPUs per VM */
#define IL      (1ULL << 25)
#define NONE    (~0ULL)                 /* SMCCC NOT_SUPPORTED */
#define DEV     0x09000000ULL           /* one page of device, in every VM */
#define WIN     0x0A000000ULL           /* VM1's forward window, one page */
#define RAM_SZ  0x100000ULL
#define P_BTYPE (3ULL << 10)
#define P_IT    0x0600FC00ULL           /* AArch32 IT[1:0], IT[7:2] */

/* ---- random numbers and reports -------------------------------------------- */
static u64 seed, rs;
static u32 step;
static bool directed;

static u64 rnd(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs * 0x2545F4914F6CDD1DULL;
}

static u32 pick(u32 n) { return (u32)((rnd() >> 33) % n); }

struct vm vm[NV];
static struct vm_config cfg[NV];        /* vm[].config: rt changes at random */
const struct vm_config vm_configs[NV] = {
    [0] = { .mem_base = 0x40000000, .mem_size = RAM_SZ, .ram_pa = 0x80000000, .nr_vcpus = NCPU },
    [1] = { .mem_base = 0x40000000, .mem_size = RAM_SZ, .ram_pa = 0x90000000, .nr_vcpus = NCPU,
            .arch.fwd_win = { { WIN, 0x1000 } } },
    /* its RAM is pages of VM0's */
    [2] = { .load_order = VM_LOAD_POST_LAUNCHED, .mem_base = 0x40000000, .mem_size = RAM_SZ,
            .nr_vcpus = NCPU },
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];

static struct vcpu *V;                  /* the vCPU that exits */
static struct arch_regs before;
static u64 E;                           /* its ESR_EL2 */
static u32 insn_word;                   /* the word at its PC */

static struct { const char *what; u64 n; } kind[512];
static u32 nkind;
static u64 fails, checks;

static void bad(const char *what)
{
    u32 i = 0;

    fails++;
    while (i < nkind && strcmp(kind[i].what, what) != 0)
        i++;
    if (i == nkind) {
        if (nkind == sizeof(kind) / sizeof(kind[0]))
            return;
        kind[i].what = what;
        kind[i].n = 0;
        nkind++;
        printf("FAIL trap_fuzz: %s (%s %llu step %u, vm%u.%u esr 0x%llx pc 0x%llx -> 0x%llx "
               "spsr 0x%llx -> 0x%llx insn 0x%08x)\n", what, directed ? "directed" : "seed",
               (unsigned long long)seed, step, V->owner->id, V->vcpu_idx, (unsigned long long)E,
               (unsigned long long)before.elr_el2, (unsigned long long)V->regs.elr_el2,
               (unsigned long long)before.spsr_el2, (unsigned long long)V->regs.spsr_el2,
               insn_word);
    }
    kind[i].n++;
}

#define CHECK(c, what) do { checks++; if (!(c)) bad(what); } while (0)

/* What the run must reach, each class 1000 times a seed (main). */
enum { C_WFI, C_WFE, C_WFIT, C_WFI_STOPPED, C_HVC, C_SMC, C_SMC_FW, C_HCALL, C_DONE, C_ID,
       C_DFR0_PMU, C_SETWAY, C_TVM, C_SCTLR, C_CLEAN_VOID, C_ACTLR, C_PMR, C_CTLR, C_RPR, C_DIR,
       C_SGI, C_DEBUG, C_DCC, C_RAS, C_PMU, C_TRACE, C_IMPDEF, C_HIDDEN, C_ISV1, C_FWD,
       C_FWD_STOPPED, C_ISV0, C_ISV0_OK, C_IABT, C_DABT, C_CMO, C_LOOP, C_CP, C_CP_NOT,
       C_FEATURE, NC };
static const char *const class_name[NC] = {
    "wfi", "wfe", "wfit", "wfi-stopped", "hvc", "smc", "smc-fw", "hcall", "done", "id",
    "dfr0-pmu", "setway", "tvm", "sctlr", "clean-void", "actlr", "pmr", "ctlr", "rpr", "dir",
    "sgi", "debug", "dcc", "ras", "pmu/amu", "trace", "impdef", "hidden", "isv1", "fwd",
    "fwd-stopped", "isv0", "isv0-ok", "iabt", "dabt", "cmo", "vector-loop", "cp", "cp-cond",
    "feature" };
static u64 hits[NC];

/* ---- the system registers, by name ----------------------------------------- */
enum { R_ELR1, R_SPSR1, R_ESR1, R_FAR1, R_VBAR1, R_SCTLR1, R_PAR1, R_MDSCR1, R_ACTLR1, R_FAR2,
       R_HPFAR2, R_HCR2, R_VMCR2, R_VTR2, R_CNTV_CTL, R_DFR0, R_FIXED };
#define SR_MAX  256U
static char sr_name[SR_MAX][20] = {
    "elr_el1", "spsr_el1", "esr_el1", "far_el1", "vbar_el1", "sctlr_el1", "par_el1", "mdscr_el1",
    "actlr_el1", "far_el2", "hpfar_el2", "hcr_el2", "ich_vmcr_el2", "ich_vtr_el2", "cntv_ctl_el0",
    "s3_0_c0_c5_0" };
static u64 sr[SR_MAX], sr_want[SR_MAX];
static u32 nsr = R_FIXED;

static u32 sr_index(const char *n)
{
    /* two names, one register */
    if (strcasecmp(n, "s3_4_c12_c11_7") == 0)
        return R_VMCR2;
    if (strcasecmp(n, "id_aa64dfr0_el1") == 0)
        return R_DFR0;
    for (u32 i = 0; i < nsr; i++)
        if (strcasecmp(sr_name[i], n) == 0)
            return i;
    if (nsr == SR_MAX)
        abort();
    snprintf(sr_name[nsr], sizeof(sr_name[0]), "%s", n);
    sr[nsr] = sr_want[nsr] = rnd();
    return nsr++;
}

#define REG(i)      sr[i]
#define WANT_REG(i) sr_want[i]

/* AT S12E1R of the PC: the page it finds, and what it was asked */
static bool at_ok;
static u64 at_page, at_va;

void tfhw(const char *t, u64 *v);
void tfhw(const char *t, u64 *v)
{
    static struct { const char *t; u32 i; } seen[1024];   /* by the text's address */
    u32 h = (u32)((uintptr_t)t & 1023U);

    if (t[0] == '@') {
        at_va = *v;
        /* PAR_EL1: ATTR and PA, or F and a translation fault */
        REG(R_PAR1) = at_ok ? (at_page | (0xFFULL << 56)) : 0x9ULL;
        return;
    }
    if (seen[h].t != t) {
        seen[h].i = sr_index(t + 1);
        seen[h].t = t;
    }
    if (t[0] == 'r')
        *v = REG(seen[h].i);
    else
        REG(seen[h].i) = *v;
}

/* from the asm macros: tfhw(text, &value), every register kept */
__asm__(".text\n.globl tfhw_entry\n.type tfhw_entry,@function\ntfhw_entry:\n"
"push %rbp\nmov %rsp,%rbp\n"
"push %rax\npush %rcx\npush %rdx\npush %rsi\npush %rdi\npush %r8\npush %r9\npush %r10\npush %r11\n"
"sub $264,%rsp\nand $-16,%rsp\n"
".irp r,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\nmovaps %xmm\\r,16*\\r(%rsp)\n.endr\n"
"mov 16(%rbp),%rdi\nlea 24(%rbp),%rsi\ncld\ncall tfhw\n"
".irp r,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15\nmovaps 16*\\r(%rsp),%xmm\\r\n.endr\n"
"lea -72(%rbp),%rsp\n"
"pop %r11\npop %r10\npop %r9\npop %r8\npop %rdi\npop %rsi\npop %rdx\npop %rcx\npop %rax\n"
"pop %rbp\nret\n");

/* ---- the rest of EL2 -------------------------------------------------------- */
static jmp_buf run_loop;
static bool lr_pend, spi_pend, queued, delivering, tee, pmu_vm, fw_ok, map_fails;
static u32 raced;                       /* an SPI (1), an SGI (2) as the vCPU blocks */
static u32 n_block, n_yield, n_sgi, n_dir, n_hcall, n_upcall, n_fw, n_debug, n_map, n_unmap;
static u64 sgi_val, dir_val, hc_args[5], hc_ret, fw_x0, map_pa;
static s64 hc_rc;
static u32 hc_nr, ram_word;
static bool sgi_g1;
static const struct vm *hc_vm;
/* the whole-VM clean: chunks to come, where the next must start */
static u32 clean_left, n_clean;
static u64 clean_at;

int printk(const char *f, ...) { (void)f; return 0; }
void hv_restore(void) { longjmp(run_loop, 1); }
bool vgic_has_pending(struct vcpu *v)
{
    CHECK(v == V, "vGIC asked for another vCPU");
    return lr_pend;
}
bool vgic_spi_any(struct vcpu *v)
{
    CHECK(v == V, "vGIC asked for another vCPU");
    return spi_pend;
}
void vgic_deliver(struct vcpu *v, bool on)
{
    CHECK(v == V, "vGIC asked for another vCPU");
    delivering = on;
}
void vgic_sgi_trap(u64 val, bool g1) { n_sgi++; sgi_val = val; sgi_g1 = g1; }
void vgic_deactivate(u32 id) { n_dir++; dir_val = id; }
u32 vgic_running_prio(void) { return 0x5AU; }
void vgic_cpu_off(void) { }
void sched_yield_cur(void) { n_yield++; }
bool sched_queue_empty(u32 cpu) { (void)cpu; return !queued; }
void sched_enqueue(struct vcpu *v) { (void)v; }
void vcpu_arch_block(struct vcpu *v)
{
    n_block++;
    if (raced == 1U)
        spi_pend = true;
    else if (raced == 2U)
        v->arch.sgi_pending = 1U;
}
void vm_service_upcall(void) { n_upcall++; }
void vm_guest_stop(struct vm *m, u32 event) { (void)m; (void)event; }
void cpu_arch_kick(u32 pcpu) { (void)pcpu; }
bool vm_is_service(const struct vm *m) { return m->id == 0U; }
bool vm_tee_client(const struct vm *m) { (void)m; return tee; }
bool vm_arch_pmu(const struct vm *m)
{
    CHECK(m == V->owner, "another VM's PMU asked for");
    return pmu_vm;
}
s64 hypercall_dispatch(struct vm *m, u32 nr, const u64 args[5], u64 *ret)
{
    n_hcall++;
    hc_vm = m;
    hc_nr = nr;
    memcpy(hc_args, args, sizeof(hc_args));
    *ret = hc_ret;
    return hc_rc;
}
bool optee_mediate(u64 *x, u32 id, const struct optee_port *port)
{
    (void)port;
    CHECK(id == V->owner->id, "OP-TEE call for another VM");
    n_fw++;
    x[0] = fw_x0;
    return fw_ok;
}
void smc_forward(u64 *x, u16 client) { (void)x; (void)client; }
int stage2_ram_gpa2hpa(struct vm *m, u64 gpa, u64 *pa) { (void)m; (void)gpa; (void)pa; return -1; }
u64 *stage2_page_take(void) { return NULL; }
u64 stage2_clean_ram(struct vm *m, u64 ipa, u64 *done)
{
    CHECK(m == V->owner && ipa == clean_at, "a clean that skips or repeats a chunk");
    n_clean++;
    *done += 4096U;
    clean_at = clean_left != 0U ? ipa + 0x200000U : 0U;
    clean_left -= clean_left != 0U;
    return clean_at;
}
/* The window shows what a cached line held until it is cleaned. */
void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    (void)len;
    if (map_fails)
        return NULL;
    n_map++;
    map_pa = pa;
    ram_word = ~insn_word;
    return &ram_word;
}
void cpu_arch_dcache_clean(const void *p, size_t len)
{
    CHECK(p == &ram_word && len == 4U, "a clean of something else");
    ram_word = insn_word;
}
void cpu_arch_unmap_ram(void *p, size_t len) { (void)p; (void)len; n_unmap++; }
void vdebug_restore(const struct vdebug *d)
{
    CHECK(d == &V->arch.dbg, "another vCPU's debug registers made live");
    n_debug++;
    REG(R_MDSCR1) = d->oslk ? 0ULL : d->mdscr;
}

/* The device page. dev_fail: the access that fails, 4 for none. */
static struct { u64 addr, data; u8 size; bool wr; } dev[4];
static u32 ndev, dev_fail;
static u64 dev_out[2];

static int device(struct mmio_access *a, void *ctx)
{
    const u32 n = ndev++;

    (void)ctx;
    if (n >= 4U || n == dev_fail)
        return -1;
    dev[n].addr = a->addr;
    dev[n].size = a->size;
    dev[n].wr = a->is_write;
    dev[n].data = a->data;
    a->data = dev_out[n & 1U];
    return 0;
}

/* ---- one exit, and the state it must leave ---------------------------------- */
static struct want {
    struct arch_regs r;
    struct vdebug dbg;
    u64 hcr;
    enum vcpu_state st;
    bool left;                          /* back in the run loop, not in the guest */
} W;
static bool left;

/* The guest state is made: W starts as "nothing changed". */
static void begin(void)
{
    before = W.r = V->regs;
    W.dbg = V->arch.dbg;
    W.hcr = V->arch.hcr_el2;
    W.st = V->state;
    W.left = false;
    REG(R_HCR2) = W.hcr;
    memcpy(sr_want, sr, nsr * sizeof(sr[0]));
    n_block = n_yield = n_sgi = n_dir = n_hcall = n_upcall = n_fw = n_debug = 0;
    n_map = n_unmap = n_clean = ndev = 0;
}

static void go(u64 esr)
{
    E = esr;
    left = true;
    if (setjmp(run_loop) == 0) {
        handle_exit(&V->regs, esr);
        left = false;
    }
}

/* stopped: what to call it if the vCPU is not in the state it should be */
static void match(const char *stopped)
{
    const u64 diff = V->regs.spsr_el2 ^ W.r.spsr_el2;

    checks++;
    if (left != W.left || V->state != W.st) {
        bad(stopped);
        return;
    }
    CHECK(V->regs.elr_el2 == W.r.elr_el2, "PC");
    if (diff != 0U && (before.spsr_el2 & 0x10U) == 0U && diff == (before.spsr_el2 & P_BTYPE))
        bad("PSTATE.BTYPE kept past an emulated instruction");
    else
        CHECK(diff == 0U, "PSTATE");
    CHECK(memcmp(V->regs.x, W.r.x, sizeof(W.r.x)) == 0, "a general-purpose register");
    CHECK(V->regs.sp_el1 == W.r.sp_el1, "SP_EL1");
    CHECK(V->arch.hcr_el2 == W.hcr && REG(R_HCR2) == W.hcr, "HCR_EL2");
    CHECK(memcmp(&V->arch.dbg, &W.dbg, sizeof(W.dbg)) == 0, "the debug shadow");
    CHECK(delivering == ((V->arch.sw.act & 1U) == 0U), "interrupts off with no clean under way");
    for (u32 i = 0; memcmp(sr, sr_want, nsr * sizeof(sr[0])) != 0 && i < nsr; i++) {
        if (REG(i) != WANT_REG(i)) {
            static char what[SR_MAX][48];

            snprintf(what[i], sizeof(what[i]), "system register %s", sr_name[i]);
            bad(what[i]);
        }
    }
    checks += nsr;
}

/* Past the instruction. ITAdvance() of the ARM ARM; BTYPE is 0 after any
 * instruction but an indirect branch, SS after any. */
static void want_step(void)
{
    u64 p = before.spsr_el2 & ~(1ULL << 21);
    u32 len = 4;

    if ((p & 0x10U) == 0U) {
        p &= ~P_BTYPE;
    } else if ((p & 0x20U) != 0U) {
        u32 it = (u32)((p >> 25) & 3U) | (u32)((p >> 10) & 0x3FU) << 2;

        len = (E & IL) != 0U ? 4 : 2;
        it = (it & 7U) == 0U ? 0U : (it & 0xE0U) | ((it << 1) & 0x1FU);
        p = (p & ~P_IT) | (u64)(it & 3U) << 25 | (u64)(it >> 2) << 10;
    }
    W.r.elr_el2 = before.elr_el2 + len;
    W.r.spsr_el2 = p;
}

/* An exception to the guest's EL1, as KVM's enter_exception64. */
static void want_exception(u64 esr1)
{
    const u32 m = before.spsr_el2 & 0x1FU;
    u64 p = before.spsr_el2 & 0xF1400000ULL;            /* NZCV, DIT, PAN kept */

    WANT_REG(R_ELR1) = before.elr_el2;
    WANT_REG(R_SPSR1) = before.spsr_el2;
    WANT_REG(R_ESR1) = esr1;
    W.r.elr_el2 = REG(R_VBAR1) + (m == 5U ? 0x200U : m == 4U ? 0U : (m & 0x10U) != 0U ? 0x600U
                                                                                    : 0x400U);
    p |= (REG(R_SCTLR1) >> 23 & 1U) == 0U ? 1ULL << 22 : 0U;    /* SPAN clear: PAN */
    p |= (REG(R_SCTLR1) >> 44 & 1U) != 0U ? 1ULL << 12 : 0U;    /* DSSBS: SSBS */
    W.r.spsr_el2 = p | 0x3C5U;
}

/* a synchronous external abort; wnr: ISS.WnR of a data abort, else 0 */
static void want_sea(u64 far, u64 wnr)
{
    const u32 m = before.spsr_el2 & 0x1FU;
    const u64 ec = (E >> 26 & 0x3FU) | (m == 4U || m == 5U ? 1U : 0U);

    want_exception(ec << 26 | (E & IL) | wnr << 6 | 0x10U);
    WANT_REG(R_FAR1) = far;
}

static void want_gpr(u32 rt, u64 v)
{
    if (rt != 31U)
        W.r.x[rt] = v;
}

/* a register as the instruction reads it */
static u64 gpr(u32 rt) { return rt == 31U ? 0U : before.x[rt]; }

static bool a32(void) { return (V->regs.spsr_el2 & 0x10U) != 0U; }

/* ESR.IL of a trapped instruction: clear for a 16-bit T32 one */
static u64 il(void) { return a32() && (V->regs.spsr_el2 & 0x20U) != 0U && pick(2) != 0U ? 0U : IL; }

/* A random vCPU state; el: -1 any of EL0 and EL1, 0, 1; aarch32: EL0 too. */
static void state(int el, bool aarch32)
{
    /* NZCV TCO DIT UAO PAN SSBS ALLINT BTYPE DAIF */
    u64 p = rnd() & 0xF3C03FC0ULL;
    const u64 small = rnd() & rnd();    /* a quarter of the registers */

    V->regs.elr_el2 = rnd() & 0xFFFFFFFFFFFCULL;
    if (el <= 0 && aarch32 && pick(3) == 0U) {
        p = (p & ~P_IT) | (rnd() & 0x080F0200ULL) | 0x10U;      /* Q GE E, User */
        V->regs.elr_el2 &= 0xFFFFFFFCULL;
        if (pick(2) != 0U) {                                    /* T32, half in an IT block */
            const u32 it = pick(2) != 0U ? pick(15) << 4 | (1U + pick(15)) : 0U;

            p |= 0x20U | (u64)(it & 3U) << 25 | (u64)(it >> 2) << 10;
            V->regs.elr_el2 += 2U * pick(2);
        }
    } else {
        p |= el == 0 || (el < 0 && pick(3) == 0U) ? 0U : pick(4) != 0U ? 5U : 4U;
        if (pick(8) == 0U)
            V->regs.elr_el2 |= 0xFFFF000000000000ULL;
    }
    V->regs.spsr_el2 = p | (pick(4) == 0U ? 1ULL << 21 : 0U);
    for (u32 i = 0; i < 31U; i++)
        V->regs.x[i] = (small >> i & 1U) == 0U ? rnd() : rnd() >> 60;
    V->regs.sp_el1 = rnd() & ~15ULL;
    V->state = VCPU_RUNNING;
    V->io_wait.active = false;
    V->arch.sgi_pending = pick(8) == 0U;
    V->arch.timer_ppi_masked = pick(4) == 0U;
    V->arch.sw = (struct setway_clean){ 0 };
    REG(R_VBAR1) = rnd() & ~0x7FFULL;
    REG(R_SCTLR1) = rnd();
    REG(R_ELR1) = rnd();
    REG(R_SPSR1) = rnd();
    REG(R_ESR1) = rnd();
    REG(R_FAR1) = rnd();
    REG(R_PAR1) = rnd();
    REG(R_ACTLR1) = rnd();
    REG(R_VMCR2) = (u32)rnd();
    REG(R_VTR2) = (u32)rnd();
    REG(R_CNTV_CTL) = pick(8);
    REG(R_MDSCR1) = V->arch.dbg.oslk ? 0ULL : V->arch.dbg.mdscr;
    lr_pend = pick(4) == 0U;
    spi_pend = pick(6) == 0U;
    queued = pick(2) != 0U;
    tee = pick(2) != 0U;
    cfg[V->owner->id].rt = V->owner->id != 0U && pick(3) == 0U;
    pmu_vm = cfg[V->owner->id].rt && pick(4) != 0U;
    raced = 0;
    delivering = true;
    map_fails = false;
    at_ok = true;
    dev_fail = 4;
}

/* ---- WFI and WFIT ------------------------------------------------------------ */
/* own: the vCPU's timer can wake it. */
static void wfx(u64 esr, bool own)
{
    const u32 ti = esr & 3U;
    const bool stopped = V->state == VCPU_OFF;

    begin();
    go(esr);
    const bool wake = lr_pend || spi_pend || V->arch.sgi_pending != 0U;

    want_step();
    if (stopped) {                      /* by another pCPU meanwhile: it stays off */
        W.left = true;
        CHECK(n_yield == 0U && n_block == 0U, "a stopped vCPU queued or saved");
    } else if (ti == 0U || ti == 2U) {
        if (ti == 2U && V->state == VCPU_BLOCKED) {
            /* nothing arms its deadline */
            bad(own ? "WFIT blocks past its deadline, until the vCPU's own timer"
                    : "WFIT blocks with nothing to end it");
        }
        if (ti == 0U) {
            CHECK(V->state != VCPU_BLOCKED || !wake, "WFI blocks with an interrupt pending");
            CHECK(V->state != VCPU_RUNNING || wake, "WFI keeps the pCPU with nothing pending");
        }
        CHECK(V->state == VCPU_RUNNING || V->state == VCPU_RUNNABLE || V->state == VCPU_BLOCKED,
              "WFI stops the vCPU");
        CHECK((V->state == VCPU_RUNNABLE) == (n_yield == 1U), "RUNNABLE and not queued once");
        CHECK(V->state != VCPU_BLOCKED || n_block == 1U, "blocked and not saved");
        CHECK(V->state == VCPU_RUNNING || left, "a waiting vCPU goes on");
        W.st = V->state;
        W.left = left;
    }
    match("WFx stops the vCPU");
}

static void t_wfx(void)
{
    /* TI: WFI 0, WFE 1, WFIT 2, WFET 3. TWE is clear, so WFE and WFET do not
     * trap today; both may complete at any time. */
    static const u8 tis[8] = { 0, 0, 0, 0, 2, 2, 1, 3 };
    const u32 ti = tis[pick(8)];
    u64 esr;

    state(-1, ti < 2U);
    /* CV and COND = always: a failed condition need not trap */
    esr = 1ULL << 26 | il() | 0x01E00000U | ti;
    esr |= ti >= 2U ? (u64)pick(32) << 5 | 4U : 0U;             /* Rn, RV */
    raced = pick(4) == 0U ? 1U + pick(2) : 0U;
    if (ti == 0U && pick(8) == 0U) {
        V->state = VCPU_OFF;
        lr_pend = false;                /* listed: WFI ends before it looks */
        hits[C_WFI_STOPPED]++;
    }
    hits[ti == 0U ? C_WFI : ti == 2U ? C_WFIT : C_WFE]++;
    /* VENG1, and CNTV_CTL ENABLE without IMASK */
    wfx(esr, (REG(R_VMCR2) & 2U) != 0U && (REG(R_CNTV_CTL) & 3U) == 1U &&
             !V->arch.timer_ppi_masked);
}

/* ---- HVC and SMC ------------------------------------------------------------- */
/* PSCI 1.1 as this hypervisor has it, and SMCCC_VERSION (DEN 0022, 5.16) */
static const u32 psci_has[] = {
    0x84000000, 0x84000001, 0xC4000001, 0x84000002, 0x84000003, 0xC4000003, 0x84000004,
    0xC4000004, 0x84000006, 0x84000008, 0x84000009, 0x8400000A, 0x84000012, 0xC4000012,
    0x80000000 };

static u32 any_fid(void)
{
    static const u32 f[] = { 0x80000000, 0x80000001, 0x84000000, 0x84000004, 0xC4000004,
                             0x84000006, 0x8400000A, 0x84000050, 0x8600FF01, 0x8600FF03 };

    switch (pick(6)) {
    case 5:  return (u32)rnd() | 0x30000000U;           /* owners 48 to 63: a Trusted OS */
    case 0:
    case 1:  return f[pick(sizeof(f) / sizeof(f[0]))];
    case 2:  return pick(5) == 0U ? 0x86000000U | HC_GUEST_DONE : 0x86000000U | pick(0x600);
    case 3:  return (u32)rnd();
    default: return (u32)rnd() & 0xFF00FFFFU;
    }
}

/* CPU_SUSPEND, CPU_OFF, CPU_ON, SYSTEM_OFF, _RESET, _RESET2: vpsci_test */
static bool runs_elsewhere(u32 f)
{
    f &= ~0x40000000U;
    return (f >= 0x84000001U && f <= 0x84000003U) || f == 0x84000008U || f == 0x84000009U ||
           f == 0x84000012U;
}

/* AFFINITY_INFO: ON 0, OFF 1, ON_PENDING 2, INVALID_PARAMETERS -2 */
static u64 affinity(u64 aff, u32 level)
{
    if (level != 0U || aff >= NCPU)
        return (u64)-2;
    switch (V->owner->vcpu[aff].state) {
    case VCPU_OFF:        return 1;
    case VCPU_ON_PENDING: return 2;
    default:              return 0;
    }
}

/* x0 of the calls EL2 answers itself */
static u64 answer(u32 f)
{
    const u32 q = (u32)before.x[1];

    switch (f) {
    case 0x80000000: return 0x10001;    /* SMCCC 1.1 */
    case 0x80000001: return q == 0x80000000U || q == 0x80000001U ? 0U : NONE;
    case 0x84000000: return 0x10001;    /* PSCI 1.1 */
    case 0x84000004: return affinity(q, (u32)before.x[2]);
    case 0xC4000004: return affinity(before.x[1], (u32)before.x[2]);
    case 0x84000006: return 2;          /* no trusted OS to migrate */
    case 0x8400000A:
        for (u32 i = 0; i < sizeof(psci_has) / sizeof(psci_has[0]); i++)
            if (psci_has[i] == q)
                return 0;
        return NONE;
    default:         return NONE;
    }
}

static void t_call(bool smc)
{
    /* the UUID a4d543c5-cc61-4cd5-876c-3f8376988e3b, byte 0 in w0[7:0] */
    static const u32 uid[4] = { 0xC543D5A4U, 0xD54C61CCU, 0x833F6C87U, 0x3B8E9876U };
    u32 f;

    do
        f = any_fid();
    while (runs_elsewhere(f));
    const u32 oen = f >> 24 & 0x3FU;

    state(1, false);
    V->regs.x[0] = (rnd() << 32) | f;
    if ((f & ~0x40000000U) == 0x84000004U) {                    /* AFFINITY_INFO */
        V->regs.x[1] = pick(4) | (pick(4) == 0U ? 1ULL << (8U + pick(56)) : 0U);
        V->regs.x[2] = pick(4) == 0U ? rnd() : rnd() << 32;
    } else if (pick(2) != 0U) {
        V->regs.x[1] = (rnd() << 32) | psci_has[pick(sizeof(psci_has) / sizeof(psci_has[0]))];
    } else if (pick(2) != 0U) {
        V->regs.x[1] = (rnd() << 32) | any_fid();
    }
    hc_ret = rnd();
    hc_rc = pick(2) != 0U ? 0 : (s64)rnd();
    fw_ok = pick(4) != 0U;
    fw_x0 = rnd();
    begin();
    hits[smc ? C_SMC : C_HVC]++;
    go((smc ? 0x17ULL : 0x16ULL) << 26 | IL | (rnd() & 0xFFFFU));
    if (smc)
        want_step();                    /* an HVC's ELR is past it already */
    for (u32 i = 1; i < 4U; i++)
        W.r.x[i] = V->regs.x[i];        /* results, or not preserved (SMCCC) */

    /* By owner (SMCCC 1.1, 6): Arm Architecture, PSCI and the hypervisor
     * ranges are EL2's, as fast calls; a Trusted OS call may reach the
     * firmware from a TEE client; an SMC of any other owner is denied. */
    if (smc && oen >= 48U) {
        CHECK(n_fw == (tee ? 1U : 0U), "an SMC and the firmware");
        W.r.x[0] = tee && fw_ok ? fw_x0 : NONE;
        hits[C_SMC_FW] += tee;
    } else if (smc && (f >> 31 == 0U || !(oen == 0U || (oen >= 4U && oen <= 6U)))) {
        W.r.x[0] = NONE;
    } else if ((f & 0xFFFFFF00U) == 0x8600FF00U) {              /* service queries */
        W.r.x[0] = f == 0x8600FF01U ? uid[0] : NONE;
        for (u32 i = 1; i < 4U && f == 0x8600FF01U; i++)
            W.r.x[i] = uid[i];
    } else if (f == (0x86000000U | HC_GUEST_DONE)) {
        W.left = true;
        hits[C_DONE]++;
    } else if (f >> 16 == 0x8600U) {
        CHECK(n_hcall == 1U && hc_vm == V->owner && hc_nr == (f & 0xFFFFU) &&
              memcmp(hc_args, &before.x[1], sizeof(hc_args)) == 0, "what a hypercall was handed");
        W.r.x[0] = (u64)hc_rc;
        W.r.x[1] = hc_ret;
        hits[C_HCALL]++;
    } else {
        W.r.x[0] = answer(f);
        if ((f >> 30 & 1U) == 0U && (u32)V->regs.x[0] == (u32)W.r.x[0])
            W.r.x[0] = V->regs.x[0];    /* an SMC32 result is w0 */
    }
    CHECK(n_hcall == 0U || f >> 16 == 0x8600U, "a hypercall no one made");
    CHECK(n_fw == 0U || (smc && oen >= 48U), "the firmware called for no one");
    match("HVC or SMC stops the vCPU");
}

/* ---- trapped system registers ------------------------------------------------ */
static u64 sys_esr(u32 op0, u32 op1, u32 crn, u32 crm, u32 op2, u32 rt, bool wr)
{
    return 0x18ULL << 26 | IL | op0 << 20 | op2 << 17 | op1 << 14 | crn << 10 | rt << 5 |
           crm << 1 | (wr ? 0U : 1U);
}

/* An ID register read, S3_0_C0_C<crm>_<op2>: what the guest gets. */
static u64 id_read(u32 crm, u32 op2, u32 rt)
{
    begin();
    go(sys_esr(3, 0, 0, crm, op2, rt, false));
    return rt == 31U ? 0U : V->regs.x[rt];
}

static void t_id(void)
{
    const u32 crm = pick(2) != 0U ? 5U : 1U + pick(7);
    const u32 op2 = crm == 5U && pick(4) != 0U ? 0U : pick(8);
    const u32 rt = pick(32);
    char name[20];

    snprintf(name, sizeof(name), "s3_0_c0_c%u_%u", crm, op2);
    const u32 r = sr_index(name);

    REG(r) = rnd();
    const u64 want = id_want(crm, op2, REG(r), pmu_vm), got = id_read(crm, op2, rt);

    for (u32 i = 0; rt != 31U && got != want && i < ID_NFIELDS; i++) {
        const struct id_field *const f = &id_fields[i];

        if (f->crm == crm && f->op2 == op2 && ((got ^ want) >> f->lsb & id_field_max(f)) != 0U)
            bad(f->name);
    }
    want_step();
    want_gpr(rt, want);
    match("an ID register read stops the vCPU");
    hits[C_ID]++;
    hits[C_DFR0_PMU] += crm == 5U && op2 == 0U && pmu_vm;
}

/* Another exit while a clean is held: an IRQ at the same instruction leaves
 * it, one of either kind anywhere else voids it. */
static void between_chunks(void)
{
    const struct arch_regs held = V->regs;
    const u32 how = pick(6);

    if (how > 2U)
        return;
    if (how != 0U)
        V->regs.elr_el2 += 4U * (1U + pick(100));
    if (how == 2U) {                    /* HVC SMCCC_VERSION in a handler */
        const u64 esr = E;

        V->regs.x[0] = 0x80000000U;
        go(0x16ULL << 26 | IL);
        CHECK(!left && V->regs.x[0] == 0x10001U, "an HVC while a clean is held");
        E = esr;
    } else {
        handle_irq_exit();
    }
    CHECK(delivering == (how != 0U), "interrupts and a held or voided clean");
    if (how != 0U) {                    /* the instruction, again: from the start */
        clean_at = 0;
        clean_left = pick(3);
        n_clean = 0;
        hits[C_CLEAN_VOID]++;
    }
    V->regs = held;
}

/* DC ISW/CSW/CISW (tv < 0), or a write of register tv while HCR_EL2.TVM is
 * set. The first set/way operation, and each change of SCTLR_EL1.{M,C}
 * between both set and not, clean the VM's memory from its start to its
 * end, over as many traps as that takes, the write done last. */
static void t_tracked(int tv)
{
    static const struct { u8 crn, crm, op2; const char *name; } reg[11] = {
        { 1, 0, 0, "sctlr_el1" }, { 2, 0, 0, "ttbr0_el1" }, { 2, 0, 1, "ttbr1_el1" },
        { 2, 0, 2, "tcr_el1" }, { 5, 1, 0, "afsr0_el1" }, { 5, 1, 1, "afsr1_el1" },
        { 5, 2, 0, "esr_el1" }, { 6, 0, 0, "far_el1" }, { 10, 2, 0, "mair_el1" },
        { 10, 3, 0, "amair_el1" }, { 13, 0, 1, "contextidr_el1" } };
    const u32 rt = pick(32), r = tv < 0 ? 0U : sr_index(reg[tv].name);
    bool clean = false;
    u64 esr;

    V->arch.hcr_el2 &= ~HCR_EL2_TVM;
    if (tv >= 0 || pick(4) == 0U)
        V->arch.hcr_el2 |= HCR_EL2_TVM;
    if (tv < 0) {
        esr = sys_esr(1, 0, 7, 6U + 4U * pick(3), 2, rt, true);
        clean = (V->arch.hcr_el2 & HCR_EL2_TVM) == 0U;
        hits[C_SETWAY]++;
    } else {
        esr = sys_esr(3, 0, reg[tv].crn, reg[tv].crm, reg[tv].op2, rt, true);
        hits[tv == 0 ? C_SCTLR : C_TVM]++;
        if (tv == 0) {
            static const u8 mc[4] = { 0, 1, 4, 5 };
            const u32 old = mc[pick(4)], new_mc = mc[pick(4)];

            REG(R_SCTLR1) = (REG(R_SCTLR1) & ~5ULL) | old;
            if (rt != 31U)
                V->regs.x[rt] = (V->regs.x[rt] & ~5ULL) | new_mc;
            clean = (old == 5U) != (rt != 31U && new_mc == 5U);
        }
    }
    clean_at = 0;
    clean_left = pick(3);
    begin();
    for (;;) {
        const bool more = clean && clean_left != 0U;

        go(esr);
        if (!more)
            break;
        CHECK(!delivering, "interrupts on during a held clean");
        match("a held clean stops the vCPU");   /* nothing changed */
        between_chunks();
    }
    CHECK((n_clean != 0U) == clean && clean_at == 0U && clean_left == (clean ? 0U : clean_left),
          "caches or set/way, and what was cleaned");
    want_step();
    if (tv < 0) {
        W.hcr |= HCR_EL2_TVM;
    } else {
        WANT_REG(r) = gpr(rt);
        if (tv == 0 && (gpr(rt) & 5U) == 5U)
            W.hcr &= ~HCR_EL2_TVM;      /* caches on: nothing left to watch */
    }
    WANT_REG(R_HCR2) = W.hcr;
    match("a tracked write stops the vCPU");
}

/* Registers the GIC's ICH_HCR_EL2.TC traps, ACTLR_EL1. */
static void t_cpuif(void)
{
    const u32 which = pick(6), rt = pick(32);
    bool wr = pick(2) != 0U;
    static const u8 enc[6][3] = { { 1, 0, 1 }, { 4, 6, 0 }, { 12, 12, 4 }, { 12, 11, 3 },
                                  { 12, 11, 1 }, { 12, 11, 5 } };
    u32 op2 = enc[which][2];

    wr = which == 3U ? false : which >= 4U ? true : wr;         /* RPR RO, DIR and SGIs WO */
    op2 += which == 5U ? pick(3) : 0U;
    begin();
    const u64 v = gpr(rt), vmcr = REG(R_VMCR2), vtr = REG(R_VTR2);

    go(sys_esr(3, 0, enc[which][0], enc[which][1], op2, rt, wr));
    want_step();
    hits[C_ACTLR + which]++;
    switch (which) {
    case 0:                             /* ACTLR_EL1: the CPU's, writes ignored */
        if (!wr)
            want_gpr(rt, REG(R_ACTLR1));
        break;
    case 1:                             /* ICC_PMR_EL1: VMCR.VPMR */
        if (wr)
            WANT_REG(R_VMCR2) = (vmcr & 0x00FFFFFFU) | (v & 0xFFU) << 24;
        else
            want_gpr(rt, vmcr >> 24 & 0xFFU);
        break;
    case 2:                             /* ICC_CTLR_EL1: EOImode VMCR[9], CBPR [4] */
        if (wr)
            WANT_REG(R_VMCR2) = (vmcr & ~0x210ULL) | (v & 2U) << 8 | (v & 1U) << 4;
        else                            /* PRIbits, IDbits, SEIS, A3V of ICH_VTR_EL2 */
            want_gpr(rt, (vmcr >> 8 & 2U) | (vmcr >> 4 & 1U) | (vtr >> 29 & 7U) << 8 |
                             (vtr >> 23 & 7U) << 11 | (vtr >> 22 & 1U) << 14 |
                             (vtr >> 21 & 1U) << 15);
        break;
    case 3:
        want_gpr(rt, 0x5A);
        break;
    case 4:
        CHECK(n_dir == 1U && dir_val == (v & 0xFFFFFFU), "ICC_DIR_EL1");
        break;
    default:                            /* only ICC_SGI1R_EL1 is this group's */
        CHECK(n_sgi == 1U && sgi_val == v && sgi_g1 == (op2 == 5U), "ICC_SGI*R_EL1");
        break;
    }
    CHECK(n_dir == (which == 4U) && n_sgi == (which == 5U),
          "an SGI or a deactivation no one asked for");
    match("a GIC register or ACTLR_EL1 stops the vCPU");
}

/* The debug registers (Op0 = 2, Op1 = 0), as vdebug.h keeps them. */
static void t_debug(void)
{
    static const struct { u8 crn, crm, op2, dir; } other[] = {  /* dir: 1 RO, 2 WO, 3 RW */
        { 0, 2, 0, 3 } /* MDCCINT */, { 0, 0, 2, 3 } /* OSDTRRX */, { 0, 3, 2, 3 } /* OSDTRTX */,
        { 0, 6, 2, 3 } /* OSECCR */, { 1, 0, 0, 1 } /* MDRAR */, { 1, 3, 4, 3 } /* OSDLR */,
        { 1, 4, 4, 3 } /* DBGPRCR */, { 7, 8, 6, 3 } /* CLAIMSET */, { 7, 9, 6, 3 } /* CLAIMCLR */,
        { 7, 14, 6, 1 } /* AUTHSTATUS */ };
    const u32 which = pick(8), rt = pick(32);
    bool wr = pick(2) != 0U, live = false;
    struct vdebug *const d = &W.dbg;
    u32 crn = 0, crm, op2;
    u64 got = 0;

    REG(R_DFR0) = rnd();
    begin();
    const u64 v = gpr(rt);

    if (which < 4U) {                                   /* DBG{B,W}{V,C}R<n>_EL1 */
        crm = pick(16);
        op2 = 4U + pick(4);
        const bool bp = op2 < 6U, ctl = (op2 & 1U) != 0U;
        /* implemented, and one of those EL2 switches */
        const bool in = crm <= (REG(R_DFR0) >> (bp ? 12 : 20) & 15U) && crm < (bp ? 6U : 4U);

        if (in) {
            u64 *const reg = bp ? (ctl ? &d->bcr[crm] : &d->bvr[crm])
                                : (ctl ? &d->wcr[crm] : &d->wvr[crm]);

            got = *reg;
            live = wr;
            /* BCR: E PMC BAS HMC SSC LBN BT; WCR: E PAC LSC BAS HMC SSC LBN
             * WT MASK. The values: all of a breakpoint's (a context ID has
             * [1:0]), a watchpoint's [1:0] are RES0. */
            if (wr)
                *reg = v & (!ctl ? (bp ? ~0ULL : ~3ULL) : bp ? 0x00FFE1E7ULL : 0x1F1FFFFFULL);
        }
    } else if (which == 4U) {                           /* MDSCR_EL1: SS TDCC KDE MDE */
        crm = 2;
        op2 = 2;
        got = d->mdscr;
        live = wr;
        if (wr)
            d->mdscr = v & 0xB001U;
    } else if (which == 5U) {                           /* OSLAR_EL1 WO, OSLSR_EL1 RO */
        crn = 1;
        crm = wr ? 0 : 1;
        op2 = 4;
        got = 8U | (d->oslk ? 2U : 0U);
        live = wr;
        if (wr)
            d->oslk = (v & 1U) != 0U;
    } else {                                            /* read as zero, write ignored */
        const u32 i = pick(sizeof(other) / sizeof(other[0]));

        crn = other[i].crn;
        crm = other[i].crm;
        op2 = other[i].op2;
        wr = other[i].dir == 3U ? wr : other[i].dir == 2U;
    }
    go(sys_esr(2, 0, crn, crm, op2, rt, wr));
    want_step();
    if (!wr)
        want_gpr(rt, got);
    /* on the CPU at once; nothing fires under the OS lock */
    CHECK(!live || n_debug != 0U, "a debug register written and not live");
    WANT_REG(R_MDSCR1) = d->oslk ? 0U : d->mdscr;
    hits[C_DEBUG]++;
    match("a debug register stops the vCPU");
}

/* Registers that read as zero and ignore writes: the DCC, also from EL0,
 * and the RAS error records, of which ERRIDR_EL1 says there are none. */
static void t_zero(bool ras)
{
    const u32 rt = pick(32), crm = ras ? 3U + pick(3) : pick(2) != 0U ? 1U : 4U + pick(2);
    const u32 op2 = !ras ? 0U : crm == 3U ? pick(2) : pick(8);
    const bool wr = pick(2) != 0U && !(ras ? crm == 3U && op2 == 0U : crm == 1U);

    begin();
    go(ras ? sys_esr(3, 0, 5, crm, op2, rt, wr) : sys_esr(2, 3, 0, crm, 0, rt, wr));
    want_step();
    if (!wr)
        want_gpr(rt, 0);
    hits[ras ? C_RAS : C_DCC]++;
    match("a register that reads as zero stops the vCPU");
}

/* Registers of what the guest is told it does not have: UNDEFINED. */
static void t_undef(void)
{
    static const u8 reg[][5] = {
        { 3, 0, 10, 4, 0 } /* LORSA_EL1 */, { 3, 0, 10, 4, 3 } /* LORC_EL1 */,
        { 3, 0, 10, 4, 7 } /* LORID_EL1 */, { 3, 0, 13, 0, 7 } /* SCXTNUM_EL1 */,
        { 3, 3, 13, 0, 7 } /* SCXTNUM_EL0 */, { 3, 0, 2, 0, 3 } /* TCR2_EL1 */,
        { 3, 0, 1, 0, 3 } /* SCTLR2_EL1 */, { 3, 0, 10, 2, 2 } /* PIRE0_EL1 */,
        { 3, 0, 10, 2, 3 } /* PIR_EL1 */, { 3, 0, 10, 2, 4 } /* POR_EL1 */,
        { 3, 0, 10, 2, 5 } /* S2POR_EL1 */, { 3, 0, 2, 5, 0 } /* GCSCR_EL1 */,
        { 3, 0, 2, 5, 1 } /* GCSPR_EL1 */, { 3, 3, 2, 5, 1 } /* GCSPR_EL0 */,
        { 3, 0, 13, 0, 3 } /* RCWSMASK_EL1 */, { 3, 0, 13, 0, 6 } /* RCWMASK_EL1 */,
        { 3, 0, 13, 0, 5 } /* ACCDATA_EL1 */, { 3, 0, 6, 0, 5 } /* PFAR_EL1 */,
        { 3, 3, 13, 0, 5 } /* TPIDR2_EL0 */, { 3, 0, 1, 2, 4 } /* SMPRI_EL1 */,
        { 3, 0, 9, 9, 0 } /* PMSCR_EL1 */, { 3, 0, 9, 11, 0 } /* TRBLIMITR_EL1 */,
        { 3, 0, 10, 5, 0 } /* MPAM1_EL1 */, { 3, 0, 1, 2, 1 } /* TRFCR_EL1 */ };
    const u32 which = pick(4), rt = pick(32);
    u32 op0 = 3, op1 = 3, crn, crm, op2 = pick(8);

    if (which == 0U) {                  /* PMU (not if the VM has it), AMU */
        const u32 k = pick(pmu_vm ? 1 : 4);

        crn = k == 0U ? 13U : k == 1U ? 14U : 9U;
        crm = k == 0U ? 2U + pick(14) : k == 1U ? 8U + pick(8) : k == 2U ? 12U + pick(3) : 14U;
        if (k == 3U) {
            op1 = 0;                    /* PMINTENSET_EL1, PMINTENCLR_EL1 */
            op2 = 1U + pick(2);
        }
        hits[C_PMU]++;
    } else if (which == 1U) {           /* trace, BRBE */
        static const u8 crns[7] = { 0, 1, 2, 3, 7, 8, 9 };

        op0 = 2;
        op1 = 1;
        crn = crns[pick(7)];
        crm = pick(16);
        hits[C_TRACE]++;
    } else if (which == 2U) {           /* IMPLEMENTATION DEFINED (HCR_EL2.TIDCP) */
        op0 = pick(2) != 0U ? 3 : 1;
        op1 = pick(8);
        crn = pick(2) != 0U ? 11 : 15;
        crm = pick(16);
        hits[C_IMPDEF]++;
    } else {
        const u8 *const r = reg[pick(sizeof(reg) / sizeof(reg[0]))];

        op0 = r[0];
        op1 = r[1];
        crn = r[2];
        crm = r[3];
        op2 = r[4];
        hits[C_HIDDEN]++;
    }
    if (op1 == 3U && pick(2) != 0U)     /* EL0 reaches these */
        V->regs.spsr_el2 &= ~0x1FULL;
    begin();
    go(sys_esr(op0, op1, crn, crm, op2, rt, pick(2) != 0U));
    want_exception(IL);
    match("a register the guest does not have stops the vCPU");
}

static void t_sys(void)
{
    const u32 k = pick(16);

    state(k == 14U ? -1 : 1, false);
    if (k < 3U)
        t_id();
    else if (k < 5U)
        t_tracked(-1);
    else if (k < 7U)
        t_tracked(pick(2) != 0U ? 0 : (int)(1U + pick(10)));
    else if (k < 10U)
        t_cpuif();
    else if (k < 12U)
        t_debug();
    else if (k < 14U)
        t_undef();
    else
        t_zero(k == 15U);
}

/* ---- MMIO -------------------------------------------------------------------- */
static u64 cut(u64 v, u32 size) { return size == 8U ? v : v & ((1ULL << (8U * size)) - 1U); }

/* A load of size bytes, signed or not, into an X or a W register. */
static u64 loaded(u64 raw, u32 size, bool sx, bool x)
{
    s64 v = (s64)cut(raw, size);

    if (sx)
        v = size == 1U ? (s8)raw : size == 2U ? (s16)raw : size == 4U ? (s32)raw : (s64)raw;
    return x ? (u64)v : (u32)v;
}

/* the fault: FAR_EL2, and the IPA's page in HPFAR_EL2[43:4] */
static void fault_at(u64 va, u64 ipa)
{
    REG(R_FAR2) = va;
    REG(R_HPFAR2) = ipa >> 12 << 4;
}

/* The DM answers: the load or store completes. */
static void completed(u32 rt, bool wr, u32 size, bool sx, bool sf, u64 val)
{
    vcpu_arch_io_complete(V, val);
    V->state = VCPU_RUNNING;
    left = false;
    want_step();
    if (!wr)
        want_gpr(rt, loaded(val, size, sx, sf));
    W.st = VCPU_RUNNING;
    W.left = false;
    match("a completed access stops the vCPU");
    vcpu_arch_io_complete(V, ~val);     /* a second answer changes nothing */
    match("a completed access stops the vCPU");
}

/* A load or store the syndrome describes (ISV = 1). */
static void t_isv1(void)
{
    const u32 where = pick(10), id = V->owner->id;
    u32 sas = pick(4), rt = pick(32);
    const bool wr = pick(2) != 0U, stopped = pick(6) == 0U, busy = pick(16) == 0U;
    bool sx = !wr && pick(2) != 0U, sf = pick(2) != 0U;
    struct acrn_io_request *slot;
    u64 ipa, esr;

    state(-1, true);
    if (a32()) {
        sas = pick(3);
        rt = pick(15);
        sf = false;
    }
    sf = sf || sas == 3U;
    sx = sx && sas < 3U && (sas < 2U || sf);
    const u32 size = 1U << sas;

    ipa = where < 4U ? DEV + pick(0x1000) : where == 4U ? DEV + 0xFF0U + pick(16) :
          where < 7U ? WIN + pick(0xFF8) : where == 7U ? WIN + 0xFF0U + pick(32) :
          where == 8U ? 0x20000000U + pick(0x10000) : (1ULL << 39) + DEV + pick(0x1000);
    const u64 va = (rnd() & 0xFFFFFFFFF000ULL) | (ipa & 0xFFFU);

    fault_at(va, ipa);
    dev_out[0] = rnd();
    dev_out[1] = rnd();
    dev_fail = pick(16) == 0U ? 0U : 4U;
    slot = &io_req_page_get(id)->slot[V->vcpu_idx];
    slot->processed = busy ? ACRN_IOREQ_STATE_PENDING : ACRN_IOREQ_STATE_FREE;
    esr = 0x24ULL << 26 | il() | 1U << 24 | sas << 22 | (u32)sx << 21 | rt << 16 |
          (u32)sf << 15 | (u32)wr << 6 | (4U + pick(4));

    /* in the device's page, or for the DM: anything of a VM it launched, not
     * real-time, or an access wholly in a static VM's window */
    const bool in = ipa >= DEV && ipa < DEV + 0x1000U, fits = in && ipa + size <= DEV + 0x1000U;
    const bool fwd = !in && !busy && ipa < 1ULL << 39 &&
                     ((id == 2U && !cfg[2].rt) ||
                      (id == 1U && ipa >= WIN && ipa + size <= WIN + 0x1000U));

    if (fwd && stopped)
        V->state = VCPU_OFF;            /* by another pCPU meanwhile */
    begin();
    const u64 v = cut(gpr(rt), size);

    go(esr);
    if (fwd && stopped) {
        W.left = true;
        CHECK(slot->processed == ACRN_IOREQ_STATE_FREE && n_upcall == 0U && !V->io_wait.active,
              "a stopped vCPU's request left behind");
        match("a stopped vCPU's access");
        hits[C_FWD_STOPPED]++;
    } else if (fwd) {
        const struct acrn_mmio_request *const q = &slot->reqs.mmio;

        W.left = true;
        W.st = VCPU_BLOCKED_IO;
        CHECK(n_upcall == 1U && slot->type == ACRN_IOREQ_TYPE_MMIO &&
              slot->processed == ACRN_IOREQ_STATE_PENDING && q->address == ipa &&
              q->size == size && q->direction == wr && q->value == (wr ? v : 0U),
              "the request the DM gets");
        match("a forwarded access and its vCPU");
        completed(rt, wr, size, sx, sf, rnd());
        hits[C_FWD]++;
    } else {
        CHECK(n_upcall == 0U, "an access no DM serves, forwarded");
        if (fits)
            CHECK(ndev == 1U && (dev_fail == 0U || (dev[0].addr == ipa && dev[0].size == size &&
                                                    dev[0].wr == wr && (!wr || dev[0].data == v))),
                  "what the device was asked");
        else
            CHECK(ndev == 0U, "the device touched by an access outside it");
        if (fits && dev_fail != 0U) {
            want_step();
            if (!wr)
                want_gpr(rt, loaded(dev_out[0], size, sx, sf));
        } else {
            want_sea(va, wr);
        }
        match("an MMIO access stops the vCPU");
        hits[C_ISV1]++;
    }
}

/* The loads and stores EL2 decodes when the syndrome does not (ISV = 0):
 * register pairs, and immediate pre- and post-index. ARM ARM C4.1.94. */
struct ls {
    u32 n, size, rt[2], rn;
    bool wr, sx, x, wb, post;
    s64 off;
};

static bool decode(u32 w, struct ls *d)
{
    const u32 opc = w >> 30, l = w >> 22 & 1U;

    *d = (struct ls){ .rn = w >> 5 & 31U, .rt = { w & 31U, w >> 10 & 31U } };
    if ((w >> 25 & 31U) == 0x14U && (w >> 23 & 3U) != 0U) {     /* xx 101 0 0mm: not LDNP */
        const u32 mode = w >> 23 & 3U;                          /* post, offset, pre */

        if (opc == 3U || (opc == 1U && l == 0U))                /* STGP is MTE's */
            return false;
        d->n = 2;
        d->size = opc == 2U ? 8 : 4;
        d->sx = opc == 1U;                                      /* LDPSW */
        d->x = opc != 0U;
        d->wr = l == 0U;
        d->wb = mode != 2U;
        d->post = mode == 1U;
        d->off = ((s64)(w >> 15 & 0x7FU) - ((w >> 21 & 1U) != 0U ? 128 : 0)) * (s64)d->size;
        return true;
    }
    /* size 111 0 00 opc 0 imm9 01|11 */
    if ((w >> 24 & 0x3FU) == 0x38U && (w >> 21 & 1U) == 0U && (w >> 10 & 1U) != 0U) {
        const u32 o = w >> 22 & 3U;

        if ((o == 2U && opc == 3U) || (o == 3U && opc >= 2U))
            return false;
        d->n = 1;
        d->size = 1U << opc;
        d->wr = o == 0U;
        d->sx = o >= 2U;
        d->x = o == 2U || opc == 3U;
        d->wb = true;
        d->post = (w >> 11 & 1U) == 0U;
        d->off = (s64)(w >> 12 & 0x1FFU) - ((w >> 20 & 1U) != 0U ? 512 : 0);
        return true;
    }
    return false;
}

static void t_isv0(void)
{
    const u32 id = V->owner->id;
    u32 w = (u32)rnd();
    struct ls d;

    state(-1, true);
    const bool a64 = !a32();            /* else an LDM, say: no A64 word to decode */
    switch (pick(6)) {
    case 0:  break;                                             /* any word */
    case 1:
    case 2:
    case 3:  w = (w & 0xC1FFFFFFU) | 0x28000000U; break;        /* a pair */
    default: w = (w & 0xC0DFFFFFU) | 0x38000400U; break;        /* an indexed one */
    }
    const bool known = decode(w, &d);
    /* CONSTRAINED UNPREDICTABLE: the base also transferred, one register twice */
    if (known && ((d.wb && d.rn != 31U && (d.rn == d.rt[0] || (d.n == 2U && d.rn == d.rt[1]))) ||
                  (d.n == 2U && !d.wr && d.rt[0] == d.rt[1])))
        return;
    /* the syndrome's direction: the instruction's, or now and then not (a
     * word another vCPU changed since), as its address */
    const bool wr = known && pick(8) != 0U ? d.wr : pick(2) != 0U;
    const u32 bytes = known ? d.n * d.size : 1U, fetch = pick(12);
    /* a pair whose second element alone is the device's */
    const bool second = known && d.n == 2U && pick(8) == 0U, stale = pick(16) == 0U;
    const u64 page = pick(6) != 0U ? DEV : 0x30000000U;
    const u64 pageva = rnd() & 0xFFFFFFFFF000ULL;
    const u32 at = second ? 0U : pick(4) == 0U ? 0xFE0U + pick(32) : pick(0x1000);
    const u64 first = second ? pageva - d.size : pageva + at, far = pageva + at;
    const u64 base = (known && !d.post ? first - (u64)d.off : first) - (stale ? 8U : 0U);
    const u32 rn = w >> 5 & 31U;

    insn_word = w;
    if (rn == 31U)
        V->regs.sp_el1 = base;
    else
        V->regs.x[rn] = base;
    fault_at(far, page);
    /* Its page: in the VM's own RAM (VM2's in VM0's), most often the last
     * or the first; outside, right after or before it, or another VM's. */
    const u64 ram = id == 1U ? 0x90000000U : 0x80000000U;

    at_ok = fetch != 0U;
    at_page = fetch == 1U ? (pick(2) != 0U ? ram + RAM_SZ : pick(2) != 0U ? ram - 0x1000U :
                             ram ^ 0x10000000U)
                          : pick(2) != 0U ? ram + RAM_SZ - 0x1000U : pick(2) != 0U ? ram :
                            ram + (u64)pick(0x100) * 0x1000U;
    map_fails = fetch == 2U;
    dev_out[0] = rnd();
    dev_out[1] = rnd();
    dev_fail = pick(16) == 0U ? pick(2) : 4U;
    /* SP_EL0 is not in the trap frame: only EL1h's stack pointer is known */
    const bool made = a64 && known && fetch > 2U && wr == d.wr && !second && !stale &&
                      page == DEV && at + bytes <= 0x1000U &&
                      (rn != 31U || (V->regs.spsr_el2 & 0x1FU) == 5U);
    const bool ok = made && dev_fail >= d.n;

    begin();
    go(0x24ULL << 26 | IL | (u32)wr << 6 | (4U + pick(4)));
    CHECK(!a64 || at_va == before.elr_el2, "the instruction fetched is not the one at the PC");
    CHECK(n_map == n_unmap, "a RAM window left mapped");
    CHECK(n_map == (a64 && fetch > 2U ? 1U : 0U) &&
          (n_map == 0U || map_pa == (at_page | (before.elr_el2 & 0xFFFU))),
          "EL2 reads a word that is not the VM's");
    hits[C_ISV0]++;
    if (!ok) {
        CHECK(ndev == (made ? dev_fail + 1U : 0U), "the device touched by a refused access");
        want_sea(far, wr);
        match("a refused MMIO access stops the vCPU");
        return;
    }
    hits[C_ISV0_OK]++;
    CHECK(ndev == d.n, "how many accesses the device saw");
    want_step();
    for (u32 i = 0; i < d.n; i++) {
        CHECK(dev[i].addr == DEV + at + i * d.size && dev[i].size == d.size && dev[i].wr == wr &&
              (!wr || dev[i].data == cut(gpr(d.rt[i]), d.size)), "what the device was asked");
        if (!wr)
            want_gpr(d.rt[i], loaded(dev_out[i], d.size, d.sx, d.x));
    }
    if (d.wb && rn == 31U)
        W.r.sp_el1 = base + (u64)d.off;
    else if (d.wb)
        W.r.x[rn] = base + (u64)d.off;
    match("an MMIO access stops the vCPU");
}

/* Stage-2 aborts no device answers: a fetch, a walk, a permission or an
 * address-size fault, a cache maintenance operation. */
static void t_abort(void)
{
    static const u8 fsc[] = { 0, 1, 2, 3, 4, 5, 6, 7, 12, 13, 14, 15 };
    const u32 f = fsc[pick(sizeof(fsc))];
    const bool fetch = pick(3) == 0U, walk = pick(4) == 0U;
    u64 far = rnd(), esr;

    state(-1, true);
    const bool cm = !fetch && !a32() && pick(3) == 0U;
    const bool wr = !fetch && (cm || pick(2) != 0U);    /* WnR is 1 for CM */

    if (pick(4) == 0U)
        far = REG(R_VBAR1) - 0x80U + pick(0x900);
    fault_at(far, 0x30000000U);
    at_ok = false;                      /* ISV = 0: nothing to decode */
    esr = (fetch ? 0x20ULL : 0x24ULL) << 26 | IL | (cm ? 1U << 8 : 0U) | (walk ? 1U << 7 : 0U) |
          (u32)wr << 6 | f;
    if (!fetch && !walk && !cm && f >= 12U && pick(2) != 0U)
        esr |= 1U << 24 | pick(1024) << 14;             /* ISV: SAS SSE SRT SF */
    begin();
    go(esr);
    CHECK(ndev == 0U && n_upcall == 0U, "an abort that reached a device");
    if (fetch && far >= REG(R_VBAR1) && far - REG(R_VBAR1) < 0x800U) {
        /* its own vector table: an abort would take this one again */
        W.st = VCPU_OFF;
        W.left = true;
        hits[C_LOOP]++;
        match("a guest with no vector table runs on");
        return;
    }
    if (cm && f >= 4U && !walk) {       /* no line to clean */
        want_step();
        hits[C_CMO]++;
    } else {
        want_sea(far, wr && !walk);
        hits[fetch ? C_IABT : C_DABT]++;
    }
    match("an abort stops the vCPU");
}

/* ---- what else traps ---------------------------------------------------------- */
static bool passes(u32 cond, u32 nzcv)
{
    const bool n = (nzcv & 8U) != 0U, z = (nzcv & 4U) != 0U, c = (nzcv & 2U) != 0U,
               v = (nzcv & 1U) != 0U;
    bool r = true;

    switch (cond >> 1) {
    case 0: r = z; break;
    case 1: r = c; break;
    case 2: r = n; break;
    case 3: r = v; break;
    case 4: r = c && !z; break;
    case 5: r = n == v; break;
    case 6: r = n == v && !z; break;
    default: return true;
    }
    return (cond & 1U) != 0U ? !r : r;
}

/* An AArch32 program's coprocessor access: UNDEFINED if its condition
 * passes, else a no-op. Without CV it is the IT block's. */
static void t_cp(void)
{
    static const u8 ec[] = { 3, 4, 5, 6, 8, 12 };
    const u32 cond = pick(15);

    do
        state(0, true);
    while (!a32());
    const u64 p = V->regs.spsr_el2;
    const u32 it = (u32)(p >> 10 & 0x3FU) << 2 | (u32)(p >> 25 & 3U);
    const bool cv = (p & 0x20U) == 0U || pick(2) != 0U;
    const bool ok = cv ? passes(cond, p >> 28 & 15U) : it == 0U || passes(it >> 4, p >> 28 & 15U);
    const u64 esr = (u64)ec[pick(sizeof(ec))] << 26 | il() | (u32)cv << 24 | cond << 20 |
                    (rnd() & 0xFFFFFU);

    begin();
    go(esr);
    if (ok)
        want_exception(esr & IL);
    else
        want_step();
    hits[ok ? C_CP : C_CP_NOT]++;
    match("an AArch32 coprocessor access stops the vCPU");
}

/* Instructions of features the guest does not have, which trap with an
 * exception class of their own: UNDEFINED. EL0 reaches PACGA whatever its
 * kernel does; the others once EL1 enables them. */
#define NFEAT   6U
/* el: as state(); ISS: iss to iss + more */
static const struct { u8 ec; int el; u32 iss, more; const char *stopped; } feature[NFEAT] = {
    { 0x09, -1, 0, 0, "PACGA (EC 0x09) stops the vCPU" },
    { 0x0A, -1, 0, 2, "LS64 (EC 0x0a) stops the vCPU" },
    { 0x14, -1, 0, 0x3FFFFF, "MRRS or MSRR (EC 0x14) stops the vCPU" },
    { 0x19, -1, 0, 0, "SVE (EC 0x19) stops the vCPU" },
    { 0x1D, -1, 0, 4, "SME (EC 0x1d) stops the vCPU" },
    /* ExType 2, x1 to [x2]; at EL0 it traps to EL1 */
    { 0x2D, 1, 0x200440, 0, "GCSSTR (EC 0x2d) stops the vCPU" } };

static void t_feature(void)
{
    const u32 i = pick(NFEAT);

    state(feature[i].el, false);
    begin();
    go((u64)feature[i].ec << 26 | IL | (feature[i].iss + pick(feature[i].more + 1U)));
    want_exception(IL);
    hits[C_FEATURE]++;
    match(feature[i].stopped);
}

/* ---- directed ----------------------------------------------------------------- */
/* VM0's vCPU0 at EL0t (0) or EL1h (5), nothing pending, nobody queued. */
static void fixed(u64 pstate)
{
    rs = 1;
    V = &vm[0].vcpu[0];
    percpu[0].cur_vcpu = V;
    state(1, false);
    V->regs.elr_el2 = 0x40001000U;
    V->regs.spsr_el2 = pstate;
    REG(R_VBAR1) = 0x40080000U;
    REG(R_SCTLR1) = 1ULL << 23;
    REG(R_VMCR2) = 0;
    REG(R_CNTV_CTL) = 0;
    V->arch.sgi_pending = 0;
    V->arch.timer_ppi_masked = false;
    lr_pend = spi_pend = queued = false;
}

/* an instruction of a feature the guest does not have, by the numbers */
static void test_feature_undef(void)
{
    for (u32 i = 0; i < 2U * NFEAT; i++) {
        const u32 k = i / 2U;

        if ((i & 1U) == 0U && feature[k].el == 1)
            continue;
        fixed((i & 1U) == 0U ? 0x80000000U : 0x80000005U);
        begin();
        go((u64)feature[k].ec << 26 | IL | feature[k].iss);
        CHECK(!left && V->state == VCPU_RUNNING, feature[k].stopped);
        if (left)
            continue;
        CHECK(V->regs.elr_el2 == ((i & 1U) == 0U ? 0x40080400U : 0x40080200U) &&
              V->regs.spsr_el2 == 0x800003C5U && REG(R_ESR1) == 0x02000000U &&
              REG(R_ELR1) == 0x40001000U && REG(R_SPSR1) == before.spsr_el2,
              "the UNDEF for an instruction of a feature the guest does not have");
    }
}

/* WFIT x3 with no other vCPU queued: its timer off, then on. With one
 * queued it may give the pCPU up, no more. */
static void test_wfit(void)
{
    for (u32 i = 0; i < 3U; i++) {
        fixed(5);
        if (i == 1U) {
            REG(R_VMCR2) = 2;
            REG(R_CNTV_CTL) = 1;
        }
        queued = i == 2U;
        wfx(0x07E00066U, i == 1U);
        CHECK(V->regs.elr_el2 == 0x40001004U, "WFIT and the PC");
    }
}

/* WFI with nothing pending: it blocks, unless others are queued and its own
 * timer cannot wake it; then it yields. Every combination of what decides,
 * twice: the other bits of the two registers clear, then set. */
static void test_wfi_wake(void)
{
    u32 blocked = 0, yielded = 0;

    for (u32 i = 0; i < 64U; i++) {
        const u32 veng1 = i & 1U, enable = i >> 1 & 1U, imask = i >> 2 & 1U, ppi = i >> 3 & 1U;
        const u32 others = i >> 4 & 1U;
        const bool own = veng1 == 1U && enable == 1U && imask == 0U && ppi == 0U;
        const bool block = others == 0U || own;

        fixed(5);
        REG(R_VMCR2) = veng1 << 1 | (i >= 32U ? 0xFFFFFFFDU : 0U);
        REG(R_CNTV_CTL) = enable | imask << 1 | (i >= 32U ? 4U : 0U);
        V->arch.timer_ppi_masked = ppi != 0U;
        queued = others != 0U;
        wfx(0x07E00000U, own);
        blocked += V->state == VCPU_BLOCKED && n_block == 1U && n_yield == 0U;
        yielded += V->state == VCPU_RUNNABLE && n_yield == 1U && n_block == 0U;
        checks++;
        if (V->state != (block ? VCPU_BLOCKED : VCPU_RUNNABLE)) {
            fails++;
            printf("FAIL trap_fuzz: WFI should %s: ICH_VMCR_EL2.VENG1 %u, CNTV_CTL_EL0.ENABLE %u "
                   "IMASK %u, PPI masked %u, others queued %u, their other bits %u\n",
                   block ? "block" : "yield", veng1, enable, imask, ppi, others, i / 32U);
        }
    }
    CHECK(blocked == 34U && yielded == 30U, "how many WFIs block and how many yield");
}

/* A value register written, then its control register, then read back. A
 * context ID breakpoint (BT 0b0011) compares all of CONTEXTIDR_EL1, so a
 * breakpoint value keeps [1:0]; a watchpoint value's are RES0. */
static void test_debug_values(void)
{
    fixed(5);
    const struct vdebug was = V->arch.dbg;

    for (u32 i = 0; i < 10U; i++) {
        const bool bp = i < 6U;
        const u32 n = bp ? i : i - 6U, op2 = bp ? 4U : 6U;
        const u64 v = 0xFEDCBA9876543213ULL, want = bp ? v : v & ~3ULL;

        fixed(5);
        REG(R_DFR0) = 0x10305106U;              /* 6 breakpoints, 4 watchpoints */
        V->regs.x[1] = v;
        V->regs.x[2] = bp ? 0x003001E7U : 0x1FFFU;
        V->regs.x[3] = ~want;
        begin();
        go(sys_esr(2, 0, 0, n, op2, 1, true));
        go(sys_esr(2, 0, 0, n, op2 + 1U, 2, true));
        go(sys_esr(2, 0, 0, n, op2, 3, false));
        const u64 live = bp ? V->arch.dbg.bvr[n] : V->arch.dbg.wvr[n], got = V->regs.x[3];

        checks++;
        if (live != want || got != want) {
            fails++;
            printf("FAIL trap_fuzz: DBG%cVR%u_EL1[1:0]: wrote 0x%llx, the CPU gets 0x%llx, "
                   "a read 0x%llx, want 0x%llx\n", bp ? 'B' : 'W', n, (unsigned long long)v,
                   (unsigned long long)live, (unsigned long long)got, (unsigned long long)want);
        }
    }
    V->arch.dbg = was;
}

/* Reached by an indirect branch (BTYPE 1 to 3), emulated: BTYPE is 0. */
static void test_btype(void)
{
    static const char what[] = "PSTATE.BTYPE kept past an emulated instruction";

    for (u64 bt = 1; bt < 4U; bt++) {
        const u64 p = 0x60000005U | bt << 10;

        fixed(p);                               /* MRS x1, ICC_PMR_EL1 */
        begin();
        go(sys_esr(3, 0, 4, 6, 0, 1, false));
        CHECK(V->regs.spsr_el2 == 0x60000005U && V->regs.elr_el2 == 0x40001004U, what);
        fixed(p);                               /* LDR w1, the device */
        fault_at(DEV, DEV);
        begin();
        go(0x93810007U);
        CHECK(V->regs.spsr_el2 == 0x60000005U && V->regs.elr_el2 == 0x40001004U, what);
        fixed(p);                               /* SMC SMCCC_VERSION */
        V->regs.x[0] = 0x80000000U;
        begin();
        go(0x17ULL << 26 | IL);
        CHECK(V->regs.spsr_el2 == 0x60000005U && V->regs.elr_el2 == 0x40001004U, what);
        fixed(p);                               /* WFI, an interrupt pending */
        lr_pend = true;
        begin();
        go(0x07E00000U);
        CHECK(V->regs.spsr_el2 == 0x60000005U && V->regs.elr_el2 == 0x40001004U, what);
        fixed(p);                               /* an UNDEF saves it, and enters with 0 */
        begin();
        go(sys_esr(3, 3, 9, 12, 0, 1, false));
        CHECK(REG(R_SPSR1) == p && V->regs.spsr_el2 == 0x600003C5U, "BTYPE of an exception");
    }
}

/* What HCRX_EL2, the fine-grained trap registers, CPTR_EL2, HCR_EL2 and
 * MDCR_EL2 leave trapped or UNDEFINED, by the enable (En*, n*) bit that is 0
 * or the CPTR_EL2 or MDCR_EL2 trap bit that is 1, and the ID field that must then read less
 * than below; a name that ends in * is every field of the register. No
 * field: why a 0 takes nothing from the guest. */
#define B(n)    (1ULL << (n))
#define PFR1(f)  "ID_AA64PFR1_EL1." f
#define DFR0(f)  "ID_AA64DFR0_EL1." f
#define DFR1(f)  "ID_AA64DFR1_EL1." f
#define ISAR2(f) "ID_AA64ISAR2_EL1." f
#define MMFR3(f) "ID_AA64MMFR3_EL1." f
enum { HCRX, HFGRTR, HFGWTR, HFGITR, HDFGRTR, HDFGWTR, HAFGRTR, HFGRTR2, HFGWTR2, HFGITR2,
       HDFGRTR2, HDFGWTR2, CPTR, HCR, MDCR, MDCR_PMU, NCTL };
/* bits: the enable bits of the register, for HCRX every bit it has. No enc:
 * the product's constant, of which only bits are looked at. vm.c, not built
 * here, adds TERR, TLOR and FWB to HCR_EL2_GUEST_BASE, and HPMN and HPMD
 * to MDCR_EL2_DEBUG_TRAPS for the VM that has the PMU (MDCR_PMU); MDCR is
 * every other VM's. */
#define MDCR_BITS  0x40B10FF8AFFE0ULL  /* every field but HPMN */
#define MDCR_TRAPS 0x8084F60ULL           /* those of them that trap when 1 */
static const struct { const char *name, *enc; u64 bits; } ctl[NCTL] = {
    [HCRX]     = { "HCRX_EL2",     "s3_4_c1_c2_2", 0x70DFFCFFFULL },
    [HFGRTR]   = { "HFGRTR_EL2",   "s3_4_c1_c1_4", 0xFFF4ULL << 48 },
    [HFGWTR]   = { "HFGWTR_EL2",   "s3_4_c1_c1_5", 0xFFF4ULL << 48 },
    [HFGITR]   = { "HFGITR_EL2",   "s3_4_c1_c1_6", 0x1FULL << 55 },
    [HDFGRTR]  = { "HDFGRTR_EL2",  "s3_4_c3_c1_4", 0xFULL << 59 },
    [HDFGWTR]  = { "HDFGWTR_EL2",  "s3_4_c3_c1_5", 0x7ULL << 60 },
    [HAFGRTR]  = { "HAFGRTR_EL2",  "s3_4_c3_c1_6", 0 },
    [HFGRTR2]  = { "HFGRTR2_EL2",  "s3_4_c3_c1_2", 0x7FFFU },
    [HFGWTR2]  = { "HFGWTR2_EL2",  "s3_4_c3_c1_3", 0x7FFDU },
    [HFGITR2]  = { "HFGITR2_EL2",  "s3_4_c3_c1_7", 0x2U },
    [HDFGRTR2] = { "HDFGRTR2_EL2", "s3_4_c3_c1_0", 0x1DFFFFFU },
    [HDFGWTR2] = { "HDFGWTR2_EL2", "s3_4_c3_c1_1", 0x1F9FFBFU },
    [CPTR]     = { "CPTR_EL2",     NULL, B(8) | B(12) | B(20) | B(30) },
    [HCR]      = { "HCR_EL2",      NULL, B(40) | B(41) | B(53) | B(56) },
    [MDCR]     = { "MDCR_EL2",     NULL, MDCR_BITS },
    [MDCR_PMU] = { "MDCR_EL2 with the PMU", NULL, MDCR_BITS } };
static const struct { u8 reg; u64 bits; const char *bit, *field; u8 below; const char *why; }
contract[] = {
    { HCRX, B(0), "EnAS0", "ID_AA64ISAR1_EL1.LS64", 3, NULL },
    { HCRX, B(1), "EnALS", "ID_AA64ISAR1_EL1.LS64", 1, NULL },
    { HCRX, B(2), "EnASR", "ID_AA64ISAR1_EL1.LS64", 2, NULL },
    { HCRX, B(3) | B(4), "FnXS, FGTnXS", NULL, 0, "0 traps no TLBI nXS" },
    { HCRX, B(5), "SMPME", PFR1("SME"), 1, NULL },
    { HCRX, B(6), "TALLINT", NULL, 0, "0 traps no ALLINT write" },
    { HCRX, B(7) | B(8), "VINMI, VFNMI", PFR1("NMI"), 1, NULL },
    { HCRX, B(9), "CMOW", NULL, 0, "0 asks no more of stage 2 for a DC or IC" },
    { HCRX, B(10), "MCE2", NULL, 0, "a memcpy exception goes to EL1, vCPUs do not migrate" },
    { HCRX, B(11), "MSCEn", ISAR2("MOPS"), 1, NULL },
    { HCRX, B(14), "TCR2En", MMFR3("TCRX"), 1, NULL },
    { HCRX, B(14), "TCR2En", "ID_AA64MMFR1_EL1.HAFDBS", 3, NULL },
    { HCRX, B(15), "SCTLR2En", MMFR3("SCTLRX"), 1, NULL },
    { HCRX, B(16), "PTTWI", MMFR3("TCRX"), 1, NULL },
    { HCRX, B(17), "D128En", ISAR2("SYSREG_128"), 1, NULL },
    { HCRX, B(17), "D128En", MMFR3("D128"), 1, NULL },
    { HCRX, B(17), "D128En", "ID_AA64MMFR0_EL1.PARANGE", 7, NULL },
    { HCRX, B(17), "D128En", "ID_AA64MMFR2_EL1.VARange", 2, NULL },
    { HCRX, B(18), "EnSNERR", MMFR3("SNERR"), 1, NULL },
    { HCRX, B(18), "EnSNERR", MMFR3("ANERR"), 1, NULL },
    { HCRX, B(19), "TMEA", PFR1("DF2"), 1, NULL },
    { HCRX, B(20), "EnSDERR", MMFR3("SDERR"), 1, NULL },
    { HCRX, B(20), "EnSDERR", MMFR3("ADERR"), 1, NULL },
    { HCRX, B(21), "EnIDCP128", ISAR2("SYSINSTR_128"), 1, NULL },
    { HCRX, B(22), "GCSEn", PFR1("GCS"), 1, NULL },
    { HCRX, B(23), "EnFPM", "ID_AA64PFR2_EL1.FPMR", 1, NULL },
    { HCRX, B(23), "EnFPM", "ID_AA64FPFR0_EL1.*", 1, NULL },
    { HCRX, B(24), "PACMEn", "ID_AA64ISAR3_EL1.PACM", 1, NULL },
    { HCRX, B(26), "SRMASKEn", "ID_AA64MMFR4_EL1.SRMASK", 1, NULL },
    { HCRX, B(27) | B(32) | B(33) | B(34), "NVTGE, NVnTTLB*", NULL, 0, "nested EL2 only" },
    { HFGRTR, B(63) | B(62), "nAMAIR2_EL1, nMAIR2_EL1", MMFR3("AIE"), 1, NULL },
    { HFGRTR, B(61), "nS2POR_EL1", MMFR3("S2POE"), 1, NULL },
    { HFGRTR, B(60) | B(59), "nPOR_EL1, nPOR_EL0", MMFR3("S1POE"), 1, NULL },
    { HFGRTR, B(58) | B(57), "nPIR_EL1, nPIRE0_EL1", MMFR3("S1PIE"), 1, NULL },
    { HFGRTR, B(56), "nRCWMASK_EL1", PFR1("THE"), 1, NULL },
    { HFGRTR, B(55) | B(54), "nTPIDR2_EL0, nSMPRI_EL1", PFR1("SME"), 1, NULL },
    { HFGRTR, B(53) | B(52), "nGCS_EL1, nGCS_EL0", PFR1("GCS"), 1, NULL },
    { HFGRTR, B(50), "nACCDATA_EL1", "ID_AA64ISAR1_EL1.LS64", 3, NULL },
    { HFGITR, B(59) | B(58) | B(57), "nGCSEPP, nGCSSTR_EL1, nGCSPUSHM_EL1", PFR1("GCS"), 1, NULL },
    { HFGITR, B(56) | B(55), "nBRBIALL, nBRBINJ", DFR0("BRBE"), 1, NULL },
    { HDFGRTR, B(62), "nPMSNEVFR_EL1", DFR0("PMSVer"), 1, NULL },
    { HDFGRTR, B(61) | B(60) | B(59), "nBRBDATA, nBRBCTL, nBRBIDR", DFR0("BRBE"), 1, NULL },
    { HFGRTR2, B(0), "nPFAR_EL1", PFR1("PFAR"), 1, NULL },
    { HFGRTR2, B(1), "nERXGSR_EL1", NULL, 0, "trapped, reads 0: no error record" },
    { HFGRTR2, B(2), "nRCWSMASK_EL1", PFR1("THE"), 1, NULL },
    { HFGRTR2, 0x7FF8U, "n*MASK_EL1, n*ALIAS_EL1", "ID_AA64MMFR4_EL1.SRMASK", 1, NULL },
    { HFGITR2, B(1), "nDCCIVAPS", "ID_AA64MMFR4_EL1.PoPS", 1, NULL },
    { HDFGRTR2, B(0) | B(1), "nPMECR_EL1, nPMIAR_EL1", DFR0("SEBEP"), 1, NULL },
    { HDFGRTR2, B(0) | B(1), "nPMECR_EL1, nPMIAR_EL1", DFR1("EBEP"), 1, NULL },
    { HDFGRTR2, B(2) | B(3), "nPMICNTR_EL0, nPMICFILTR_EL0", DFR1("PMICNTR"), 1, NULL },
    { HDFGRTR2, B(4), "nPMUACR_EL1", DFR0("PMUVer"), 9, NULL },
    { HDFGRTR2, B(5), "nMDSELR_EL1", DFR0("DebugVer"), 11, NULL },
    { HDFGRTR2, B(6) | B(7), "nPMSSDATA, nPMSSCR_EL1", DFR0("PMSS"), 1, NULL },
    { HDFGRTR2, 0x7FF00U, "nSPM*", DFR1("SPMU"), 1, NULL },
    { HDFGRTR2, B(19) | B(24), "nPMSDSFR_EL1, nPMBMAR_EL1", DFR0("PMSVer"), 1, NULL },
    { HDFGRTR2, B(20), "nTRCITECR_EL1", DFR1("ITE"), 1, NULL },
    { HDFGRTR2, B(22), "nTRBMPAM_EL1", DFR0("TraceBuffer"), 1, NULL },
    { HDFGRTR2, B(23), "nMDSTEPOP_EL1", "ID_AA64DFR2_EL1.STEP", 1, NULL },
    { HDFGWTR2, B(21), "nPMZR_EL0", DFR0("PMUVer"), 9, NULL },
    { CPTR, B(8), "not TZ", "ID_AA64PFR0_EL1.SVE", 1, NULL },
    { CPTR, B(8), "not TZ", "ID_AA64ZFR0_EL1.*", 1, NULL },
    { CPTR, B(12), "not TSM", PFR1("SME"), 1, NULL },
    { CPTR, B(12), "not TSM", "ID_AA64SMFR0_EL1.*", 1, NULL },
    { CPTR, B(20), "not TTA", DFR0("TraceVer"), 1, NULL },
    { CPTR, B(20), "not TTA", "ID_DFR0_EL1.CopTrc", 1, NULL },
    { CPTR, B(30), "not TAM", "ID_AA64PFR0_EL1.AMU", 1, NULL },
    { CPTR, B(30), "not TAM", "ID_PFR0_EL1.AMU", 1, NULL },
    { HCR, B(40) | B(41), "APK, API", "ID_AA64ISAR1_EL1.APA", 1, NULL },
    { HCR, B(40) | B(41), "APK, API", "ID_AA64ISAR1_EL1.API", 1, NULL },
    { HCR, B(40) | B(41), "APK, API", "ID_AA64ISAR1_EL1.GPA", 1, NULL },
    { HCR, B(40) | B(41), "APK, API", "ID_AA64ISAR1_EL1.GPI", 1, NULL },
    { HCR, B(40) | B(41), "APK, API", ISAR2("APA3"), 1, NULL },
    { HCR, B(40) | B(41), "APK, API", ISAR2("GPA3"), 1, NULL },
    { HCR, B(40) | B(41), "APK, API", ISAR2("PAC_frac"), 1, NULL },
    { HCR, B(53), "EnSCXT", "ID_AA64PFR0_EL1.CSV2", 2, NULL },
    { HCR, B(53), "EnSCXT", "ID_PFR0_EL1.CSV2", 2, NULL },
    { HCR, B(53), "EnSCXT", PFR1("CSV2_frac"), 2, NULL },
    { HCR, B(56), "ATA", PFR1("MTE"), 1, NULL },
    { MDCR, B(5), "not TPMCR", DFR0("PMUVer"), 1, NULL },
    { MDCR, B(5), "not TPMCR", "ID_DFR0_EL1.PerfMon", 1, NULL },
    { MDCR, B(6), "not TPM", DFR0("PMUVer"), 1, NULL },
    { MDCR, B(6), "not TPM", "ID_DFR0_EL1.PerfMon", 1, NULL },
    { MDCR, B(7), "HPME", NULL, 0, "counters from HPMN up: no guest has them" },
    { MDCR, B(8), "not TDE", NULL, 0, "a guest's BRK is its own" },
    { MDCR, B(9), "not TDA", NULL, 0, "vdebug.c emulates them" },
    { MDCR, B(10), "not TDOSA", NULL, 0, "vdebug.c emulates them" },
    { MDCR, B(11), "not TDRA", NULL, 0, "MDRAR_EL1 reads 0" },
    { MDCR, B(12) | B(13), "E2PB", DFR0("PMSVer"), 1, NULL },
    { MDCR, B(14), "not TPMS", DFR0("PMSVer"), 1, NULL },
    { MDCR, B(15), "EnSPM", DFR1("SPMU"), 1, NULL },
    { MDCR, B(17), "HPMD", NULL, 0, "counting at EL2, not a guest's register" },
    { MDCR, B(19), "not TTRF", DFR0("TraceFilt"), 1, NULL },
    { MDCR, B(19), "not TTRF", "ID_DFR0_EL1.TraceFilt", 1, NULL },
    { MDCR, B(23), "HCCD", NULL, 0, "counting at EL2, not a guest's register" },
    { MDCR, B(24) | B(25), "E2TB", DFR0("TraceBuffer"), 1, NULL },
    { MDCR, B(26), "HLP", NULL, 0, "counters from HPMN up: no guest has them" },
    { MDCR, B(27), "not TDCC", NULL, 0, "TDA traps the DCC too" },
    { MDCR, B(28), "MTPME", DFR0("MTPMU"), 1, NULL },
    { MDCR, B(28), "MTPME", "ID_DFR1_EL1.MTPMU", 1, NULL },
    { MDCR, B(29), "HPMFZO", NULL, 0, "counters from HPMN up: no guest has them" },
    { MDCR, B(30) | B(31), "PMSSE", DFR0("PMSS"), 1, NULL },
    { MDCR, B(36), "HPMFZS", NULL, 0, "counters from HPMN up: no guest has them" },
    { MDCR, B(40) | B(41), "PMEE", DFR0("SEBEP"), 1, NULL },
    { MDCR, B(40) | B(41), "PMEE", DFR1("EBEP"), 1, NULL },
    { MDCR, B(43), "EBWE", DFR0("DebugVer"), 11, NULL },
    { MDCR, B(50), "EnSTEPOP", "ID_AA64DFR2_EL1.STEP", 1, NULL } };
#define NCONTRACT (sizeof(contract) / sizeof(contract[0]))

/* the register whose rows this one shares, the same bits: a write trap
 * register its read one's */
static u32 rows_of(u32 c)
{
    return c == HFGWTR ? HFGRTR : c == HDFGWTR ? HDFGRTR : c == HFGWTR2 ? HFGRTR2 :
           c == HDFGWTR2 ? HDFGRTR2 : c == MDCR_PMU ? MDCR : c;
}

static void contract_bad(u32 c, const char *bit, const char *what)
{
    fails++;
    printf("FAIL trap_fuzz: %s.%s: %s\n", ctl[c].name, bit, what);
}

static void test_id_contract(void)
{
    u64 val[NCTL];

    fixed(5);
    pmu_vm = true;                      /* the VM that sees the most */
    for (u32 c = 0; c < CPTR; c++)
        REG(sr_index(ctl[c].enc)) = ~0ULL;
    /* the least that has all of them: AMU 1, FGT 2, HCX 1 */
    REG(sr_index("s3_0_c0_c4_0")) = B(44);
    REG(sr_index("s3_0_c0_c7_0")) = B(57);
    REG(sr_index("s3_0_c0_c7_1")) = B(40);
    HCRX_EL2_INIT();
    FGT_EL2_INIT();
    for (u32 i = 0; i < ID_NFIELDS; i++) {      /* a CPU with everything */
        char name[20];

        snprintf(name, sizeof(name), "s3_0_c0_c%u_%u", id_fields[i].crm, id_fields[i].op2);
        REG(sr_index(name)) = ~0ULL;
    }
    REG(R_DFR0) &= ~(6ULL << 8);        /* PMUVer 9: 0xF is no PMUv3, and hidden */
    for (u32 c = 0; c < NCTL; c++) {
        u64 known = 0;

        val[c] = c == CPTR ? ~CPTR_EL2_INIT & ctl[c].bits :     /* a 1 traps */
                 c == HCR  ? HCR_EL2_GUEST_BASE & ctl[c].bits :
                 c == MDCR ? MDCR_EL2_TRAPS ^ MDCR_TRAPS :
                 c == MDCR_PMU ? MDCR_EL2_DEBUG_TRAPS ^ MDCR_TRAPS : REG(sr_index(ctl[c].enc));
        pmu_vm = c != MDCR;
        checks++;
        if ((val[c] & ~ctl[c].bits) != 0U)      /* ~0 too: not written */
            contract_bad(c, "*", "not written, or a trap bit set");
        for (u32 i = 0; i < NCONTRACT; i++) {
            /* nPMZR is the write register's alone */
            const bool mine = contract[i].reg == c || contract[i].reg == rows_of(c);
            const u64 off = mine ? contract[i].bits & ctl[c].bits & ~val[c] : 0U;
            const char *const f = contract[i].field;
            const size_t len = f != NULL ? strlen(f) : 0U;
            u32 found = 0;

            known |= mine ? contract[i].bits : 0U;
            checks++;
            if (!mine || off == 0U || f == NULL)
                continue;
            for (u32 k = 0; k < ID_NFIELDS; k++) {
                const struct id_field *const d = &id_fields[k];

                if (f[len - 1U] == '*' ? strncmp(f, d->name, len - 1U) != 0
                                       : strcmp(f, d->name) != 0)
                    continue;
                found++;
                const u64 got = id_read(d->crm, d->op2, 1) >> d->lsb & id_field_max(d);

                if (got >= contract[i].below) {
                    fails++;
                    printf("FAIL trap_fuzz: %s.%s is 0, yet %s reads %llu\n", ctl[c].name,
                           contract[i].bit, d->name, (unsigned long long)got);
                }
            }
            if (found == 0U)
                contract_bad(c, contract[i].bit, "no such ID field");
        }
        checks++;
        if ((ctl[c].bits & ~known) != 0U)
            contract_bad(c, "*", "an enable bit with no row");
    }
    CHECK(val[HCRX] == B(11) && (id_read(6, 2, 1) >> 16 & 15U) != 0U,
          "HCRX_EL2 is MSCEn alone, and the guest has FEAT_MOPS");
}

static void mdcr_is(const char *whose, u64 got, u64 want)
{
    checks++;
    if (got == want)
        return;
    fails++;
    printf("FAIL trap_fuzz: MDCR_EL2 %s is 0x%llx, want 0x%llx:", whose, (unsigned long long)got,
           (unsigned long long)want);
    for (u32 b = 0; b < 64U; b++) {
        const char *name = b < 5U ? "HPMN" : "?";

        for (u32 i = 0; i < NCONTRACT; i++)
            if (contract[i].reg == MDCR && (contract[i].bits & B(b)) != 0U)
                name = strncmp(contract[i].bit, "not ", 4) == 0 ? contract[i].bit + 4
                                                                : contract[i].bit;
        if (((got ^ want) >> b & 1U) != 0U)
            printf(" %s (bit %u) is %u", name, b, (u32)(got >> b & 1U));
    }
    printf("\n");
}

/* MDCR_EL2 after the boot code ran on old. The macro's asm does not tell
 * the compiler that it reads and writes sr[]. */
static u64 mdcr_boot(u64 old)
{
    const u32 r = sr_index("mdcr_el2");

    REG(r) = old;
    __asm__ volatile("" ::: "memory");
    MDCR_EL2_INIT();
    __asm__ volatile("" ::: "memory");
    return REG(r);
}

/* The traps themselves, in numbers: test_id_contract finds a register
 * trapped yet reported, not one that is hidden and does not trap. Set are
 * TPMCR, TPM, TDA, TDOSA, TDRA, TPMS and TTRF; HPMN stays. */
static void test_mdcr(void)
{
    mdcr_is("at boot, HPMN 0,", mdcr_boot(~0x1FULL), 0x84E60U);
    mdcr_is("at boot, HPMN 31,", mdcr_boot(~0ULL), 0x84E7FU);
    mdcr_is("of a VM with the PMU, less HPMN and HPMD,", MDCR_EL2_DEBUG_TRAPS, 0x84E00U);
}

/* The PMU's version, 64-bit and AArch32: at most 8 (PMUv3p8) for the VM
 * that has the PMU, 0 for any other and for 0xF, IMPLEMENTATION DEFINED. */
static void test_id_pmu(void)
{
    static const char what[] = "ID_AA64DFR0_EL1.PMUVer or ID_DFR0_EL1.PerfMon, by the VM";

    for (u32 ver = 0; ver < 16U; ver++) {
        for (u32 has = 0; has < 2U; has++) {
            const u64 want = has == 0U || ver == 15U ? 0U : ver < 8U ? ver : 8U;

            fixed(5);
            pmu_vm = has != 0U;
            REG(R_DFR0) = (u64)ver << 8;
            REG(sr_index("s3_0_c0_c1_2")) = (u64)ver << 24;
            CHECK(id_read(5, 0, 1) == want << 8 && id_read(1, 2, 1) == want << 24, what);
        }
    }
}

/* ---- the run ------------------------------------------------------------------- */
static void one_step(void)
{
    static struct vm shadow[NV];
    const bool look = (step & 63U) == 0U;

    V = &vm[pick(NV)].vcpu[pick(NCPU)];
    percpu[0].cur_vcpu = V;
    insn_word = 0;
    if (look)
        memcpy(shadow, vm, sizeof(vm));
    switch (pick(16)) {
    case 0:  t_wfx(); break;
    case 1:  t_call(false); break;
    case 2:  t_call(true); break;
    case 3:
    case 4:
    case 5:
    case 6:
    case 7:  t_sys(); break;
    case 8:
    case 9:
    case 10: t_isv1(); break;
    case 11:
    case 12: t_isv0(); break;
    case 13: t_abort(); break;
    case 14: t_cp(); break;
    default: t_feature(); break;
    }
    for (u32 i = 0; look && i < NV * VCPUS_PER_VM; i++) {
        const u32 v = i / VCPUS_PER_VM, c = i % VCPUS_PER_VM;

        CHECK(&vm[v].vcpu[c] == V ||
              memcmp(&shadow[v].vcpu[c], &vm[v].vcpu[c], sizeof(struct vcpu)) == 0,
              "another vCPU changed");
    }
}

static void totals(void)
{
    for (u32 i = 0; i < nkind; i++)
        printf("  %10llu x %s\n", (unsigned long long)kind[i].n, kind[i].what);
    nkind = 0;
}

int main(void)
{
    const char *e = getenv("TRAP_FUZZ_SEED"), *n = getenv("TRAP_FUZZ_STEPS"),
               *dir = getenv("TRAP_FUZZ_DIRECTED");
    const u32 steps = n != NULL ? (u32)strtoul(n, NULL, 0) : 300000U;
    const u64 from = e != NULL ? strtoull(e, NULL, 0) : 1U, to = e != NULL ? from : 3U;

    for (u32 i = 0; i < NV; i++) {
        cfg[i] = vm_configs[i];
        vm[i].id = i;
        vm[i].config = &cfg[i];
        for (u32 j = 0; j < NCPU; j++) {
            struct vcpu *const v = &vm[i].vcpu[j];

            v->owner = &vm[i];
            v->vcpu_idx = j;
            v->arch.hcr_el2 = HCR_EL2_GUEST_BASE;
            v->arch.dbg.oslk = true;            /* as a CPU comes out of reset */
        }
        if (mmio_bus_register(&vm[i], DEV, 0x1000, device, NULL) != 0)
            return 1;
    }
    io_req_pages_init(NV);
    if (dir == NULL || strcmp(dir, "0") != 0) {
        directed = true;
        test_feature_undef();
        test_wfit();
        test_wfi_wake();
        test_debug_values();
        test_btype();
        test_id_contract();
        test_mdcr();
        test_id_pmu();
        totals();
        directed = false;
    }
    for (seed = from; seed <= to; seed++) {
        rs = seed * 0x9E3779B97F4A7C15ULL + 1U;
        rs = rs != 0U ? rs : 1U;
        memset(hits, 0, sizeof(hits));
        for (step = 0; step < steps; step++)
            one_step();
        printf("trap_fuzz: seed %llu, %u steps:", (unsigned long long)seed, steps);
        for (u32 i = 0; i < NC; i++)
            printf(" %s %llu", class_name[i], (unsigned long long)hits[i]);
        printf("\n");
        for (u32 i = 0; i < NC && steps >= 300000U; i++) {
            if (hits[i] < 1000U) {
                printf("FAIL trap_fuzz: %s only %llu times\n", class_name[i],
                       (unsigned long long)hits[i]);
                fails++;
            }
        }
        totals();
    }
    printf("trap_fuzz %s (%llu checks)\n", fails != 0U ? "FAIL" : "PASS",
           (unsigned long long)checks);
    return fails != 0U;
}
