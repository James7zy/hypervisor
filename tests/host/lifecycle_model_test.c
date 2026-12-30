/* SPDX-License-Identifier: BSD-3-Clause */
/* Guests started, paused, reset, destroyed, moved and stopping themselves
 * through the real run loop, on five pCPUs, against a model of what PSCI, the
 * GIC and the lifecycle ADRs promise. Linked, not copied: the scheduler, the
 * lifecycle, vPSCI, the timer queue, the vtimer, the watchdog, the virq core,
 * the EL2 interrupt handler, the whole vGIC with its virtual ITS, the
 * passthrough table, arm64's vCPU save and restore (guest/vm.c) and
 * handle_wfx (cut out of vmexit.c by the Makefile). The hardware is a
 * register file by name, one per pCPU, and of the physical GIC PPI 27, 30 and 23,
 * the maintenance PPI (worked out of the live list registers), six
 * passed-through SPIs and the LPIs of a passed-through function: its driver
 * (gic_its.c) is linked too, and the commands it sends are carried out here.
 *
 * Every pCPU is a coroutine on one thread. lifecycle/hook.h lets the seed
 * switch at each atomic access and lock, so a run is its seed's alone:
 * sequentially consistent, no weak ordering (the TSan tests' part). pCPU0-1
 * are the Service VM's operators, pCPU2-4 run sched_loop.
 *
 * Checked, each where it breaks (the text of CK says what was promised):
 *   1 a vCPU is loaded, entered, saved and flushed only on the pCPU it is
 *     bound to, on one at a time;
 *   2 once its VM's pause is confirmed nothing runs or saves it;
 *   3 what it finds in its registers is what it left there: the same boot's,
 *     and zero after a CPU_ON or a reset;
 *   4 a CPU_ON that succeeds starts it once, at its entry point, with its
 *     context id; the refusals are PSCI's;
 *   5 an OFF vCPU stops, and no vCPU starts in a VM that is stopping;
 *   6 a rebooted static VM finds its RAM as at its first boot;
 *   7 once all is quiet: nothing runnable waits, no interrupt is lost, none
 *     sleeps past its timer, no lock is held, every pause is confirmed;
 *   8 a pCPU gets something done between two interrupts;
 *   9 an interrupt a guest takes was sent to this boot of it;
 *  10 no vCPU enters its guest over an interrupt whose kick is spent, and
 *     none sleeps or runs on past one that nobody is about to bring it;
 *  11 a passed-through line reaches the guest it is bound to, once for each
 *     time EL2 took it, and no guest deactivates another's; once quiet it is
 *     enabled and not Active, and disabled if it is nobody's;
 *  12 an LPI reaches the vCPU its ITS commands say, no more often than sent
 *     in this boot, and not once it is disabled and the INV done;
 *  13 a VM loses the time of two LPIs of another's vector at the most till
 *     that VM's vCPU has been back on the pCPU;
 *  14 a real-time vCPU's EL1 physical timer interrupts it, asleep or not, once
 *     each time it is due and while its ISENABLER0 says so; no other VM's does.
 *
 * Accepted (the specs spi-ack-owner, passthrough-release-gaps): an interrupt
 * EL2 took before a line or a vector changed hands may arrive once at its old
 * or new owner; MOVI, CLEAR and DISCARD leave a listed copy, and an SPI
 * listed before its reroute ends on its old target.
 *
 * LIFE_SEED (first), LIFE_SEEDS (how many), LIFE_STEPS (each); LIFE_CASES=0
 * leaves the directed cases out, LIFE_MASK=<bit per CK id> a check. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sanitizer/asan_interface.h>
#include <types.h>
#include <vm.h>
#define vm_configs life_decl_configs        /* const there; the cases move VMs */
#include <vm_config.h>
#undef vm_configs
#include <percpu.h>
#include <board.h>
#include <sched.h>
#include <cpu.h>
#include <io_req.h>
#include <virq.h>
#include <mmio.h>
#include <vwdt.h>
#include <vtimer.h>
#include <hv_timer.h>
#include <arch/psci.h>
#include "vgic.h"
#include "vgic_lr.h"
#include "vgic_sgi.h"
#include "vgic_v3_mmio.h"
#include "gic_v3.h"
#include "fp.h"
#include "vpsci.h"
#include "vgic_its.h"
#include <gic_its.h>
#include <ptdev.h>
#include <irq_owner.h>
#include <arch/sysreg.h>
#include LIFE_WFX                           /* handle_wfx, the product's text */
#undef asm
#undef __asm__
#undef volatile
/* the model's own accesses are no pCPU's */
#undef __atomic_load_n
#undef __atomic_store_n
#undef __atomic_exchange_n
#undef __atomic_compare_exchange_n

void el2_irq_handler(void);

#define NG    2U                            /* the first guest pCPU */
#define NV    (NR_VMS * VCPUS_PER_VM)
#define SV(v) ((v)->owner->id * (u32)VCPUS_PER_VM + (v)->vcpu_idx)
#define VN    "vCPU %u.%u"
#define VA(v) (v)->owner->id, (v)->vcpu_idx
#define T27   BOARD_VTIMER_IRQ
#define T30   30U                           /* the EL1 physical timer's PPI */
#define NSPI  6U                            /* a VM's own SPIs, and its watchdog's */
#define SPI(m) (64U + 8U * (m)->id)
#define WDT_VIRQ(m) (SPI(m) + NSPI)
#define TICK_NEVER (~0ULL)

/* ---- the machine ------------------------------------------------------- */
enum { R_NONE, R_CNTPCT, R_CNTFRQ, R_CNTV_CTL, R_CNTV_CVAL, R_CNTHP_CTL, R_CNTHP_CVAL, R_HCR,
       R_PFR0, R_VMPIDR, R_VTTBR, R_ICH_HCR, R_ICH_VMCR, R_LR0, R_LR1, R_LR2, R_LR3, R_VTR, R_DFR0, R_PMCR, R_CNTP_CTL,
       R_CNTP_CVAL, R_CNTVOFF };
#define R_MAX 160U
static const char *sr_name[R_MAX] = {
    "", "CNTPCT_EL0", "CNTFRQ_EL0", "CNTV_CTL_EL0", "CNTV_CVAL_EL0", "CNTHP_CTL_EL2",
    "CNTHP_CVAL_EL2", "HCR_EL2", "ID_AA64PFR0_EL1", "VMPIDR_EL2", "VTTBR_EL2", "ICH_HCR_EL2",
    "ICH_VMCR_EL2", "ICH_LR0_EL2", "ICH_LR1_EL2", "ICH_LR2_EL2", "ICH_LR3_EL2", "ICH_VTR_EL2",
    "ID_AA64DFR0_EL1", "PMCR_EL0", "CNTP_CTL_EL0", "CNTP_CVAL_EL0", "CNTVOFF_EL2",
};
static struct hw {
    u64 sr[R_MAX];
    struct fp_state fp;
    struct vcpu *res;                       /* whose registers these are */
    u32 kick;
    bool kact;                              /* the kick is Active: not signalled, one that comes stays pending */
    u32 takes;                              /* interrupts since EL2 was entered for one */
    bool act27, pend27, en27;               /* PPI 27 at the GIC */
    bool act30, pend30, en30;               /* PPI 30, whose level is the CNTP */
    bool act23, en23, pend23, ovf23;        /* PPI 23, and the PMU's level */
    bool in_guest, in_run, asleep;
    u32 acked;                              /* the last interrupt EL2 took */
    u32 storm, off_ops, rpr;
    u32 outs;                               /* times it was out of the hypervisor's code */
    void *jb[5], *jb_sp;
} hw[NR_CPUS];
#define R(p, r) hw[p].sr[R_##r]

struct vm_config vm_configs[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .vcpu_pcpu = { 2, 3, 3, 3 }, .nr_vcpus = 2, .entry = 0x1000, .arch.vmid = 1 },
    [2] = { .vcpu_pcpu = { 2, 3, 3, 3 }, .nr_vcpus = 2, .entry = 0x2000, .arch.vmid = 2,
            .load_order = VM_LOAD_POST_LAUNCHED },
    [3] = { .vcpu_pcpu = { 4, 4, 3, 3 }, .nr_vcpus = 2, .entry = 0x3000, .arch.vmid = 3,
            .load_order = VM_LOAD_POST_LAUNCHED },
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];
static u8 ram[3 * 4096] __attribute__((aligned(4096)));  /* VM1's */
#define IMG_OFF 512U
#define IMG_LEN 512U
static u8 image[IMG_LEN], image_copy[IMG_LEN];

/* the passed-through SPIs, by the same INTID in the guest */
#define NPL     6U
#define PL0     40U
#define PLID(i) (PL0 + (i))
#define PLBITS  (((1U << NPL) - 1U) << (PL0 - 32U))     /* in GICD register 1 */
#define LEVEL(i) ((i) < 3U)                 /* the others are edges */
static struct pl {
    bool en, act, pend, line;               /* the distributor's; line: a level */
    u32 cpu;
    u32 taking;                             /* pCPUs between its acknowledge and its priority drop */
    u32 vm, next;                           /* bound to, being bound to (0: none) */
    u32 last;                               /* bound to before */
    bool owed;                              /* an edge its guest has not taken */
    u32 avail[NR_VMS];                      /* taken by EL2, not yet by that guest */
} pl[NPL];
/* the physical ITS's events, by their LPI; and each Redistributor's LPIs: the
 * pending ones, whose configuration it holds, what that says, and which an INV
 * told it to read again; the events a MOVI took from it, no SYNC since */
static struct { bool used; u16 dev; u32 ev, cpu, vm, taking; } sl[PTDEV_MSI_MAX];
static struct { u64 pend, known, en, inv, left; } rdist[NR_CPUS];
static u32 its_syncs, its_cmds, its_cwr;    /* its_cwr: writes to GITS_CWRITER */
static u32 vm_runs[NR_CPUS][NR_VMS];        /* switch-ins, a guest entry or not */
static struct { u32 run, n; } foreign[NR_CPUS][NR_VMS];     /* LPIs of that VM taken there in another's time */
static u32 lpi_stolen;                      /* directed: LPIs of others pCPU2 took with VM3's vCPU current */
/* the passed-through function, a VM's at a time */
static struct { u32 vm, busy; bool armed; } fn;     /* busy: in its owner's traps; armed: it may send */

/* A VM's LPIs: events 0-5 of its device model's device, 0-3 of the
 * function. Its guest's tables, in RAM VM2 and VM3 have for that. */
#define NLPI    10U
#define NEMU    6U
#define DEV_EMU 5U
#define DEV_PT  0x10U
#define LDEV(n) ((n) < NEMU ? DEV_EMU : DEV_PT)
#define LEV(n)  ((n) < NEMU ? (n) : (n) - NEMU)
#define LPI(n)  (VGIC_LPI_BASE + 3U * (n))  /* all in the first word of the pending sets */
#define DOORBELL (BOARD_GIC_ITS_BASE + GITS_TRANSLATER)
#define GRAM    0x40000000ULL
#define GRAM_SZ 0x10000U
#define G_DEV   0x1000U
#define G_COLL  0x2000U
#define G_CMDQ  0x3000U                     /* one page: 128 commands */
#define G_PROP  0x4000U
#define G_ITT   0x8000U
enum { MOVI = 1, INT = 3, CLEAR = 4, SYNC = 5, MAPD = 8, MAPC = 9, MAPTI = 0xA, INV = 0xC, INVALL = 0xD,
       MOVALL = 0xE, DISCARD = 0xF };       /* ITS commands, the guests' and EL2's */
static u8 gram[NR_VMS][GRAM_SZ] __attribute__((aligned(65536)));
static bool mapped[NR_VMS];                 /* it has Stage-2 tables */
static bool hush;                           /* no yield: see stage2_gpa2hpa */

/* ---- the model --------------------------------------------------------- */
static struct mv {
    u64 tok, gpr;           /* what its guest last left in its registers */
    u64 vcval, pcval, pctl; /* and in its timers */
    u32 owed;               /* SGIs sent to it and not taken: bits 0-15 */
    u32 ev, fly;            /* events that may change its power state */
    u32 busy;
    u16 act;                /* the INTID it is servicing, + 1 */
    bool loaded, booted, reset, on, io, armed, x0_set, gic_up;
    u64 x0;
    bool told;              /* a kick was sent for what waits for it, no flush since */
    bool stuck;             /* see lost_wakes, */
    u32 outs[NR_CPUS];      /* and what each pCPU's must reach */
} mv[NV];
static struct { u32 gen, spi_sent, spi_owed; bool ram_clean; } mm[NR_VMS];
/* an LPI as its guest set it up. open: a command on it is under way; en, off:
 * what the last INV done made of it, both clear in between */
static struct lpim { bool map, owed, en, off; u32 col, avail, takes, clr, open; } lp[NR_VMS][NLPI];
static u32 late[NR_VMS][NLPI];              /* a message EL2 took from a slot since freed */
/* its ITS driver's lock and state */
static struct { bool busy, up, coll[VCPUS_PER_VM]; } its[NR_VMS];
#define NCALL 4096U
static struct oncall { struct vcpu *t; u32 gen; bool used, done; u64 ret; } calls[NCALL];
static u32 ncall = 1;

static u32 me, den = 4, hot, wdt_mode, move_w, svc_gap = 200, gic_w = 14;
static bool calm;                           /* the operators only keep VMs going */
static bool pair;                           /* VM2 real-time on pCPU2-3, the others on 4 */
static u64 now, steps, rng, uniq, seed, max_steps, mask;
static u64 burst, settle_at;                /* a burst of CPU_ONs into one VM */
static u32 burst_vm, burst_t;
static bool running, settle, quiet;
static const char *what = "random";         /* the case, for the messages */
static bool (*until)(void);                 /* directed: stop once it holds, */
static u64 until_step;                      /* or at this step */
enum todo { TD_RUN, TD_WFI, TD_IDLE, TD_SUSPEND, TD_OFF, TD_TIMER, TD_HOLD, TD_CPU_ON,
            TD_OFF_NOW,                     /* CPU_OFF, whatever it is servicing */
            TD_PEND_WFI, TD_PEND_SUSPEND, TD_PEND_ACTIVE, TD_PEND_MASKED,   /* PPI 27 by hand, in its handler */
            TD_PEND_EOI, TD_PEND_EOI23,     /* PPI 27, 23: pended so and ended, no more */
            TD_SGI, TD_ISPENDR, TD_ISENABLER,       /* vCPU 1: an interrupt for vCPU 0 */
            TD_WR,                          /* wr_val to wr_at */
            TD_MASKED,                      /* its timer line high, its PPI 27 disabled */
            TD_CNTP,                        /* WFI till its CNTP is due */
            TD_FN };                        /* the function's vector 0 off and on */
static u64 wr_at;
static u32 wr_val;
static bool cpu_on_0;                       /* TD_CPU_ON is of vCPU 0, not 1 */
static enum todo todo[NV];
static u32 got[NV], got27[NV], got23[NV];   /* directed: SPIs taken, by bit; timer and PMU interrupts */
static u32 got30[NV];                       /* CNTP interrupts, */
static u32 high30;                          /* how many handlers leave the timer due, */
static u64 end30;                           /* and what the others write to CNTP_CTL */
static u16 first[16];                       /* INTIDs in the order they were first taken, */
static u32 firsts;                          /* and how many */
static u32 gotl[NV];                        /* LPIs, by bit */

enum cov { C_LOAD, C_CPU_ON, C_REFUSED, C_ON_PENDING, C_ALREADY, C_REBOOT, C_DM_RESET, C_RELAUNCH,
           C_MOVED, C_WAKE_TIMER, C_BLOCK, C_WFI, C_SUSPEND, C_CPU_OFF, C_STOP, C_SGI,
           C_SPI, C_TIMER, C_MAINT, C_IDLE_PPI, C_WDT, C_IO, C_HAND, C_OVF, C_SETTLED,
           C_MSI, C_MSI_NO, C_LPI, C_PLPI, C_CMD, C_BIND, C_BUSY, C_RELEASE, C_LINE, C_LINE_TAKEN,
           C_REROUTE, C_NEW_VM, C_UIE, C_FULL, C_CNTP, C_NR };
static const char *const cov_name[C_NR] = {
    "loads", "CPU_ON", "refused", "ON_PENDING", "ALREADY_ON", "reboots", "DM resets", "relaunches",
    "moved", "timer wakes", "blocks", "trapped WFIs", "suspends", "CPU_OFF", "guest stops", "SGIs",
    "SPIs", "timer PPIs", "maintenance", "PPIs with no vCPU", "watchdog", "I/O", "hand-pended timers slept on",
    "PMU overflows", "settled", "MSIs", "refused MSIs", "LPIs taken", "physical LPIs", "ITS commands",
    "lines bound", "lines busy", "lines released", "line interrupts", "lines taken", "reroutes",
    "lines to another VM", "underflows", "lists full of lines", "CNTP interrupts" };
static u64 *cov;                            /* shared with the parent */
#define COV(c) (cov[c]++)

static u64 rnd(u64 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return n != 0U ? rng % n : 0U;
}

static void dump(void)
{
    for (u32 i = 1; i < NR_VMS; i++) {
        printf("  vm%u lc %u pause %lx restart %lx scrub %lx stopping %u:", i, (unsigned)vm[i].lc,
               vm[i].pause_state, vm[i].restart, vm[i].scrub_left, vm[i].stopping);
        for (u32 j = 0; j < vm[i].config->nr_vcpus; j++)
            printf(" [%u on pCPU%u state %u leaving %u]", j, vm[i].config->vcpu_pcpu[j],
                   (unsigned)vm[i].vcpu[j].state, vm[i].vcpu[j].leaving);
        printf(" SPIs owed %x\n", mm[i].spi_owed);
        for (u32 j = 0; j < vm[i].config->nr_vcpus; j++) {
            const struct vcpu *v = &vm[i].vcpu[j];

            printf("    %u: saved list %lx %lx %lx %lx, pending SPIs %lx %lx SGIs %x LPIs %lx, in service %d\n", j,
                   v->arch.ich_lr[0], v->arch.ich_lr[1], v->arch.ich_lr[2], v->arch.ich_lr[3], v->arch.spi_pend[0],
                   v->arch.spi_pend[1], v->arch.sgi_pending, vm[i].arch.its.lpi_pend[j][0], (int)mv[SV(v)].act - 1);
        }
    }
    for (u32 i = 0; i < NPL; i++)
        printf("  SPI %u: VM%u's, to pCPU%u%s%s%s%s%s\n", PLID(i), pl[i].vm, pl[i].cpu, pl[i].en ? ", enabled" : "",
               pl[i].act ? ", Active" : "", pl[i].pend ? ", pending" : "", pl[i].line ? ", high" : "",
               pl[i].owed ? ", owed" : "");
    for (u32 p = NG; p < NR_CPUS; p++)
        printf("  pCPU%u holds %d, current %d%s%s%s\n", p, hw[p].res != NULL ? (int)SV(hw[p].res) : -1,
               percpu[p].cur_vcpu != NULL ? (int)SV(percpu[p].cur_vcpu) : -1,
               hw[p].in_guest ? ", in the guest" : "", hw[p].asleep ? ", asleep" : "",
               hw[p].kick != 0U ? ", kicked" : "");
}
#define CHECKED 3                           /* a child's exit after its own message */
#define FAIL(id, ...) do { \
        if (((mask >> (id)) & 1U) == 0U) { \
            printf("FAIL %s: seed %lu step %lu pCPU%u: [%u] ", what, seed, steps, me, (unsigned)(id)); \
            printf(__VA_ARGS__); \
            printf(" (line %d)\n", __LINE__); \
            dump(); \
            fflush(stdout); \
            _exit(CHECKED); \
        } \
    } while (0)
#define CK(id, c, ...) do { if (!(c)) FAIL(id, __VA_ARGS__); } while (0)
/* a directed case that did not get where it wanted proves nothing */
#define PRE(c) do { if (!(c)) FAIL(63, "the case never got to: %s", #c); } while (0)

static u32 bound_to(const struct vcpu *v) { return v->owner->config->vcpu_pcpu[v->vcpu_idx]; }
static bool quiesced(const struct vm *m)    /* vm_pause_query, without its yields */
{
    if ((m->pause_state & 1U) == 0U)
        return false;
    for (u32 i = 0; i < m->config->nr_vcpus; i++)
        if (m->pause_ack[m->config->vcpu_pcpu[i]] != m->pause_state)
            return false;
    return true;
}

static bool line23(u32 p);
static bool line27(u32 p);
static bool line_maint(u32 p);
static u32 lpi_bit(u32 n) { return 1U << (LPI(n) - VGIC_LPI_BASE); }
static bool lpi_waits(const struct vcpu *v)
{
    const struct vits *t = &v->owner->arch.its;

    for (u32 n = 0; vits_present(v->owner) && t->lpi_pend[v->vcpu_idx][0] != 0U && n < NLPI; n++)
        if ((t->lpi_pend[v->vcpu_idx][0] & lpi_bit(n)) != 0U && (t->lpi_cfg[LPI(n) - VGIC_LPI_BASE] & 1U) != 0U)
            return true;
    return false;
}
/* An SGI, a PPI, an SPI or an LPI its guest could take waits in v's pending sets, in
 * no list register. */
static bool waits(const struct vcpu *v)
{
    const struct vm *m = v->owner;
    u32 w = SPI(m) / 32U, r = m->arch.vgicr[v->vcpu_idx].isenabler0 & m->arch.vgicr[v->vcpu_idx].igroupr0;

    return (m->arch.vgicd.ctlr & 2U) != 0U &&
           (lpi_waits(v) || ((v->arch.sgi_pending | (u32)v->arch.spi_pend[0]) & r) != 0U ||
            ((u32)(v->arch.spi_pend[0] >> 32) & m->arch.vgicd.enabled[1] & m->arch.vgicd.igroupr[1]) != 0U ||
            ((u32)(v->arch.spi_pend[w / 2U] >> (32U * (w % 2U))) &
             m->arch.vgicd.enabled[w] & m->arch.vgicd.igroupr[w]) != 0U);
}
/* pCPU p's guest ending an interrupt it holds brings EL2 back to refill */
static bool refill(u32 p)
{
    for (u32 i = 1; i < 4U; i++) {
        u64 lr = hw[p].sr[R_LR0 + i];

        if ((lr >> 62) != 0U && (lr & (ICH_LR_HW | ICH_LR_EOI)) == ICH_LR_EOI)
            return true;
    }
    return (R(p, ICH_HCR) & ICH_HCR_EL2_UIE) != 0U || line_maint(p);
}
/* An interrupt waits for v, which does not go to get it: where it stays.
 * Neither its timer nor its time slice counts: a real-time vCPU has none. */
static const char *stays(const struct vcpu *v)
{
    u32 p = bound_to(v);
    const struct hw *h = &hw[p];
    bool cur = percpu[p].cur_vcpu == v, listed = false;

    if (v->state == VCPU_RUNNING)
        return h->in_guest && h->res == v && h->kick == 0U && waits(v) && !refill(p) ? "in its guest" : NULL;
    if (v->state != VCPU_BLOCKED || (cur && (h->kick != 0U || line27(p))) || line23(p))
        return NULL;
    for (u32 i = 0; i < 4U; i++)
        listed = listed || ((v->arch.ich_lr[i] >> 62) & 1U) != 0U;
    return listed || waits(v) || (v->arch.timer_ppi_pend && !v->arch.timer_ppi_active) ||
           (vm_arch_pmu(v->owner) && h->ovf23 && !h->act23) ? "BLOCKED" : NULL;
}
/* Who makes an interrupt pending kicks or wakes its vCPU before it leaves the
 * hypervisor. So once every pCPU found in there has been out of it, nobody
 * is on the way any more: no count of steps, whatever the code does. */
static void lost_wakes(void)
{
    for (u32 i = VCPUS_PER_VM; i < NV; i++) {
        struct vcpu *v = &vm[i / VCPUS_PER_VM].vcpu[i % VCPUS_PER_VM];
        struct mv *k = &mv[i];
        const char *w = v->owner->lc == VM_LC_STARTED ? stays(v) : NULL;
        bool out = k->stuck;

        for (u32 p = 0; w != NULL && p < NR_CPUS; p++) {
            if (!k->stuck)
                k->outs[p] = hw[p].outs + !(hw[p].in_guest || hw[p].asleep);
            out = out && hw[p].outs >= k->outs[p];
        }
        k->stuck = w != NULL;
        CK(47, w == NULL || !out, VN " stays %s, an interrupt waits for it and nobody is on the way", VA(v), w);
    }
}

/* ---- the coroutines ---------------------------------------------------- */
#define STK 49152U
static struct { void *sp; bool live; } co[NR_CPUS];
void life_switch(void **save, void *to);
__asm__(".text\n.globl life_switch\nlife_switch:\n"
        "push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
        "mov %rsp,(%rdi)\nmov %rsi,%rsp\n"
        "pop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n");

static bool line27(u32 p)
{
    return hw[p].en27 && !hw[p].act27 &&
           (hw[p].pend27 || ((R(p, CNTV_CTL) & 3U) == 1U && now >= R(p, CNTV_CVAL)));
}
/* GICv3 ICH_MISR_EL2: EOI (an Invalid software slot marked EOI) or U (at
 * most one valid slot, UIE set); nothing with En clear. A level. */
static bool line_maint(u32 p)
{
    u32 valid = 0;
    bool eoi = false;

    if ((R(p, ICH_HCR) & ICH_HCR_EL2_EN) == 0U)
        return false;
    for (u32 i = 0; i < 4U; i++) {
        u64 lr = hw[p].sr[R_LR0 + i];

        valid += (lr >> 62) != 0U;
        eoi = eoi || ((lr >> 62) == 0U && (lr & (ICH_LR_HW | ICH_LR_EOI)) == ICH_LR_EOI);
    }
    return eoi || ((R(p, ICH_HCR) & ICH_HCR_EL2_UIE) != 0U && valid <= 1U);
}
static bool line30(u32 p)
{
    return hw[p].en30 && !hw[p].act30 &&
           (hw[p].pend30 || ((R(p, CNTP_CTL) & 3U) == 1U && now >= R(p, CNTP_CVAL)));
}
static bool line_hyp(u32 p) { return (R(p, CNTHP_CTL) & 1U) != 0U && now >= R(p, CNTHP_CVAL); }
static bool line23(u32 p) { return (hw[p].ovf23 || hw[p].pend23) && hw[p].en23 && !hw[p].act23; }
static const u8 *lpi_prop(u32 p);
static u32 line_spi(u32 p)                  /* which passed-through one; NPL: none */
{
    u32 i;

    for (i = 0; i < NPL; i++)
        if (pl[i].en && !pl[i].act && pl[i].cpu == p && (pl[i].pend || pl[i].line))
            break;
    return i;
}
/* The LPIs it may signal. It reads a configuration byte once and keeps it
 * till the event's INV, wherever the event goes meanwhile. */
static u64 lready(u32 p)
{
    const u8 *prop;

    if (rdist[p].pend == 0U)
        return 0;
    prop = lpi_prop(p);
    for (u64 b = rdist[p].pend & ~rdist[p].known; b != 0U; b &= b - 1U)
        rdist[p].en |= (u64)(prop[__builtin_ctzll(b)] & 1U) << __builtin_ctzll(b);
    rdist[p].known |= rdist[p].pend;
    return rdist[p].pend & rdist[p].en;
}
static bool irq(u32 p)
{
    return (hw[p].kick != 0U && !hw[p].kact) || line23(p) || line_maint(p) || line_hyp(p) || line27(p) ||
           line30(p) || line_spi(p) != NPL || lready(p) != 0U;
}
static bool can(u32 p) { return !hw[p].asleep || irq(p); }

static void to(u32 p)
{
    u32 o = me;

    if (p == o)
        return;
    me = p;
    host_this_percpu = &percpu[p];
    life_switch(&co[o].sp, co[p].sp);
}
static void switch_any(bool other)
{
    u32 k = (u32)rnd(NR_CPUS);

    for (u32 i = 0; i < NR_CPUS; i++) {
        u32 p = (k + i) % NR_CPUS;

        if ((!other || p != me) && can(p)) {
            to(p);
            return;
        }
    }
}
static void tick(void)
{
    steps++;
    now++;
    if (until == NULL && steps % 64U == 0U)
        lost_wakes();
    if (settle)
        CK(37, steps - settle_at < 200000U, "the machine never settles");
}
static bool crossing;                       /* directed: pCPU2 and another are both under way */
static bool halt_spin, spun;                /* directed: one that waits for a lock gives way to pCPU0 */
static u32 lent;                            /* pCPU3 or 2, waiting for a lock the other holds */
void life_yield(void)
{
    if (!running || hush)
        return;
    tick();
    if (until != NULL) {
        if (lent != 0U && me != lent) {     /* one step nearer to letting go of it */
            u32 p = lent;

            lent = 0;
            to(p);
        } else if (me != 0U && (until() || steps >= until_step))
            to(0);
    } else if (rnd(steps < burst ? 2U : den) == 0U) {
        switch_any(false);
    }
}
void life_spin(void)
{
    if (!running)
        return;
    hush = false;
    tick();
    CK(38, until == NULL || crossing, "a pCPU waits for a lock nobody gives back");
    if (halt_spin && me != 0U) {
        spun = true;
        to(0);
        return;
    }
    if (until != NULL) {
        static bool other;                  /* pCPU0 waits for either */

        lent = me;                          /* 0: the other comes back to it anyway */
        other = !other;
        to(me == 2U || (me == 0U && other) ? 3U : 2U);
        return;
    }
    switch_any(true);
}
/* the next timer to go off anywhere, TICK_NEVER for none */
static u64 next_timer(void)
{
    u64 d = TICK_NEVER;

    for (u32 p = NG; p < NR_CPUS; p++) {
        if ((R(p, CNTV_CTL) & 3U) == 1U && hw[p].en27 && !hw[p].act27 && R(p, CNTV_CVAL) < d)
            d = R(p, CNTV_CVAL);
        if ((R(p, CNTP_CTL) & 3U) == 1U && hw[p].en30 && !hw[p].act30 && R(p, CNTP_CVAL) < d)
            d = R(p, CNTP_CVAL);
        if ((R(p, CNTHP_CTL) & 1U) != 0U && R(p, CNTHP_CVAL) < d)
            d = R(p, CNTHP_CVAL);
    }
    return d;
}
/* WFI: till an interrupt. All asleep: time jumps to the next timer, or the
 * operator learns that it is quiet. */
static void sleep_irq(void)
{
    hw[me].asleep = true;
    hw[me].outs++;
    while (!irq(me) && !(me == 0U && quiet)) {
        u32 p;

        tick();
        if (until != NULL) {
            to(0);                          /* directed: the operator's turn */
            continue;
        }
        for (p = 0; p < NR_CPUS && !can(p); p++)
            ;
        if (p < NR_CPUS) {
            switch_any(true);
            continue;
        }
        u64 d = next_timer();

        if (d == TICK_NEVER) {
            quiet = true;
            hw[0].asleep = false;           /* only it waits for this */
            to(0);
        } else if (d > now) {
            now = d;
        }
        for (p = 0; p < NR_CPUS; p++)
            hw[p].storm = 0;
    }
    hw[me].asleep = false;
}

/* ---- registers, the physical GIC --------------------------------------- */
static u32 sr_id(const char *name, u32 *slot)
{
    u32 i = *slot;

    if (i == 0U) {
        for (i = 1; i < R_MAX && sr_name[i] != NULL && strcmp(sr_name[i], name) != 0; i++)
            ;
        CK(63, i < R_MAX, "the register file is full");
        sr_name[i] = name;
        *slot = i;
    }
    return i;
}
u64 life_sr_read(const char *name, u32 *slot)
{
    u32 i = sr_id(name, slot);

    return i == R_CNTPCT ? now : hw[me].sr[i];
}
void life_sr_write(const char *name, u32 *slot, u64 v)
{
    u32 i = sr_id(name, slot);

    if (i != R_VTR)
        hw[me].sr[i] = v;
}
void fp_save(struct fp_state *s) { *s = hw[me].fp; }
void fp_restore(const struct fp_state *s) { hw[me].fp = *s; }
void stage2_activate(struct vcpu *v) { R(me, VTTBR) = v->owner->config->arch.vmid; }
int  stage2_init(struct vm *m)
{
    /* a boot out of the kept image: vm_restart put the RAM back */
    mm[m->id].ram_clean = m->scrub_left != 0U;
    if (m->id != 1U && rnd(30) == 0U && until == NULL)
        return -1;                          /* no memory */
    mapped[m->id] = true;
    return 0;
}
static void nobody_in(const struct vm *m, const char *w)
{
    for (u32 p = NG; p < NR_CPUS; p++)
        CK(30, !(hw[p].in_guest && hw[p].res->owner == m),
           VN " is still in its guest on pCPU%u at its VM's %s", VA(hw[p].res), p, w);
}
void stage2_destroy(struct vm *m)
{
    nobody_in(m, "destroy");
    mapped[m->id] = false;
}
u64 stage2_fwb_attr;

static u32 ack_spi(void)
{
    u32 i = line_spi(me);
    struct pl *q = &pl[i % NPL];
    u32 to_vm = q->vm != 0U ? q->vm : q->next;

    COV(C_LINE);
    q->act = true;
    q->pend = false;
    q->taking++;
    if (to_vm != 0U)
        q->avail[to_vm]++;
    return PLID(i);
}
/* The EL2 timer first if the product put it above the others (0xA0, all one
 * priority): lowest INTID first, but that the GIC may take a passed-through
 * SPI before the timer */
#ifndef GIC_PRIO_HYP_TIMER
#define GIC_PRIO_HYP_TIMER 0xA0U
#endif
static u32 stolen[2];                       /* directed: SPIs and PPI 27s pCPU2 took with VM3's vCPU current */
static u32 flood;                           /* a pCPU kicked again and again, 0: none */
static const struct vcpu *flood_for;        /* only while this one is current there; NULL: whoever is */
static u32 acks;                            /* directed: interrupts pCPU2 took */
static bool flood_msi;                      /* the function sends the next MSI as soon as one is taken */
static void fn_msi(void);
/* Once a VM is off this pCPU all its LPIs together may cost whoever runs here
 * one interrupt, two if one is on its way while the VM leaves. */
static void lpi_foreign(u32 k)
{
    const struct vcpu *c = percpu[me].cur_vcpu;
    u32 run = vm_runs[me][sl[k].vm], n;

    if (c == NULL || c->owner->id == sl[k].vm)
        return;
    lpi_stolen += c == &vm[3].vcpu[0] && me == 2U;
    n = foreign[me][sl[k].vm].run == run ? foreign[me][sl[k].vm].n + 1U : 1U;
    foreign[me][sl[k].vm].run = run;
    foreign[me][sl[k].vm].n = n;
    CK(60, until != NULL || n <= 2U, VN " loses the time of %u LPIs of VM%u in a row, the last one %u", VA(c), n, sl[k].vm,
       ITS_LPI_BASE + k);
}
/* Active and pending is a state of SGIs, PPIs and SPIs that is never signalled
 * (IHI 0069 4, interrupt states), whatever the running priority is: it ends
 * with the deactivation, not with the priority drop. An LPI has no Active
 * state. The kick first is QEMU's choice among equal priorities (the lowest
 * INTID), the worst one for the others. */
static u32 ack(void)
{
    /* what is pending may not have reached the CPU interface yet */
    if (hw[me].kact && until == NULL && rnd(4) == 0U)
        return 1023U;
    if (GIC_PRIO_HYP_TIMER < 0xA0U && line_hyp(me))
        return BOARD_HYP_TIMER_IRQ;
    if (hw[me].kick != 0U && !hw[me].kact) {
        hw[me].kick = me == flood && (flood_for == NULL || percpu[me].cur_vcpu == flood_for);
        hw[me].kact = true;
        return BOARD_KICK_SGI;
    }
    if (line23(me)) {
        hw[me].act23 = true;
        hw[me].pend23 = false;
        return BOARD_PMU_IRQ;
    }
    if (line_maint(me)) {
        COV(C_MAINT);
        if ((R(me, ICH_HCR) & ICH_HCR_EL2_UIE) != 0U)
            COV(C_UIE);
        return BOARD_VGIC_MAINT_IRQ;
    }
    if (line_hyp(me))
        return BOARD_HYP_TIMER_IRQ;
    if (line_spi(me) != NPL && rnd(2) != 0U)
        return ack_spi();
    if (line27(me)) {
        COV(C_TIMER);
        if (percpu[me].cur_vcpu == NULL)
            COV(C_IDLE_PPI);
        hw[me].act27 = true;
        hw[me].pend27 = false;
        return T27;
    }
    if (line30(me)) {
        hw[me].act30 = true;
        hw[me].pend30 = false;
        return T30;
    }
    if (line_spi(me) != NPL)
        return ack_spi();
    if (lready(me) != 0U) {
        u32 k = (u32)__builtin_ctzll(lready(me));

        COV(C_PLPI);
        rdist[me].pend &= ~(1ULL << k);
        lpi_foreign(k);
        sl[k].taking++;
        if (flood_msi)
            fn_msi();
        return ITS_LPI_BASE + k;
    }
    return 1023U;
}
u32 gic_ack_irq(void)
{
    u32 id = hw[me].acked = ack();

    CK(46, hw[me].rpr == 0U, "takes interrupt %u with the last one's priority not dropped", id);
    hw[me].rpr = id != 1023U;
    if (me == 2U && percpu[2].cur_vcpu == &vm[3].vcpu[0] && (id == T27 || (id >= 32U && id < 1020U)))
        stolen[id == T27]++;
    acks += me == 2U;
    hw[me].takes += id != 1023U;
    CK(39, hw[me].takes <= 2U, "interrupt %u is number %u of one exception: how long it lasts is up to who sends them", id,
       hw[me].takes);
    /* a kick is some other pCPU's doing, each one; these come by themselves */
    if (id != BOARD_KICK_SGI && !(id == 1023U && hw[me].kact) && !flood_msi)
        CK(39, ++hw[me].storm < 60U + PTDEV_MSI_MAX, "interrupt %u again and again: %s in between", id,
           percpu[me].idle_window ? "the idle pCPU never gets back to its loop" : "its guest gets no instruction");
    return id;
}
static struct pl *pl_of(u32 i)
{
    CK(63, i - PL0 < NPL, "SPI %u is not modelled", i);
    return &pl[(i - PL0) % NPL];
}
static bool late_tick;                      /* directed: the slice ends right after a kick's acknowledge */
void gic_priority_drop(u32 i)
{
    hw[me].rpr = 0;
    if (late_tick && i == BOARD_KICK_SGI) {
        late_tick = false;
        now += R(me, CNTFRQ) / 50U;
    }
    if (i >= ITS_LPI_BASE)
        sl[i - ITS_LPI_BASE].taking--;
    else if (i >= 32U && i < 1020U)
        pl_of(i)->taking--;
}
void gic_ppi_set_active(u32 c, u32 i, bool on)
{
    if (i == T27)
        hw[c].act27 = on;
    else if (i == T30)
        hw[c].act30 = on;
    else if (i == BOARD_PMU_IRQ)
        hw[c].act23 = on;
}
void gic_deactivate(u32 i)
{
    if (i >= 32U && i < 1020U) {
        pl_of(i)->act = false;
    } else if (i == BOARD_KICK_SGI) {
        CK(60, hw[me].kact, "deactivates a kick that is not Active");
        hw[me].kact = false;
    } else {
        gic_ppi_set_active(me, i, false);
    }
}
void gic_ppi_set_enable(u32 c, u32 i, bool e)
{
    if (i == T27) {
        hw[c].en27 = e;
    } else if (i == BOARD_PMU_IRQ) {
        hw[c].en23 = e;
    } else if (i == T30) {
        life_yield();                       /* e is from before what others do here */
        hw[c].en30 = e;
    }
}
bool gic_ppi_get_active(u32 c, u32 i) { return i == T27 ? hw[c].act27 : i == BOARD_PMU_IRQ && hw[c].act23; }
void gic_ppi_set_pending(u32 c, u32 i, bool on)
{
    if (i == T27)
        hw[c].pend27 = on;
    else if (i == T30)
        hw[c].pend30 = on;
    else if (i == BOARD_PMU_IRQ)
        hw[c].pend23 = on;
}
void gic_kick_pcpu(u32 p)
{
    hush = false;
    life_yield();
    hw[p].kick = 1;
    for (u32 i = VCPUS_PER_VM; i < NV; i++) {
        const struct vcpu *v = &vm[i / VCPUS_PER_VM].vcpu[i % VCPUS_PER_VM];

        mv[i].told = mv[i].told || (bound_to(v) == p && waits(v));
    }
}
void cpu_arch_kick(u32 p) { gic_kick_pcpu(p); }
void gic_spi_clear_active(u32 i) { life_yield(); pl_of(i)->act = false; }
void gic_spi_set_pending(u32 i) { life_yield(); pl_of(i)->pend = true; }
void gic_spi_clear_pending(u32 i) { life_yield(); pl_of(i)->pend = false; }
bool gic_spi_pending(u32 i) { return pl_of(i)->pend || pl_of(i)->line; }
void gic_spi_enable(u32 i) { life_yield(); pl_of(i)->en = true; }
void gic_spi_disable(u32 i) { life_yield(); pl_of(i)->en = false; life_yield(); }
void gic_spi_route(u32 i, u32 p) { life_yield(); pl_of(i)->cpu = p; }
void gic_spi_config(u32 i, bool level, u32 p)
{
    gic_spi_disable(i);
    CK(51, level == LEVEL(i - PL0), "SPI %u gets the wrong trigger", i);
    gic_spi_route(i, p);
    gic_spi_clear_pending(i);
    gic_spi_enable(i);
}

/* The physical ITS and Redistributors, for gic_its.c, whose four accessors
 * these are (Makefile). What an INV changes counts from the SYNC to that
 * Redistributor on, no sooner, and one that has a configuration byte does not
 * see a newer one. An LPI disabled stays pending and is signalled once
 * enabled: so does QEMU, and Linux's masking relies on it. A command is done
 * at each look at GITS_CREADR: others run in between. */
#define ITS_MEM  0x10000000UL               /* BOARD_GIC_ITS_MEM_PA there, too */
#define PR(a)    preg[((a) - BOARD_GIC_DIST_BASE) / 8U]
#define PITS(r)  PR(BOARD_GIC_ITS_BASE + (r))
#define PRD(p, r) PR(BOARD_GIC_RDIST_BASE + (p) * 0x20000UL + (r))
static u64 preg[(BOARD_GIC_RDIST_BASE - BOARD_GIC_DIST_BASE + NR_CPUS * 0x20000UL) / 8U];
static u64 pcoll[NR_CPUS];                  /* valid, and the Redistributor's number */
static const u8 *lpi_prop(u32 p) { return (const u8 *)(uintptr_t)(PRD(p, 0x70U) & 0xFFFFFFFFFF000ULL); }
static u32 rd_of(u64 w2)                    /* an RDbase field */
{
    u32 p = (u32)(w2 >> 16);

    CK(50, p < NR_CPUS, "an ITS command for Redistributor %u", p);
    return p % NR_CPUS;
}
static u32 rd_of_coll(u64 w2)
{
    u32 c = (u32)(w2 & 0xFFFFU);

    CK(50, c < NR_CPUS && pcoll[c] >> 63 != 0U, "an ITS command for collection %u, not mapped", c);
    return rd_of(pcoll[c % NR_CPUS]);
}
static u32 ev_slot(u32 dev, u32 ev)
{
    u32 k;

    for (k = 0; k < PTDEV_MSI_MAX && !(sl[k].used && sl[k].dev == dev && sl[k].ev == ev); k++)
        ;
    return k;
}
/* An event's LPI. A message EL2 took is looked up by its slot after that:
 * freed meanwhile it is dropped or, copied before, still arrives once; given
 * to another vector it is that one's. Vectors past the model's are bare. */
static void ev_map(u32 k, u32 dev, u32 ev, u32 cpu)
{
    CK(50, k < PTDEV_MSI_MAX && !sl[k].used, "MAPTI to LPI %u, another event's", ITS_LPI_BASE + k);
    if (ev < NLPI - NEMU)
        lp[fn.vm][NEMU + ev].avail += sl[k].taking;
    sl[k].used = true;
    sl[k].dev = (u16)dev;
    sl[k].ev = ev;
    sl[k].cpu = cpu;
    sl[k].vm = fn.vm;
}
static void ev_unmap(u32 k)
{
    if (sl[k].ev < NLPI - NEMU) {
        late[sl[k].vm][NEMU + sl[k].ev] += sl[k].taking;
        lp[sl[k].vm][NEMU + sl[k].ev].owed = false;
    }
    rdist[sl[k].cpu].pend &= ~(1ULL << k);
    sl[k].used = false;
}
static void its_cmd(const u64 *w)
{
    u32 op = (u32)(w[0] & 0xFFU), dev = (u32)(w[0] >> 32), ev = (u32)w[1], p, k = ev_slot(dev, ev);

    its_cmds++;
    CK(50, (op != MOVI && op != INV && op != DISCARD) || k < PTDEV_MSI_MAX, "ITS command %x of device %x, event %u, not mapped",
       op, dev, ev);
    switch (op) {
    case MAPD:
        for (k = 0; k < PTDEV_MSI_MAX && w[2] >> 63 == 0U; k++)
            CK(50, !sl[k].used || sl[k].dev != dev, "device %x loses its ITT, event %u still mapped", dev, sl[k].ev);
        break;
    case MAPC:
        CK(50, (w[2] & 0xFFFFU) < NR_CPUS, "collection %lx", w[2] & 0xFFFFU);
        pcoll[(w[2] & 0xFFFFU) % NR_CPUS] = w[2];
        break;
    case MAPTI:
        CK(50, k == PTDEV_MSI_MAX, "MAPTI of device %x, event %u, mapped", dev, ev);
        ev_map((u32)(w[1] >> 32) - ITS_LPI_BASE, dev, ev, rd_of_coll(w[2]));
        break;
    case MOVI:                              /* its pending state goes along */
        p = rd_of_coll(w[2]);
        for (u32 i = 0; i < NR_CPUS; i++)
            CK(50, (rdist[i].left >> k & 1U) == 0U, "MOVI of event %u, no SYNC to pCPU%u since it left there", ev, i);
        rdist[sl[k].cpu].left |= 1ULL << k;
        if ((rdist[sl[k].cpu].pend >> k & 1U) != 0U) {
            rdist[sl[k].cpu].pend &= ~(1ULL << k);
            rdist[p].pend |= 1ULL << k;
        }
        sl[k].cpu = p;
        break;
    case INV:
        rdist[sl[k].cpu].inv |= 1ULL << k;
        break;
    case INVALL:
        rdist[rd_of_coll(w[2])].inv = ~0ULL;
        break;
    case SYNC:
        its_syncs++;
        p = rd_of(w[2]);
        rdist[p].known &= ~rdist[p].inv;
        rdist[p].en &= ~rdist[p].inv;
        rdist[p].inv = rdist[p].left = 0;
        break;
    case DISCARD:
        ev_unmap(k);
        break;
    default:
        FAIL(50, "ITS command %x", op);
    }
}
u64 rd64(unsigned long a);
u64 rd64(unsigned long a)
{
    u64 *rd = &PITS(0x90U);

    if (a >= BOARD_GIC_RDIST_BASE && (a - BOARD_GIC_RDIST_BASE) % 0x20000U == 8U)
        return (a - BOARD_GIC_RDIST_BASE) / 0x20000U << 8 | 1U;     /* its number; LPIs */
    if (a == BOARD_GIC_ITS_BASE + 0x90U) {
        life_yield();
        if (*rd != PITS(0x88U)) {
            its_cmd((const u64 *)(uintptr_t)((PITS(0x80U) & 0xFFFFFFFFFF000ULL) + *rd));
            *rd = (*rd + 32U) % 4096U;
        }
    }
    return PR(a);
}
void wr64(unsigned long a, u64 v);
void wr64(unsigned long a, u64 v)
{
    life_yield();
    its_cwr += a == BOARD_GIC_ITS_BASE + 0x88U;
    PR(a) = v;
}
u32 rd32(unsigned long a);
u32 rd32(unsigned long a)
{
    if (a == BOARD_GIC_ITS_BASE)            /* GITS_CTLR: quiescent once off */
        return (u32)PR(a) | (PR(a) == 0U ? 1U << 31 : 0U);
    return (u32)(PR(a & ~7UL) >> 8U * (a & 4U));
}
void wr32(unsigned long a, u32 v);
void wr32(unsigned long a, u32 v)
{
    PR(a & ~7UL) = (a & 4U) != 0U ? (u32)PR(a & ~7UL) | (u64)v << 32 : (PR(a & ~7UL) & ~0xFFFFFFFFULL) | v;
}
static void its_hw(void)                    /* and the driver's own start, before any child */
{
    void *mem = mmap((void *)ITS_MEM, 0x200000U, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);

    CK(63, mem == (void *)ITS_MEM, "no memory at %lx for the ITS tables", ITS_MEM);
    PR(BOARD_GIC_DIST_BASE) = (u64)(1U << 17 | 15U << 19) << 32;    /* GICD_TYPER: LPIs, 16 bits */
    PITS(8U) = 1U | 15U << 8 | 15U << 13;   /* GITS_TYPER */
    PITS(0x100U) = GITS_BASER_DEVICE << 56 | 7ULL << 48;
    PITS(0x108U) = GITS_BASER_COLL << 56 | 7ULL << 48;
    gic_its_init();
    for (u32 p = 1; p < NR_CPUS; p++)
        gic_its_cpu_init(p);
    CK(63, gic_its_on() && pcoll[NR_CPUS - 1U] >> 63 != 0U, "the ITS driver does not start");
}
/* a message of the function's vector */
static void fn_send(u32 ev)
{
    u32 k = ev_slot(DEV_PT, ev);

    if (k < PTDEV_MSI_MAX)
        rdist[sl[k].cpu].pend |= 1ULL << k;
}
int pt_pci_host_bdf(const struct vm *m, u16 bdf) { return fn.vm == m->id && bdf == DEV_PT ? (int)DEV_PT : -1; }

/* ---- what is not linked: devices, the board ------------------------------ */
void board_irq_owners_init(void) {}
/* Each guest-memory access of the vITS takes a tick and is a chance to
 * switch, but not in the part of the configuration table that names no LPI in
 * use, nor in the 8192 stores of what was read there: an INVALL would be most
 * of a run. */
int  stage2_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    now += hush;
    hush = gpa >= GRAM + G_PROP + 32U && gpa < GRAM + G_PROP + VGIC_LPI_NR - 8U;
    life_yield();
    if (!mapped[m->id] || gpa < GRAM || gpa >= GRAM + GRAM_SZ)
        return -1;
    *pa = (u64)(uintptr_t)gram[m->id] + (gpa - GRAM);
    return 0;
}
void smc_forward(u64 *x, u16 client) { (void)x; (void)client; }
static void fn_quiet(const struct vm *m)    /* its bus master enable goes */
{
    if (fn.vm == m->id)
        fn.armed = false;
}
void iommu_vm_release(struct vm *m) { fn_quiet(m); }
void vuart_reset(struct vm *m) { (void)m; }
void vuart_bus_init(void) {}
void uart_rx_irq_enable(void) {}
void pt_pci_devices_init(void) {}
int  pt_pci_vm_assign(struct vm *m) { (void)m; return 0; }
void pt_pci_vm_release(struct vm *m) { fn_quiet(m); }
void pt_mmio_vm_release(struct vm *m) { (void)m; }
void vm_arch_dev_quiesce(struct vm *m)
{
    nobody_in(m, "reset");
    fn_quiet(m);
    for (u32 i = 0; i < NPL; i++)
        if (pl[i].vm == m->id && rnd(2) != 0U)
            pl[i].line = false;             /* a device reset with it; others keep their line up */
    life_yield();
}
int  printk(const char *f, ...) { (void)f; life_yield(); return 0; }
void *cpu_arch_map_ram(uintptr_t pa, size_t n) { (void)n; return (void *)pa; }
void cpu_arch_unmap_ram(void *a, size_t n) { (void)a; (void)n; }
void cpu_arch_dcache_clean(const void *a, size_t n) { (void)a; (void)n; life_yield(); }
void cpu_arch_halt(void) { FAIL(29, "the hypervisor halts a pCPU"); _exit(1); }
void cpu_arch_system_off(void) { FAIL(29, "powered off, the Service VM on"); _exit(1); }
s64  cpu_arch_power_on(u32 p) { (void)p; return 0; }
void cpu_arch_sched_dump(u32 p) { (void)p; }

/* ---- the hooks around the product's own (ld --wrap) --------------------- */
static void owns(const struct vcpu *v, const char *w)
{
    CK(5, hw[me].res == v && mv[SV(v)].loaded && hw[me].fp.q[3] == mv[SV(v)].tok,
       "%s " VN " the registers of a guest that is gone, not its own", w, VA(v));
    CK(6, bound_to(v) == me, "%s " VN ", bound to pCPU%u by now", w, VA(v), bound_to(v));
    CK(4, !quiesced(v->owner), "%s " VN " after its VM's pause was confirmed", w, VA(v));
}
void __real_vcpu_arch_put(struct vcpu *v);
void __wrap_vcpu_arch_put(struct vcpu *v)
{
    owns(v, "saves into");
    __real_vcpu_arch_put(v);
}
void __real_vcpu_arch_block(struct vcpu *v);
void __wrap_vcpu_arch_block(struct vcpu *v)
{
    COV(C_BLOCK);
    owns(v, "saves into");
    __real_vcpu_arch_block(v);
}
/* m's guest is gone: of its lines only what EL2 is taking right now may
 * still arrive in its next one */
static void lines_end(const struct vm *m)
{
    for (u32 i = 0; i < NPL; i++) {
        pl[i].avail[m->id] = pl[i].taking;
        if (pl[i].vm == m->id)
            pl[i].owed = false;
    }
}
/* a VM's switch-in with LPIs to enable; NULL where nothing has that name */
void __real_ptdev_msi_unhold(struct vm *m) __attribute__((weak));
void __wrap_ptdev_msi_unhold(struct vm *m);
static u32 unholds;
void __wrap_ptdev_msi_unhold(struct vm *m)
{
    unholds++;
    if (__real_ptdev_msi_unhold != NULL)
        __real_ptdev_msi_unhold(m);
}
void __real_ptdev_reset_vm(struct vm *m);
void __wrap_ptdev_reset_vm(struct vm *m)
{
    __real_ptdev_reset_vm(m);
    for (u32 i = 0; i < NPL; i++)           /* the rebind drops what came before it */
        if (pl[i].vm == m->id)
            pl[i].owed = false;
}
void __real_ptdev_release_vm(struct vm *m);
void __wrap_ptdev_release_vm(struct vm *m)
{
    __real_ptdev_release_vm(m);
    lines_end(m);
    for (u32 i = 0; i < NPL; i++)
        if (pl[i].vm == m->id)
            pl[i].vm = 0;
}
/* The live list registers are their pCPU's, which moves into them only what
 * waits for the vCPU bound to it. OFF, it is left alone by vgic_flush. */
void __real_vgic_flush(struct vcpu *v);
void __wrap_vgic_flush(struct vcpu *v)
{
    if (v != NULL && v == percpu[me].cur_vcpu && v->state != VCPU_OFF && v->state != VCPU_ON_PENDING)
        CK(1, bound_to(v) == me, "takes the pending interrupts of " VN ", bound to pCPU%u", VA(v), bound_to(v));
    if (v != NULL && v == percpu[me].cur_vcpu)
        mv[SV(v)].told = false;             /* a kick from here on is a new one */
    __real_vgic_flush(v);
}
void __real_vgic_inject_hw(struct vcpu *v, u32 a, u32 b, u8 c);
void __wrap_vgic_inject_hw(struct vcpu *v, u32 a, u32 b, u8 c)
{
    CK(1, bound_to(v) == me, "lists a timer interrupt for " VN ", bound to pCPU%u", VA(v), bound_to(v));
    __real_vgic_inject_hw(v, a, b, c);
}
static void take(struct vcpu *v)
{
    CK(7, bound_to(v) == me, "loads " VN ", bound to pCPU%u", VA(v), bound_to(v));
    for (u32 p = NG; p < NR_CPUS; p++)
        CK(8, p == me || !(hw[p].in_guest && hw[p].res == v), VN " runs on pCPU%u already", VA(v), p);
    CK(9, v->owner->lc != VM_LC_EMPTY, "loads " VN " of a VM that does not exist", VA(v));
    hw[me].res = v;
}
void __real_vcpu_arch_load(struct vcpu *v);
void __wrap_vcpu_arch_load(struct vcpu *v)
{
    struct mv *k = &mv[SV(v)];
    struct vm *m = v->owner;
    u64 e = v->regs.elr_el2;

    COV(C_LOAD);
    take(v);
    vm_runs[me][m->id]++;
    life_yield();
    if (e >= 0x100000U) {                   /* a CPU_ON's */
        struct oncall *c = &calls[(e - 0x100000U) % NCALL];

        CK(10, c->t == v && c->gen == mm[m->id].gen, VN " starts at an entry point of another CPU_ON", VA(v));
        CK(10, !c->used, VN " starts twice for one CPU_ON", VA(v));
        CK(10, v->regs.x[0] == e + 7U, VN " starts without its CPU_ON's context id", VA(v));
        CK(10, !c->done || c->ret == PSCI_RET_SUCCESS, "a refused CPU_ON started " VN, VA(v));
        c->used = true;
    } else {
        CK(10, v->vcpu_idx == 0U && e == m->config->entry && !k->loaded, VN " starts again by itself", VA(v));
        if (m->id == 1U && mm[1].ram_clean) {
            bool ok = memcmp(ram + IMG_OFF, image, IMG_LEN) == 0;

            for (u32 i = 0; i < sizeof(ram); i++)
                ok = ok && (ram[i] == 0U || (i >= IMG_OFF && i < IMG_OFF + IMG_LEN));
            CK(11, ok, "VM1 reboots into RAM its last boot wrote");
            mm[1].ram_clean = false;
            COV(C_REBOOT);
        }
    }
    /* Whoever starts it, x1-x30 are zero: nothing of the last boot's */
    for (u32 i = 1; i < 31U; i++)
        CK(12, v->regs.x[i] == 0U, VN " starts with x%u of its last life", VA(v), i);
    if (vm_arch_pmu(m))
        hw[me].ovf23 = false;               /* the load resets the PMU: PMOVSCLR_EL0 */
    *k = (struct mv){ .loaded = true, .on = true, .reset = e < 0x100000U, .ev = k->ev, .fly = k->fly };
    __real_vcpu_arch_load(v);
}
void __real_vcpu_arch_resume(struct vcpu *v);
void __wrap_vcpu_arch_resume(struct vcpu *v)
{
    take(v);
    vm_runs[me][v->owner->id]++;
    CK(13, mv[SV(v)].loaded, "resumes " VN ", never loaded in this boot", VA(v));
    life_yield();
    mv[SV(v)].told = false;                 /* it flushes */
    __real_vcpu_arch_resume(v);
}
void __real_vcpu_arch_destroy(struct vcpu *v);
void __wrap_vcpu_arch_destroy(struct vcpu *v)
{
    struct vm *m = v->owner;

    if (v->vcpu_idx == 0U) {
        nobody_in(m, "teardown");
        mm[m->id].gen++;
        mm[m->id].spi_sent = mm[m->id].spi_owed = 0;
        lines_end(m);
        memset(lp[m->id], 0, sizeof(lp[0]));
        memset(&its[m->id], 0, sizeof(its[0]));
    }
    mv[SV(v)] = (struct mv){ .ev = mv[SV(v)].ev + 1U };
    __real_vcpu_arch_destroy(v);
}
void __real_vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags);
void __wrap_vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    u32 id = v->owner->id, bit = 1U << ((virq - 64U) % 8U);

    if (id != 0U && virq >= 64U) {
        COV(C_SPI);
        mm[id].spi_sent |= bit;
        mm[id].spi_owed |= bit;
    }
    __real_vcpu_arch_virq_raise(v, virq, flags);
}
void __real_sched_wake(struct vcpu *v);
void __wrap_sched_wake(struct vcpu *v)      /* vtimer.c's: the EL2 timer's */
{
    if (v->state == VCPU_BLOCKED && hw[me].acked == BOARD_HYP_TIMER_IRQ)
        COV(C_WAKE_TIMER);
    __real_sched_wake(v);
}

/* ---- the guest --------------------------------------------------------- */
static bool may_run(const struct vm *m)
{
    /* start publishes RUNNABLE before STARTED, under its lock */
    return (m->lc == VM_LC_STARTED || (m->lc == VM_LC_CREATED && m->lc_lock.owner != m->lc_lock.next)) &&
           !quiesced(m);
}
/* The list a guest starts on: an INTID once (two are UNPREDICTABLE), and no
 * LPI its guest disabled: with the INV and a SYNC done the Redistributor
 * uses the new configuration (IHI 0069, INV). shortcut: not for one pending
 * again while Active, which vgic_flush leaves, as an SPI. */
static void enter_list(const struct vcpu *v)
{
    const u64 *lr = &hw[me].sr[R_LR0];
    u32 lines = 0;

    for (u32 i = 0; i < 4U; i++) {
        u32 id = (u32)(lr[i] & ICH_LR_VINTID_MASK);

        if ((lr[i] >> 62) == 0U)
            continue;
        lines += i != 0U && (lr[i] & ICH_LR_HW) != 0U;
        for (u32 j = i + 1U; j < 4U; j++)
            CK(55, (lr[j] >> 62) == 0U || (lr[j] & ICH_LR_VINTID_MASK) != id,
               VN " has INTID %u in two list registers", VA(v), id);
        CK(56, id < VGIC_LPI_BASE || (lr[i] >> 62) != 1U || (v->arch.ich_lr[i] >> 62) == 3U || hw[me].kick != 0U ||
               !lp[v->owner->id][(id - VGIC_LPI_BASE) / 3U].off,
           VN " enters its guest with LPI %u listed, disabled and the INV done", VA(v), id);
    }
    if (lines == 3U)
        COV(C_FULL);
}
/* The EL1 registers a guest writes untrapped and a switch must carry over (SP_EL1
 * is in the entry code's frame), listed here by themselves, not from el1_save and
 * el1_restore. Known not to be switched: AMAIR_EL1, AFSR0_EL1, AFSR1_EL1 (ADR-0019), and
 * ICC_SRE_EL1, whose SRE bit cannot be cleared on a GIC with system registers only. */
static const char *const el1_name[] = {
    "SCTLR_EL1", "TTBR0_EL1", "TTBR1_EL1", "TCR_EL1", "MAIR_EL1", "VBAR_EL1", "CPACR_EL1", "TPIDR_EL1",
    "TPIDRRO_EL0", "TPIDR_EL0", "CONTEXTIDR_EL1", "ESR_EL1", "FAR_EL1", "SP_EL0", "ELR_EL1", "SPSR_EL1",
    "PAR_EL1", "CNTKCTL_EL1", "CSSELR_EL1", "S3_4_C12_C1_1",      /* VDISR_EL2: the guest's DISR_EL1 */
};
#define NEL1 (sizeof(el1_name) / sizeof(el1_name[0]))
_Static_assert(NEL1 == sizeof(struct el1_state) / 8U + 1U, "a register the switch has and this list has not");
static u64 *el1_reg(u32 i)
{
    static u32 slot[NEL1];

    return &hw[me].sr[sr_id(el1_name[i], &slot[i])];
}
static u64 el1_val(u64 tok, u32 i) { return tok == 0U ? 0U : tok | (i + 1ULL) << 48; }
static void enter_regs(const struct vcpu *v)
{
    static u32 mdcr;
    const struct mv *k = &mv[SV(v)];

    for (u32 i = 0; i < NEL1; i++)
        CK(15, *el1_reg(i) == el1_val(k->tok, i), VN " enters with %s not its own", VA(v), el1_name[i]);
    CK(15, hw[me].fp.q[3] == k->tok, VN " enters with FP registers not its own", VA(v));
    CK(15, R(me, CNTV_CVAL) == k->vcval && (k->tok != 0U || R(me, CNTV_CTL) == 2U),
       VN " enters with a CNTV not its own", VA(v));
    CK(15, R(me, CNTVOFF) == 0U, VN " enters with a CNTVOFF_EL2 nobody set", VA(v));
    CK(15, R(me, CNTP_CVAL) == k->pcval && R(me, CNTP_CTL) == k->pctl, VN " enters with a CNTP not its own", VA(v));
    CK(15, ((life_sr_read("MDCR_EL2", &mdcr) & MDCR_EL2_TPM) == 0U) == vm_arch_pmu(v->owner),
       VN " enters with the PMU trapped as for another VM", VA(v));
}
static void enter(struct vcpu *v)
{
    struct mv *k = &mv[SV(v)];

    CK(14, hw[me].res == v && percpu[me].cur_vcpu == v, "enters " VN " on another's registers", VA(v));
    enter_regs(v);
    CK(16, v->regs.x[5] == k->gpr, VN " enters with general registers not its own", VA(v));
    CK(16, R(me, VTTBR) == v->owner->config->arch.vmid && R(me, VMPIDR) == v->vcpu_idx,
       VN " enters as another vCPU", VA(v));
    CK(60, !hw[me].kact, VN " enters its guest, its pCPU's kick still Active: no other comes", VA(v));
    CK(17, bound_to(v) == me, VN " runs, bound to pCPU%u", VA(v), bound_to(v));
    CK(18, may_run(v->owner), VN " runs in a VM that is stopped or confirmed paused", VA(v));
    CK(19, v->state != VCPU_OFF || v->leaving != 0U, VN " enters its guest OFF", VA(v));
    if (k->x0_set) {
        CK(20, v->regs.x[0] == k->x0, VN " wakes from CPU_SUSPEND with x0 %lx", VA(v), v->regs.x[0]);
        k->x0_set = false;
    }
    CK(46, hw[me].rpr == 0U, VN " enters, an interrupt's priority not dropped", VA(v));
    CK(48, !k->told || !waits(v) || hw[me].kick != 0U || refill(me),
       VN " enters its guest, the kick for what waits for it spent and nothing listed", VA(v));
    enter_list(v);
    hush = false;
    hw[me].in_guest = true;
    hw[me].outs++;
}
static void mark(struct vcpu *v)            /* its registers change */
{
    hw[me].fp.q[3] = mv[SV(v)].tok = ++uniq;
    for (u32 i = 0; i < NEL1; i++)
        *el1_reg(i) = el1_val(uniq, i);
}
static void leave(struct vcpu *v)
{
    CK(14, percpu[me].cur_vcpu == v && hw[me].res == v, VN " exits into another's frame", VA(v));
    hw[me].in_guest = false;
    v->regs.x[5] = mv[SV(v)].gpr = ++uniq;
    mv[SV(v)].vcval = R(me, CNTV_CVAL);
    mv[SV(v)].pcval = R(me, CNTP_CVAL);
    mv[SV(v)].pctl = R(me, CNTP_CTL);
    mark(v);
}
/* the frames below hv_restore's caller are gone: so is what ASan knows of them */
__attribute__((noinline)) static void unwind(struct hw *h)
{
    char *sp = __builtin_frame_address(0);

    __asan_unpoison_memory_region(sp - 512, (size_t)((char *)h->jb_sp - sp) + 512U);
    __builtin_longjmp(h->jb, 1);
}
void hv_restore(void)
{
    CK(22, hw[me].in_run && !percpu[me].idle_window, "hv_restore with no guest entry to go back to");
    unwind(&hw[me]);
    __builtin_unreachable();
}
static void psci(struct vcpu *v, u64 fn, u64 a, u64 b, u64 c)
{
    v->regs.x[0] = fn;
    v->regs.x[1] = a;
    v->regs.x[2] = b;
    v->regs.x[3] = c;
    psci_handle(&v->regs);
    v->regs.x[1] = v->regs.x[2] = v->regs.x[3] = 0;
}
static void suspend(struct vcpu *v)
{
    COV(C_SUSPEND);
    mv[SV(v)].x0_set = true;
    mv[SV(v)].x0 = PSCI_RET_SUCCESS;
    psci(v, PSCI_CPU_SUSPEND_64, 0, 0, 0);
    FAIL(26, "CPU_SUSPEND returned to its caller");
}
static void wfi(struct vcpu *v)
{
    if ((R(me, HCR) & HCR_EL2_TWI) == 0U) {         /* idles on the hardware */
        bool pending = false;

        for (u32 i = 0; i < 4U; i++)
            pending = pending || ((hw[me].sr[R_LR0 + i] >> 62) & 1U) != 0U;
        if (!pending)
            sleep_irq();
        return;
    }
    COV(C_WFI);
    leave(v);
    handle_wfx(&v->regs, 1U << 25);
    FAIL(26, "a trapped WFI returned to its caller");
}
static void wr(struct vm *m, u64 addr, u32 size, u64 val)
{
    struct mmio_access a = { .addr = addr, .size = (u8)size, .is_write = true, .data = val };

    CK(63, mmio_bus_dispatch(m, &a) == 0, "no device at %lx", addr);
    hush = false;
}
static u64 rd(struct vm *m, u64 addr)
{
    struct mmio_access a = { .addr = addr, .size = 4 };

    CK(63, mmio_bus_dispatch(m, &a) == 0, "no device at %lx", addr);
    return a.data;
}
static void wdt_off(struct vm *m)
{
    wr(m, BOARD_VWDT_BASE + 0xC00U, 4, 0x1ACCE551U);
    wr(m, BOARD_VWDT_BASE + 8U, 4, 0);
}
/* The guest's ITS driver, as Linux's: a command and a SYNC, and CREADR caught
 * up with CWRITER tells that they are done. */
#define VALID (1ULL << 63)
static u64 it_put(const struct vm *m, u64 at, u64 d0, u64 d1, u64 d2)
{
    memcpy(gram[m->id] + G_CMDQ + at, (u64[4]){ d0, d1, d2, 0 }, 32);
    return (at + 32U) % 4096U;
}
static bool itcmd(struct vm *m, u32 op, u32 dev, u64 d1, u64 d2)
{
    u64 at = rd(m, BOARD_GIC_ITS_BASE + 0x88U);
    u32 err = m->arch.its.cmd_err;

    COV(C_CMD);
    at = it_put(m, at, op | (u64)dev << 32, d1, d2);
    wr(m, BOARD_GIC_ITS_BASE + 0x88U, 8, at);
    at = it_put(m, at, SYNC, 0, 0);
    wr(m, BOARD_GIC_ITS_BASE + 0x88U, 8, at);
    CK(57, rd(m, BOARD_GIC_ITS_BASE + 0x90U) == at, "VM%u's command queue is stuck", m->id);
    return m->arch.its.cmd_err == err;
}
static void it_ok(struct vm *m, u32 op, u32 dev, u64 d1, u64 d2)
{
    CK(57, itcmd(m, op, dev, d1, d2), "VM%u's ITS refuses command %x of device %x, %lx %lx", m->id, op, dev, d1, d2);
}
static void set_prop(const struct vm *m, u32 n, bool on, u32 prio)
{
    gram[m->id][G_PROP + LPI(n) - VGIC_LPI_BASE] = (u8)((prio & 0xFCU) | on);
}
static void its_coll(struct vcpu *v)        /* a CPU's collection, once in a boot */
{
    struct vm *m = v->owner;

    it_ok(m, MAPC, 0, 0, VALID | (u64)v->vcpu_idx << 16 | v->vcpu_idx);
    it_ok(m, INVALL, 0, 0, v->vcpu_idx);
    its[m->id].coll[v->vcpu_idx] = true;
}
static void it_map(struct vm *m, u32 n, u32 col)
{
    it_ok(m, MAPTI, LDEV(n), (u64)LPI(n) << 32 | LEV(n), col);
    lp[m->id][n].map = true;
    lp[m->id][n].col = col;
}
static void it_clear(struct vm *m, u32 op, u32 n)   /* CLEAR, DISCARD: its pending state goes */
{
    struct lpim *l = &lp[m->id][n];

    l->clr++;
    l->open++;
    it_ok(m, op, LDEV(n), LEV(n), 0);
    l->open--;
    l->clr++;
    l->owed = false;
}
/* The driver of the passed-through function sets a vector up (a trapped
 * write of the MSI-X table), or takes one away. */
static void fn_guest(struct vcpu *v)
{
    struct vm *m = v->owner;
    u32 i = (u32)rnd(NLPI - NEMU), pd;
    u64 pa;

    if (fn.vm != m->id)
        return;
    fn.busy++;                              /* it goes to another VM with these done */
    if (rnd(6) == 0U)
        ptdev_msi_clear(m, DEV_PT, i);
    else if (ptdev_msi_set(m, DEV_PT, i, DOORBELL, i, &pa, &pd) >= 0)
        fn.armed = true;
    fn.busy--;
}
static void its_boot(struct vcpu *v)
{
    struct vm *m = v->owner;
    const u64 b = BOARD_GIC_ITS_BASE;
    bool first = v->vcpu_idx == 0U && !its[m->id].up;

    if (first) {
        memset(gram[m->id], 0, GRAM_SZ);
        for (u32 n = 0; n < NLPI; n++) {
            set_prop(m, n, true, 0xA0U);
            lp[m->id][n].en = true;
        }
        wr(m, b + 0x100U, 8, VALID | (GRAM + G_DEV));
        wr(m, b + 0x108U, 8, VALID | (GRAM + G_COLL));
        wr(m, b + 0x80U, 8, VALID | (GRAM + G_CMDQ));
        wr(m, b, 4, 1);
        wr(m, BOARD_GIC_RDIST_BASE + VGICR_PROPBASER, 8, (GRAM + G_PROP) | 13U);
    }
    wr(m, BOARD_GIC_RDIST_BASE + v->vcpu_idx * VGICR_STRIDE + VGICR_CTLR, 4, 1);
    if (!first)
        return;
    its_coll(v);
    it_ok(m, MAPD, DEV_EMU, 3, VALID | (GRAM + G_ITT));
    it_ok(m, MAPD, DEV_PT, 3, VALID | (GRAM + G_ITT + 0x100U));
    for (u32 n = 0; n < NLPI; n++)
        it_map(m, n, 0);
    for (u32 n = 0; n < 6U; n++)
        fn_guest(v);
    its[m->id].up = true;
}
/* Many commands in one write: MOVIs of LPI n to col, each inv-th an INVALL. */
static void it_batch(struct vm *m, u32 nr, u32 inv, u32 n, u32 col)
{
    u64 at = rd(m, BOARD_GIC_ITS_BASE + 0x88U);
    u32 err = m->arch.its.cmd_err;

    for (u32 i = 1; i <= nr; i++)
        at = i % inv == 0U ? it_put(m, at, INVALL, 0, 0) : it_put(m, at, MOVI | (u64)LDEV(n) << 32, LEV(n), col);
    if (rnd(2) == 0U) {
        wr(m, BOARD_GIC_ITS_BASE + 0x88U, 8, at);
    } else {                                /* an STP of two words */
        wr(m, BOARD_GIC_ITS_BASE + 0x88U, 4, at);
        wr(m, BOARD_GIC_ITS_BASE + 0x8CU, 4, 0);
    }
    CK(57, rd(m, BOARD_GIC_ITS_BASE + 0x90U) == at, "VM%u's command queue is stuck", m->id);
    CK(57, m->arch.its.cmd_err == err, "VM%u's ITS refuses one of many commands", m->id);
}
static void its_op(struct vcpu *v)
{
    struct vm *m = v->owner;
    u32 n = (u32)rnd(NLPI), c = (u32)rnd(m->config->nr_vcpus), op = settle ? 9U : (u32)rnd(13);
    struct lpim *l = &lp[m->id][n];

    if (!its[m->id].up || its[m->id].busy)
        return;
    its[m->id].busy = true;
    if (!its[m->id].coll[v->vcpu_idx])
        its_coll(v);
    if (!its[m->id].coll[c])
        c = v->vcpu_idx;
    if (!l->map && op < 9U) {
        it_map(m, n, c);
    } else if (op < 4U) {
        l->open++;                          /* either vCPU till it is done */
        it_ok(m, MOVI, LDEV(n), LEV(n), c);
        l->col = c;
        l->open--;
    } else if (op == 4U) {
        l->map = false;
        it_clear(m, DISCARD, n);
    } else if (op == 5U) {
        it_clear(m, CLEAR, n);
    } else if (op == 6U) {
        u32 t = l->takes;                   /* clr stands still: the lock is ours */

        l->avail++;
        it_ok(m, INT, LDEV(n), LEV(n), 0);
        l->owed = l->owed || t == l->takes;
    } else if (op < 9U) {
        bool on = rnd(3) != 0U;

        l->en = l->off = false;
        set_prop(m, n, on, (u32)rnd(4) << 6);
        it_ok(m, INV, LDEV(n), LEV(n), 0);
        l->en = on;
        l->off = !on;
    } else if (op == 9U) {
        for (u32 i = 0; i < NLPI; i++) {
            lp[m->id][i].off = false;
            set_prop(m, i, true, 0xA0U);
        }
        it_ok(m, INVALL, 0, 0, v->vcpu_idx);
        for (u32 i = 0; i < NLPI; i++)
            lp[m->id][i].en = true;
    } else if (op == 10U) {
        (void)itcmd(m, MOVALL, 0, 0, (u64)c << 16);     /* skipped and counted: moves nothing */
    } else if (op == 11U) {
        if (l->map) {
            l->open++;                      /* as a MOVI's */
            it_batch(m, 2U + (u32)rnd(40), 2U + (u32)rnd(8), n, c);
            l->col = c;
            l->open--;
        }
    } else {                                /* the function's ITT, unused, to another place */
        bool any = false;

        for (u32 i = NEMU; i < NLPI; i++)
            any = any || lp[m->id][i].map;
        if (!any) {
            it_ok(m, MAPD, DEV_PT, 3, 0);
            it_ok(m, MAPD, DEV_PT, 3, VALID | (GRAM + G_ITT + 0x100U * (1U + rnd(4))));
        }
    }
    its[m->id].busy = false;
}
/* what a kernel does first: its interrupt controller, on each CPU */
static void boot(struct vcpu *v)
{
    struct vm *m = v->owner;
    u64 rd_sgi = BOARD_GIC_RDIST_BASE + v->vcpu_idx * VGICR_STRIDE + VGICR_SGI_OFFSET;
    u32 w = SPI(m) / 32U, bits = 0xFFU << (SPI(m) % 32U);

    leave(v);
    if (mv[SV(v)].reset)
        CK(45, (rd(m, BOARD_GIC_DIST_BASE + VGICD_CTLR) & 3U) == 0U &&
               rd(m, BOARD_GIC_DIST_BASE + VGICD_ISENABLER_BASE + 4U * w) == 0U &&
               (rd(m, rd_sgi + VGICR_ISENABLER0) >> 16) == 0U,
           VN " boots with its GIC as the last boot left it", VA(v));
    if (v->vcpu_idx == 0U) {
        wr(m, BOARD_GIC_DIST_BASE + VGICD_CTLR, 4, 2);
        wr(m, BOARD_GIC_DIST_BASE + VGICD_IGROUPR_BASE + 4U * w, 4, ~0U);
        for (u32 i = 0; i < 8U; i++)
            wr(m, BOARD_GIC_DIST_BASE + VGICD_IROUTER_BASE + 8U * (SPI(m) + i - 32U), 8,
               i % m->config->nr_vcpus);
        wr(m, BOARD_GIC_DIST_BASE + VGICD_ISENABLER_BASE + 4U * w, 4, bits);
        wr(m, BOARD_GIC_DIST_BASE + VGICD_IGROUPR_BASE + 4U, 4, ~0U);
        for (u32 i = 0; i < NPL; i++)
            wr(m, BOARD_GIC_DIST_BASE + VGICD_IROUTER_BASE + 8U * (PLID(i) - 32U), 8, i % m->config->nr_vcpus);
        wr(m, BOARD_GIC_DIST_BASE + VGICD_ISENABLER_BASE + 4U, 4, PLBITS);
    }
    if (vits_present(m))
        its_boot(v);
    wr(m, rd_sgi + VGICR_IGROUPR0, 4, ~0U);
    wr(m, rd_sgi + VGICR_ISENABLER0, 4,
       0xFFFFU | 1U << T27 | (m->config->pmu ? 1U << BOARD_PMU_IRQ : 0U));
    R(me, ICH_VMCR) = (0xFFULL << 24) | ICH_VMCR_VENG1;
    mv[SV(v)].gic_up = true;
    enter(v);
}
static void wr_rd(struct vcpu *v, u64 off, u32 val)    /* its own redistributor's */
{
    wr(v->owner, BOARD_GIC_RDIST_BASE + v->vcpu_idx * VGICR_STRIDE + VGICR_SGI_OFFSET + off, 4, val);
}
static void take_line(struct vcpu *v, u32 id)
{
    struct pl *q = &pl[id - PL0];
    u32 *n = &q->avail[v->owner->id];

    COV(C_LINE_TAKEN);
    CK(52, *n != 0U, VN " takes SPI %u, passed through to VM%u, more often than EL2 took it for its VM", VA(v), id,
       q->vm);
    --*n;
    if (q->vm != v->owner->id)
        return;
    q->line = false;                        /* its handler quiets the device */
    q->owed = q->pend;
}
static void take_lpi(struct vcpu *v, u32 id)
{
    u32 n = (id - VGIC_LPI_BASE) / 3U, m = v->owner->id;
    struct lpim *l = &lp[m][n];

    COV(C_LPI);
    CK(53, n < NLPI && id == LPI(n), VN " takes LPI %u, nobody's", VA(v), id);
    if (l->avail == 0U && late[m][n] != 0U) {
        late[m][n]--;
        l->avail++;
    }
    CK(53, l->avail != 0U, VN " takes LPI %u more often than sent in this boot", VA(v), id);
    l->avail--;
    l->takes++;
    l->owed = false;
    gotl[SV(v)] |= 1U << n;
}
/* the deactivate of a hardware-linked copy. Another VM's: bound to it, which
 * the owner table does not tell (an assign that is refused claims it a while) */
static void end_hw(const struct vm *m, const struct vcpu *v, u32 phys)
{
    hush = true;                            /* one instruction */
    for (u32 o = 1; phys >= 32U && o < NR_VMS; o++)
        CK(54, o == m->id || vgicd_spi_phys(&vm[o], phys) != phys, VN " ends SPI %u, VM%u's by now", VA(v), phys, o);
    hush = false;
    gic_deactivate(phys);
}
/* the virtual CPU interface: acknowledge, or end what is being serviced */
static bool guest_irq(struct vcpu *v)
{
    struct mv *k = &mv[SV(v)];
    struct vm *m = v->owner;
    u64 *lr = &hw[me].sr[R_LR0];
    int best = -1;

    if (k->act != 0U) {                     /* EOI and deactivate */
        u32 id = k->act - 1U;

        for (u32 i = 0; i < 4U; i++)
            if ((lr[i] & ICH_LR_STATE_ACTIVE) != 0U && (lr[i] & ICH_LR_VINTID_MASK) == id) {
                lr[i] &= ~ICH_LR_STATE_ACTIVE;
                if ((lr[i] & ICH_LR_HW) != 0U)
                    end_hw(m, v, (u32)(lr[i] >> ICH_LR_PINTID_SHIFT) & 0x1FFFU);
                k->act = 0;
                if (until == NULL && !settle && id == T27 && v->arch.timer_ppi_pend && rnd(2) != 0U) {
                    COV(C_HAND);            /* the PPI, free now, has not reached EL2 */
                    R(me, CNTV_CTL) = 2;
                    if (rnd(2) != 0U) {
                        leave(v);
                        suspend(v);
                    }
                    wfi(v);
                }
                return true;
            }
        if (id == T27 && (lr[0] & (ICH_LR_STATE_PENDING | ICH_LR_HW)) == (ICH_LR_STATE_PENDING | ICH_LR_HW)) {
            k->act = 0;                     /* pended by hand; the timer's came over it */
            return true;
        }
        FAIL(43, VN " ends interrupt %u, which its list registers lost", VA(v), id);
    }
    if ((R(me, ICH_VMCR) & ICH_VMCR_VENG1) == 0U || (R(me, ICH_HCR) & ICH_HCR_EL2_EN) == 0U)
        return false;
    for (u32 i = 0; i < 4U; i++)
        if ((lr[i] >> 62) == 1U && (lr[i] & ICH_LR_GROUP1) != 0U &&
            (best < 0 || ((lr[i] >> ICH_LR_PRIO_SHIFT) & 0xFFU) < ((lr[best] >> ICH_LR_PRIO_SHIFT) & 0xFFU)))
            best = (int)i;
    if (best < 0)
        return false;
    u32 id = (u32)(lr[best] & ICH_LR_VINTID_MASK);

    lr[best] ^= ICH_LR_STATE_PENDING | ICH_LR_STATE_ACTIVE;
    k->act = (u16)(id + 1U);
    u32 seen = 0;

    while (seen < firsts && first[seen] != id)
        seen++;
    if (seen == firsts && firsts < sizeof(first) / sizeof(first[0]))
        first[firsts++] = (u16)id;
    if (id < 16U) {
        k->owed &= ~(1U << id);
    } else if (id == BOARD_PMU_IRQ && m->config->pmu) {
        hw[me].ovf23 = false;               /* its handler clears the overflow */
        got23[SV(v)]++;
    } else if (id == T30) {
        CK(44, m->config->rt, VN ", not real-time, takes a CNTP interrupt", VA(v));
        got30[SV(v)]++;
        COV(C_CNTP);
        if (high30 != 0U || (until == NULL && !settle && rnd(8) == 0U))
            high30 -= high30 != 0U;
        else
            R(me, CNTP_CTL) = end30;
    } else if (id == T27) {
        CK(44, k->armed, VN " takes a timer interrupt, its timer never armed in this boot", VA(v));
        got27[SV(v)]++;
        if (rnd(16) != 0U)                  /* or it stays high: again at once */
            R(me, CNTV_CTL) = 2;
    } else if (id >= VGIC_LPI_BASE) {
        take_lpi(v, id);
    } else if (id >= PL0 && id < PL0 + NPL) {
        take_line(v, id);
    } else {
        CK(44, id >= SPI(m) && id < SPI(m) + 8U, VN " takes SPI %u, another VM's", VA(v), id);
        CK(44, (mm[m->id].spi_sent & (1U << (id % 8U))) != 0U, VN " takes SPI %u, sent to its last boot", VA(v), id);
        mm[m->id].spi_owed &= ~(1U << (id % 8U));
        got[SV(v)] |= 1U << (id % 8U);
    }
    return true;
}
static u32 cpu_on_whom(const struct vm *m)
{
    if (steps >= burst && rnd(2) == 0U) {
        burst = steps + 1500U;
        burst_vm = m->id;
        burst_t = (u32)rnd(m->config->nr_vcpus);
    }
    return steps < burst && burst_vm == m->id ? burst_t : (u32)rnd(m->config->nr_vcpus + 1U);
}
static void cpu_on(struct vcpu *v, u32 idx)
{
    struct vm *m = v->owner;

    if (idx >= m->config->nr_vcpus) {
        psci(v, PSCI_CPU_ON_64, idx, 0, 0);
        CK(23, v->regs.x[0] == PSCI_RET_INVALID_PARAMETERS, "CPU_ON of a CPU that does not exist: %lx", v->regs.x[0]);
        return;
    }
    u32 n = ncall++, g = mm[m->id].gen;
    struct oncall *c = &calls[n % NCALL];
    struct vcpu *t = &m->vcpu[idx];
    struct mv *k = &mv[SV(t)];
    u64 e = 0x100000U + n;

    *c = (struct oncall){ .t = t, .gen = g };
    u32 ev = ++k->ev, fly = k->fly++;
    enum vcpu_state was = t->state;
    bool stopping = m->stopping != 0U, on = k->on;

    psci(v, PSCI_CPU_ON_64, idx, e, e + 7U);
    u64 r = v->regs.x[0];

    c->ret = r;
    c->done = true;
    COV(r == PSCI_RET_SUCCESS ? C_CPU_ON : r == PSCI_RET_ON_PENDING ? C_ON_PENDING :
        r == PSCI_RET_ALREADY_ON ? C_ALREADY : C_REFUSED);
    CK(24, !c->used || r == PSCI_RET_SUCCESS, "CPU_ON started " VN " and answered %lx", VA(t), r);
    if (mm[m->id].gen != g)
        return;
    k->fly--;
    if (fly == 0U && k->ev == ev && !stopping && m->stopping == 0U) {   /* nothing else touched t */
        if (was == VCPU_OFF)
            CK(25, r == PSCI_RET_SUCCESS, "CPU_ON of " VN ", OFF: %lx", VA(t), r);
        else if (was == VCPU_ON_PENDING)    /* it may have started meanwhile */
            CK(25, r == PSCI_RET_ON_PENDING || r == PSCI_RET_ALREADY_ON, "CPU_ON of " VN ", ON_PENDING: %lx", VA(t), r);
        else if (on)
            CK(25, r == PSCI_RET_ALREADY_ON, "CPU_ON of " VN ", on: %lx", VA(t), r);
    }
    k->ev++;
}
static void arm_timer(struct vcpu *v, u64 cval)
{
    R(me, CNTV_CVAL) = cval;
    R(me, CNTV_CTL) = 1;
    mv[SV(v)].armed = true;
}
static bool ended;                          /* directed: a TD_PEND_EOI is done */
static void directed_guest(struct vcpu *v)
{
    enum todo t = todo[SV(v)];

    if ((t == TD_PEND_EOI || t == TD_PEND_EOI23) && mv[SV(v)].act == (t == TD_PEND_EOI ? T27 : BOARD_PMU_IRQ) + 1U) {
        leave(v);
        wr_rd(v, VGICR_ISPENDR0, 1U << (mv[SV(v)].act - 1U));
        enter(v);
        R(me, CNTV_CTL) = 2;                /* no level is left: what comes is the pend */
        got27[SV(v)] = got23[SV(v)] = 0;
        todo[SV(v)] = TD_RUN;
        (void)guest_irq(v);
        ended = true;
        return;
    }
    if (t >= TD_SGI && t <= TD_ISENABLER) {
        const u64 d = BOARD_GIC_DIST_BASE + 4U * (SPI(v->owner) / 32U);

        leave(v);
        if (t == TD_SGI)
            vgic_sgi_trap((1ULL << 24) | 1U, true);
        else
            wr(v->owner, d + (t == TD_ISPENDR ? VGICD_ISPENDR_BASE : VGICD_ISENABLER_BASE), 4,
               1U << (SPI(v->owner) % 32U));
        enter(v);
        todo[SV(v)] = TD_HOLD;
        return;
    }
    if (t == TD_OFF_NOW) {
        mv[SV(v)].act = 0;
        leave(v);
        psci(v, PSCI_CPU_OFF, 0, 0, 0);
    }
    if (t >= TD_PEND_WFI && t < TD_PEND_EOI && mv[SV(v)].act == T27 + 1U) {
        leave(v);
        wr_rd(v, VGICR_ISPENDR0, 1U << T27);
        if (t == TD_PEND_MASKED)
            wr_rd(v, VGICR_ICENABLER0, 1U << T27);
        enter(v);
        R(me, CNTV_CTL) = 2;
        PRE(v->arch.timer_ppi_pend && (R(me, HCR) & HCR_EL2_TWI) != 0U && !sched_queue_empty(me));
        todo[SV(v)] = TD_RUN;
        got27[SV(v)] = 0;
        if (t != TD_PEND_ACTIVE) {
            (void)guest_irq(v);             /* EOI: the PPI is on its way to EL2, if enabled */
            PRE(mv[SV(v)].act == 0U && line27(me) == (t != TD_PEND_MASKED));
        }
        if (t != TD_PEND_SUSPEND)
            wfi(v);
        leave(v);
        suspend(v);
    }
    if (t == TD_WR || t == TD_MASKED) {     /* whatever it is servicing */
        leave(v);
        if (t == TD_WR)
            wr(v->owner, wr_at, 4, wr_val);
        else
            wr_rd(v, VGICR_ICENABLER0, 1U << T27);
        enter(v);
        if (t == TD_MASKED)
            arm_timer(v, now);
        todo[SV(v)] = TD_HOLD;
        return;
    }
    if (t == TD_FN) {
        u64 pa;
        u32 pd;

        leave(v);
        ptdev_msi_clear(v->owner, DEV_PT, 0);
        PRE(ptdev_msi_set(v->owner, DEV_PT, 0, DOORBELL, 0, &pa, &pd) == 1);
        enter(v);
        todo[SV(v)] = TD_HOLD;
        return;
    }
    if (t == TD_CNTP) {
        if ((SYSREG_READ(CNTP_CTL_EL0) & 1U) == 0U) {
            SYSREG_WRITE(CNTP_CVAL_EL0, now + R(me, CNTFRQ) / 10U);
            SYSREG_WRITE(CNTP_CTL_EL0, 1);
        }
        if (now >= SYSREG_READ(CNTP_CVAL_EL0)) {
            todo[SV(v)] = TD_HOLD;
            return;
        }
        wfi(v);
        return;
    }
    if (t != TD_HOLD && guest_irq(v))
        return;
    if (t >= TD_PEND_WFI) {                 /* till its timer interrupt */
        mark(v);
        return;
    }
    if (t != TD_HOLD && t != TD_IDLE)
        todo[SV(v)] = TD_RUN;
    switch (t) {
    case TD_IDLE:                           /* one WFI after another */
    case TD_WFI: wfi(v); break;
    case TD_SUSPEND: leave(v); suspend(v); break;
    case TD_CPU_ON: leave(v); cpu_on(v, cpu_on_0 ? 0U : 1U); enter(v); break;
    case TD_OFF: leave(v); psci(v, PSCI_CPU_OFF, 0, 0, 0); break;
    case TD_TIMER: arm_timer(v, now + 1000000U); break;
    default: mark(v); break;
    }
}
/* its guest at the distributor's registers of a passed-through line or one of
 * its own, its ITS or its function */
static void line_guest(struct vcpu *v)
{
    struct vm *m = v->owner;
    const u64 d = BOARD_GIC_DIST_BASE;
    u32 l = PLID((u32)rnd(NPL)), id = rnd(2) != 0U ? l : SPI(m) + (u32)rnd(NSPI), r = (u32)rnd(10);

    if (r == 0U) {
        wr(m, d + VGICD_ICENABLER_BASE + 4U, 4, 1U << (l - 32U));
    } else if (r < 3U) {
        wr(m, d + VGICD_ISENABLER_BASE + 4U, 4, PLBITS);
    } else if (r < 5U) {                    /* also to any PE, or to one it does not have */
        COV(C_REROUTE);
        wr(m, d + VGICD_IROUTER_BASE + 8U * (id - 32U), 8,
           rnd(8) == 0U ? 1ULL << 31 : rnd(8) == 0U ? 7U : rnd(m->config->nr_vcpus));
    } else if (r == 5U) {                   /* the binding's trigger stands */
        wr(m, d + VGICD_ICFGR_BASE + 4U * (l / 16U), 4, rnd(1ULL << 32));
    } else if (r == 6U) {
        wr(m, d + VGICD_IPRIORITYR_BASE + id, 1, rnd(4) << 6);
    } else if (vits_present(m)) {
        if (r == 7U)
            fn_guest(v);
        else
            its_op(v);
    }
}
static void random_guest(struct vcpu *v)
{
    struct vm *m = v->owner;
    struct mv *k = &mv[SV(v)];
    bool bu = !settle && steps < burst && burst_vm == m->id;

    if (!settle && k->act == T27 + 1U && rnd(4) == 0U) {
        leave(v);
        wr_rd(v, VGICR_ISPENDR0, 1U << T27);
        enter(v);
    }
    if ((settle || rnd(4) != 0U) && guest_irq(v))
        return;
    if (m->id == 1U)
        ram[rnd(sizeof(ram))] = (u8)steps;
    if (settle) {
        R(me, CNTV_CTL) = 2;
        R(me, CNTP_CTL) = 0;
        leave(v);
        wdt_off(m);
        wr(m, BOARD_GIC_DIST_BASE + VGICD_ISENABLER_BASE + 4U * (SPI(m) / 32U), 4, 0xFFU << (SPI(m) % 32U));
        wr(m, BOARD_GIC_DIST_BASE + VGICD_ISENABLER_BASE + 4U, 4, PLBITS);
        wr_rd(v, VGICR_ISENABLER0, 0xFFFFU | (m->config->rt ? 1U << T30 : 0U));
        if (k->gic_up && vits_present(m))
            its_op(v);
        suspend(v);
    }
    if (k->gic_up && !bu && rnd(gic_w) == 0U) {
        leave(v);
        line_guest(v);
        enter(v);
        return;
    }
    if (k->gic_up && rnd(12) == 0U) {       /* its interrupts: off, on, pended by hand */
        const u64 d = BOARD_GIC_DIST_BASE + 4U * (SPI(m) / 32U);

        leave(v);
        switch (rnd(6)) {
        case 0: wr(m, d + VGICD_ICENABLER_BASE, 4, 1U << (SPI(m) % 32U + (u32)rnd(8))); break;
        case 1: wr(m, d + VGICD_ISENABLER_BASE, 4, 0xFFU << (SPI(m) % 32U)); break;
        case 2: wr_rd(v, VGICR_ICENABLER0, 1U << rnd(2)); break;
        case 3: wr_rd(v, VGICR_ISENABLER0, 0xFFFFU); break;
        default: k->armed = true; wr_rd(v, VGICR_ISPENDR0, 1U << T27); break;
        }
        enter(v);
        return;
    }
    if (m->config->rt && k->gic_up && !bu && rnd(16) == 0U) {   /* its CNTP, and PPI 30 in either frame */
        if (rnd(3) != 0U) {
            R(me, CNTP_CVAL) = now + rnd(400);
            R(me, CNTP_CTL) = rnd(8) != 0U ? 1U : rnd(4);
        } else {
            leave(v);
            wr(m, BOARD_GIC_RDIST_BASE + rnd(m->config->nr_vcpus) * VGICR_STRIDE + VGICR_SGI_OFFSET +
                  (rnd(4) != 0U ? VGICR_ISENABLER0 : VGICR_ICENABLER0), 4, 1U << T30);
            enter(v);
        }
        return;
    }
    if (k->busy != 0U && !bu) {
        k->busy--;
        mark(v);
        return;
    }
    /* a CPU_ON while a sibling stops the VM is one to refuse */
    u32 r = m->stopping != 0U ? 40U : bu ? (rnd(24) != 0U ? 40U : 100U) : (u32)rnd(100);

    if (r < 40U) {
        if (r < hot)
            k->busy = (u32)rnd(8000);
        mark(v);
    } else if (r < 50U) {
        leave(v);
        cpu_on(v, cpu_on_whom(m));
        enter(v);
    } else if (r < 53U && (r == 50U || vm_online_vcpus(m) > 1U)) {
        COV(C_CPU_OFF);
        leave(v);
        k->ev++;
        k->on = false;
        psci(v, PSCI_CPU_OFF, 0, 0, 0);
        FAIL(26, "CPU_OFF returned to its caller");
    } else if (r < 58U) {
        if (rnd(4) != 0U)
            arm_timer(v, now + rnd(400));
        leave(v);
        suspend(v);
    } else if (r < 72U) {
        if (rnd(4) != 0U)
            arm_timer(v, rnd(8) == 0U ? 0U : now + rnd(400));
        wfi(v);
    } else if (r == 100U || (r == 72U && rnd(2) == 0U)) {
        COV(C_STOP);
        leave(v);
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            mv[m->id * (u32)VCPUS_PER_VM + i].ev++;
        psci(v, rnd(4) != 0U ? PSCI_SYSTEM_RESET : PSCI_SYSTEM_OFF, 0, 0, 0);
        FAIL(26, "SYSTEM_RESET or SYSTEM_OFF returned to its caller");
    } else if (r < 82U) {
        struct vcpu *t = &m->vcpu[rnd(m->config->nr_vcpus)];
        u32 id = (u32)rnd(2);

        COV(C_SGI);
        leave(v);
        if (t->state != VCPU_OFF && t->state != VCPU_ON_PENDING && mv[SV(t)].gic_up)
            mv[SV(t)].owed |= 1U << id;
        vgic_sgi_trap(((u64)id << 24) | 1U << t->vcpu_idx, true);
        enter(v);
    } else if (r < 90U) {
        arm_timer(v, now + rnd(1500));
    } else if (r < 92U) {                   /* an exit that unwinds, nothing changed */
        leave(v);
        hv_restore();
    } else if (r < 94U && wdt_mode != 0U) {
        COV(C_WDT);
        leave(v);
        wr(m, BOARD_VWDT_BASE + 0xC00U, 4, 0x1ACCE551U);
        wr(m, BOARD_VWDT_BASE, 4, (wdt_mode == 1U || rnd(2) != 0U ? 24000U : 1U) * (rnd(40) + (wdt_mode == 1U)));
        wr(m, BOARD_VWDT_BASE + 8U, 4, rnd(4));
        wr(m, BOARD_VWDT_BASE + 0xCU, 4, 1);
        if (settle)                         /* began meanwhile: paused, it would never stop it */
            wdt_off(m);
        enter(v);
    } else if (r < 96U) {                   /* an access its device model answers */
        COV(C_IO);
        leave(v);
        k->io = true;
        (void)vcpu_state_step(&v->state, VCPU_EV_BLOCK_IO);
        hv_restore();
    } else {
        u32 i = (u32)rnd(m->config->nr_vcpus);

        leave(v);
        psci(v, PSCI_AFFINITY_INFO_64, i, 0, 0);
        CK(27, i != v->vcpu_idx || v->regs.x[0] == PSCI_AFF_LEVEL_ON || v->state == VCPU_OFF,
           "AFFINITY_INFO of the caller, running: %lx", v->regs.x[0]);
        enter(v);
    }
}
static void guest(struct vcpu *v)
{
    for (;;) {
        life_yield();
        if (until == NULL && !settle && mv[SV(v)].act != 0U && irq(me) && rnd(4) == 0U)
            (void)guest_irq(v);             /* the interrupt is still on its way to this pCPU */
        if (irq(me)) {
            leave(v);
            hw[me].takes = 0;
            el2_irq_handler();
            enter(v);
            continue;
        }
        CK(18, may_run(v->owner), VN " runs in a VM that is stopped or confirmed paused", VA(v));
        CK(19, v->state != VCPU_OFF || v->leaving != 0U, VN " runs OFF", VA(v));
        hw[me].storm = 0;
        hw[me].off_ops = v->state == VCPU_OFF ? hw[me].off_ops + 1U : 0U;
        CK(40, hw[me].off_ops < 500U, VN ", OFF, keeps running", VA(v));
        if (!mv[SV(v)].booted) {
            mv[SV(v)].booted = true;
            boot(v);
        } else if (until != NULL) {
            directed_guest(v);
        } else {
            random_guest(v);
        }
    }
}
void vcpu_arch_run_asm(struct vcpu *v)
{
    struct hw *h = &hw[me];

    h->sr[R_HCR] = v->arch.hcr_el2;         /* vmexit_asm.S writes it */
    h->jb_sp = __builtin_frame_address(0);
    if (__builtin_setjmp(h->jb) == 0) {
        h->in_run = true;
        enter(v);
        guest(v);
    }
    hw[me].in_run = false;
    CK(28, !hw[me].in_guest, "back in the loop, the guest not left");
}
void cpu_arch_idle(void)
{
    CK(60, !hw[me].kact, "pCPU%u idles, its kick still Active: no other comes", me);
    if (!irq(me))
        hw[me].storm = 0;
    sleep_irq();
}
void cpu_arch_irq_enable(void)
{
    hush = false;
    if (irq(me)) {                          /* one: el2_irq_entry returns with the mask back */
        life_yield();
        hw[me].takes = 0;
        el2_irq_handler();
    }
}
void cpu_arch_irq_disable(void) {}

/* ---- the Service VM ---------------------------------------------------- */
static void do_pause(struct vm *m)
{
    vm_lc_lock(m);
    if (m->lc == VM_LC_STARTED)
        (void)sched_vm_pause(m);
    vm_lc_unlock(m);
}
static void do_resume(struct vm *m)
{
    vm_lc_lock(m);
    if (m->lc == VM_LC_STARTED)
        (void)sched_vm_resume(m);
    vm_lc_unlock(m);
}
static bool wait_quiesced(struct vm *m)
{
    for (u32 i = 0; i < 3000U; i++) {
        bool p, q;

        vm_pause_query(m, &p, &q);
        if (q || !p)
            return q;
        life_spin();
    }
    return false;
}
static void move(struct vm *m)
{
    u8 a[VCPUS_PER_VM];

    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        a[i] = (u8)(pair ? 4U : NG + rnd(NR_CPUS - NG));
    bool two = pair && m->id == 2U, rt = two || rnd(3) == 0U;

    if (two) {
        a[0] = (u8)(2U + rnd(2));
        a[1] = (u8)(5U - a[0]);
    }
    (void)vm_set_affinity(m, a, two ? 2U : rt ? 1U : 1U + (u32)rnd(VCPUS_PER_VM), rt, rt && rnd(3) != 0U, false);
}
static void pulse(struct vm *m, u32 virq)   /* HC_VM_IRQLINE */
{
    spin_lock(&m->irq_lock);
    if (!m->irq_shut && vm_any_vcpu_on(m))
        (void)virq_pulse(m, virq, VIRQ_SRC_DM);
    spin_unlock(&m->irq_lock);
}
static int inject_msi(struct vm *m, u32 n)  /* HC_VM_INJECT_MSI */
{
    int rc = -1;

    spin_lock(&m->irq_lock);
    if (!m->irq_shut && vm_any_vcpu_on(m))
        rc = vm_arch_inject_msi(m, DOORBELL, LEV(n), LDEV(n));
    spin_unlock(&m->irq_lock);
    return rc;
}
static void msi_send(struct vm *m, u32 n)
{
    struct lpim *l = &lp[m->id][n];
    u32 t = l->takes, c = l->clr, g = mm[m->id].gen;

    l->avail++;
    int rc = inject_msi(m, n);

    COV(rc == 0 ? C_MSI : C_MSI_NO);
    if (mm[m->id].gen != g)
        return;
    if (rc != 0)
        l->avail--;
    else if (l->takes == t && l->clr == c && l->open == 0U)
        l->owed = true;
}
/* The vCPUs of m with `id` pending in their list, live or saved: a release
 * takes it out of the pending sets only, and each may date from another one. */
static u32 listed(const struct vm *m, u32 id)
{
    u32 n = 0;

    for (u32 j = 0; j < m->config->nr_vcpus; j++) {
        const struct vcpu *v = &m->vcpu[j];
        const struct hw *h = &hw[bound_to(v)];
        bool in = false;

        for (u32 i = 1; i < 4U; i++)
            in = in || (v->arch.ich_lr[i] >> 62 & 1U && (v->arch.ich_lr[i] & ICH_LR_VINTID_MASK) == id) ||
                 (h->res == v && h->sr[R_LR0 + i] >> 62 & 1U && (h->sr[R_LR0 + i] & ICH_LR_VINTID_MASK) == id);
        n += in;
    }
    return n;
}
/* HC_PTDEV_RELEASE of a line, and often its assign to another VM at once.
 * One of them on a line at a time: whose it is the model keeps outside
 * ptdev_lock. */
static void line_op(struct vm *m)
{
    static bool busy[NPL];
    u32 i = (u32)rnd(NPL);
    struct pl *q = &pl[i];

    if (busy[i])
        return;
    busy[i] = true;
    if (q->vm != 0U && (q->vm == m->id || rnd(3) != 0U)) {
        struct vm *o = &vm[q->vm];

        vm_lc_lock(o);
        if (q->vm == o->id) {               /* not destroyed meanwhile */
            COV(C_RELEASE);
            CK(51, ptdev_release(o, PLID(i)) == 0, "the release of SPI %u fails", PLID(i));
            q->vm = 0;
            q->owed = false;
            u32 n = listed(o, PLID(i)) + 1U + q->taking;    /* one on its way to a list */

            if (q->avail[o->id] > n)
                q->avail[o->id] = n;
        }
        vm_lc_unlock(o);
    }
    if (q->vm == 0U && rnd(4) != 0U) {
        ptdev_settle(PLID(i));
        vm_lc_lock(m);
        if (m->lc != VM_LC_EMPTY) {
            q->next = m->id;
            q->avail[m->id] += q->taking;   /* taken before the bind, looked up after */
            int rc = ptdev_assign(m, PLID(i), PLID(i), LEVEL(i));

            COV(rc == 0 ? C_BIND : C_BUSY);
            CK(51, rc == 0 || rc == PTDEV_EBUSY, "the assign of SPI %u fails: %d", PLID(i), rc);
            if (rc == 0) {
                q->vm = m->id;
                if (q->last != 0U && q->last != m->id)
                    COV(C_NEW_VM);
                q->last = m->id;
            }
            q->next = 0;
        }
        vm_lc_unlock(m);
    }
    busy[i] = false;
}
static void dev_op(void)                    /* the devices' own doing */
{
    struct pl *q = &pl[rnd(NPL)];
    u32 e = (u32)rnd(NLPI - NEMU);

    if (rnd(3) != 0U) {
        if (LEVEL(q - pl)) {
            q->line = true;
        } else {
            q->pend = true;
            q->owed = q->vm != 0U;
        }
        return;
    }
    for (u32 k = 0; fn.armed && k < PTDEV_MSI_MAX; k++)
        if (sl[k].used && sl[k].ev == e) {
            struct lpim *l = &lp[fn.vm][NEMU + e];

            l->avail++;
            l->owed = l->map && l->open == 0U;
            fn_send(e);
        }
}
/* The function goes to o, being built: from a VM that is gone, or by an
 * unplug with its vectors taken away and its owner's traps done. */
static void fn_move(struct vm *o)
{
    bool used = false;

    if (fn.armed || fn.vm == o->id)
        return;
    vm_lc_lock(o);
    for (u32 k = 0; k < PTDEV_MSI_MAX; k++)
        used = used || sl[k].used;
    u32 was = vm[fn.vm].lc;
    bool gone = was == VM_LC_EMPTY || was == VM_LC_CREATED;

    CK(50, !used || !gone, "a slot is still mapped for VM%u, reset or destroyed", fn.vm);
    if (o->lc == VM_LC_CREATED && (fn.vm == 0U || gone || (!used && fn.busy == 0U)))
        fn.vm = o->id;
    vm_lc_unlock(o);
}
static void relaunch(struct vm *m)
{
    u32 was = bound_to(&m->vcpu[0]);

    do_pause(m);
    if (!wait_quiesced(m) || vm_destroy(m) != VM_LC_OK)
        return;
    COV(C_RELAUNCH);
    if (vm_create(m, &vm_configs[m->id]) != VM_LC_OK)
        return;
    if (rnd(4) != 0U)
        move(m);
    if (sched_vm_start(m) == VM_LC_OK && bound_to(&m->vcpu[0]) != was)
        COV(C_MOVED);
}
static void dm_reset(struct vm *m)
{
    do_pause(m);
    if (wait_quiesced(m) && vm_reset(m) == VM_LC_OK) {
        COV(C_DM_RESET);
        (void)sched_vm_start(m);
    }
}
static void service_op(void)
{
    struct vm *m = &vm[1U + rnd(NR_VMS - 1U)];
    u32 r = (u32)rnd(calm ? 55U : 100U + move_w), c = NG + (u32)rnd(NR_CPUS - NG);

    /* a counter overflows, whatever its vCPU does: it counts till the next load */
    if (rnd(4) == 0U && hw[c].res != NULL && vm_arch_pmu(hw[c].res->owner) && mv[SV(hw[c].res)].gic_up) {
        COV(C_OVF);
        hw[c].ovf23 = true;
    }
    for (u32 n = settle ? 0U : (u32)rnd(4); n != 0U; n--)
        dev_op();
    if (rnd(8) == 0U)
        line_op(m);
    if (vits_present(m) && rnd(2) == 0U)    /* one message, or more than the list holds */
        for (u32 n = rnd(3) == 0U ? 5U : 1U; n != 0U; n--)
            msi_send(m, (u32)rnd(NEMU));
    if (rnd(8) == 0U)
        fn_move(&vm[2U + rnd(NR_VMS - 2U)]);
    if (r >= 95U) {
        relaunch(m);
    } else if (r < 25U) {                   /* keep it going */
        if (vm_is_paused(m)) {
            do_resume(m);
        } else if (m->scrub_left != 0U || m->restart != 0U) {
            /* the hypervisor is at it */
        } else if (m->lc == VM_LC_EMPTY) {
            if (vm_create(m, &vm_configs[m->id]) == VM_LC_OK) {
                if (rnd(3) != 0U)
                    move(m);
                (void)sched_vm_start(m);
            }
        } else if (m->lc == VM_LC_CREATED) {
            (void)sched_vm_start(m);
        } else if (!vm_any_vcpu_on(m)) {
            dm_reset(m);
        }
    } else if (r < 40U) {                   /* one line, or more than the list holds */
        for (u32 n = rnd(3) == 0U ? 5U : 1U; n != 0U; n--)
            pulse(m, SPI(m) + (u32)rnd(NSPI));
    } else if (r < 55U) {                   /* its device model answers */
        vm_lc_lock(m);
        for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
            if (mv[SV(&m->vcpu[i])].io && m->vcpu[i].state == VCPU_BLOCKED_IO) {
                mv[SV(&m->vcpu[i])].io = false;
                sched_wake_io(&m->vcpu[i]);
            }
        vm_lc_unlock(m);
    } else if (r < 62U) {
        do_pause(m);
    } else if (r < 75U) {
        do_resume(m);
    } else if (r < 77U) {
        (void)vm_reset(m);
    } else if (r < 78U) {
        (void)vm_destroy(m);
    } else if (r < 80U) {
        (void)vm_create(m, &vm_configs[m->id]);
        if (rnd(2) != 0U)
            move(m);
    } else if (r < 82U) {
        (void)sched_vm_start(m);
    } else {
        dm_reset(m);
    }
}
/* A listed copy ends on the vCPU that has it, or that put it back to wait for
 * a slot, wherever the interrupt goes by now: one that waits for its device
 * model, or sleeps with it in service. */
static bool held_back(const struct vm *m, u32 id)
{
    for (u32 q = 0; q < m->config->nr_vcpus; q++) {
        const struct vcpu *v = &m->vcpu[q];

        if (mv[SV(v)].act == id + 1U)
            return true;
        if (v->state != VCPU_BLOCKED_IO)
            continue;
        if (((id >= VGIC_LPI_BASE ? m->arch.its.lpi_pend[q][0] >> (id - VGIC_LPI_BASE)
                                  : v->arch.spi_pend[id / 64U] >> (id % 64U)) & 1U) != 0U)
            return true;
        for (u32 i = 1; i < 4U; i++)
            if ((v->arch.ich_lr[i] >> 62) != 0U && (v->arch.ich_lr[i] & ICH_LR_VINTID_MASK) == id)
                return true;
    }
    return false;
}
static void quiet_lines(const struct vcpu *v)
{
    struct vm *m = v->owner;

    for (u32 i = 0; i < NPL; i++) {
        const struct pl *q = &pl[i];
        u32 id = PLID(i);

        if (q->vm != m->id || vgicd_spi_target(m, id) != v->vcpu_idx || !mv[SV(&m->vcpu[0])].booted ||
            (m->arch.vgicd.enabled[1] >> (id - 32U) & 1U) == 0U || held_back(m, id))
            continue;
        CK(59, !q->owed, VN " sleeps, edge SPI %u lost", VA(v), id);
        CK(59, !q->line, VN " sleeps, level SPI %u still high", VA(v), id);
        CK(59, q->en, "SPI %u of VM%u is left disabled", id, m->id);
        CK(59, !q->act, "SPI %u of VM%u is left Active", id, m->id);
        CK(59, q->cpu == bound_to(v), "SPI %u of " VN " goes to pCPU%u", id, VA(v), q->cpu);
    }
}
static void quiet_lpis(const struct vcpu *v)
{
    struct vm *m = v->owner;

    for (u32 n = 0; vits_present(m) && its[m->id].up && n < NLPI; n++) {
        const struct lpim *l = &lp[m->id][n];

        CK(58, vits_lpi_enabled(m, LPI(n)) == l->en, "LPI %u of VM%u: its last INV or INVALL is not in effect", LPI(n),
           m->id);
        CK(58, !l->owed || !l->map || !l->en || l->col != v->vcpu_idx || held_back(m, LPI(n)),
           VN " sleeps, LPI %u lost", VA(v), LPI(n));
    }
}
static void quiet_physical(void)
{
    for (u32 i = 0; i < NPL; i++) {
        CK(51, irq_owner_query(PLID(i)) ==
               (pl[i].vm != 0U ? (u64)pl[i].vm << 8 | IRQ_OWNER_USER_VM : IRQ_OWNER_UNASSIGNED),
           "SPI %u, VM%u's, is %lx in the owner table", PLID(i), pl[i].vm, (unsigned long)irq_owner_query(PLID(i)));
        CK(59, pl[i].vm != 0U || (!pl[i].en && !pl[i].act), "SPI %u, nobody's, is left %s", PLID(i),
           pl[i].en ? "enabled" : "Active");
    }
    for (u32 k = 0; k < PTDEV_MSI_MAX; k++) {
        const struct vm *m = &vm[sl[k].vm];

        if (!sl[k].used)
            continue;
        CK(50, m->lc == VM_LC_STARTED, "slot %u is mapped for VM%u, reset or destroyed", k, m->id);
        for (u32 j = 0; j < m->config->nr_vcpus && !vm_is_paused(m); j++)
            CK(58, (rdist[sl[k].cpu].pend >> k & 1U) == 0U || m->config->vcpu_pcpu[j] != sl[k].cpu ||
                   (m->vcpu[j].state != VCPU_BLOCKED && m->vcpu[j].state != VCPU_RUNNING),
               VN " sleeps, LPI %u pending and disabled at its pCPU", VA(&m->vcpu[j]), ITS_LPI_BASE + k);
        if (lp[m->id][NEMU + sl[k].ev].map && !its[m->id].busy)
            CK(61, sl[k].cpu == m->config->vcpu_pcpu[lp[m->id][NEMU + sl[k].ev].col],
               "slot %u goes to pCPU%u, its LPI's vCPU is elsewhere", k, sl[k].cpu);
    }
}
/* All asleep, no timer armed, no watchdog: what must hold then */
static void check_quiet(void)
{
    for (u32 i = 1; i < NR_VMS; i++) {
        struct vm *m = &vm[i];
        bool p, q;

        CK(31, m->restart == 0U && m->scrub_left == 0U, "VM%u's reboot never ends", i);
        vm_pause_query(m, &p, &q);
        CK(32, !p || q, "VM%u is paused and never confirmed", i);
        CK(33, m->irq_lock.owner == m->irq_lock.next && m->lc_lock.owner == m->lc_lock.next,
           "a lock of VM%u is held", i);
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            struct vcpu *v = &m->vcpu[j];
            struct mv *k = &mv[SV(v)];
            u32 c = bound_to(v);
            bool in = v->state == VCPU_RUNNING && hw[c].in_guest && hw[c].res == v;

            /* a mark on one that is not current any more hurts nobody (ptdev.c, drained) */
            CK(34, v->on_claim == 0U && (v->leaving == 0U || percpu[c].cur_vcpu != v),
               VN " is claimed, or still leaving its guest", VA(v));
            CK(42, m->stopping == 0U || v->state == VCPU_OFF, VN " is on, its VM stopped", VA(v));
            if (m->lc != VM_LC_STARTED || p)
                continue;
            CK(35, in || v->state == VCPU_OFF || v->state == VCPU_BLOCKED || v->state == VCPU_BLOCKED_IO,
               VN " waits for a pCPU that sleeps (state %u)", VA(v), (unsigned)v->state);
            CK(41, v->state != VCPU_BLOCKED || (v->arch.cntv_ctl & 3U) != 1U, VN " sleeps past its timer", VA(v));
            /* but for one that sleeps with that very interrupt in service */
            CK(41, !in || k->act == T27 + 1U || (R(c, CNTV_CTL) & 3U) != 1U, VN " idles past its timer", VA(v));
            if (m->config->rt && v->state != VCPU_OFF)
                CK(41, hw[c].en30 == ((m->arch.vgicr[j].isenabler0 & 1U << T30) != 0U),
                   "PPI 30 of " VN " is %s, in its frame it is not", VA(v), hw[c].en30 ? "enabled" : "disabled");
            if (!in && v->state != VCPU_BLOCKED)
                continue;
            CK(41, !m->config->rt || !hw[c].act30 || k->act == T30 + 1U, VN " sleeps, PPI 30 left Active", VA(v));
            CK(36, (k->owed & m->arch.vgicr[j].isenabler0) == 0U, VN " sleeps, SGIs %x lost", VA(v), k->owed);
            CK(36, !vm_arch_pmu(m) || !hw[c].ovf23 || k->act == BOARD_PMU_IRQ + 1U,
               VN " sleeps, its PMU overflow lost", VA(v));
            u32 owed = mm[i].spi_owed & (m->arch.vgicd.enabled[SPI(m) / 32U] >> (SPI(m) % 32U));

            for (u32 s = 0; s < 8U; s++)
                CK(36, (owed & (1U << s)) == 0U || held_back(m, SPI(m) + s) || !mv[i * (u32)VCPUS_PER_VM].booted ||
                   vgicd_spi_target(m, SPI(m) + s) != j, VN " sleeps, SPI %u lost", VA(v), SPI(m) + s);
            quiet_lines(v);
            quiet_lpis(v);
        }
    }
    quiet_physical();
    COV(C_SETTLED);
}
static void quiet_kicks(void)               /* an operator takes its own interrupts */
{
    hw[me].kick = 0;
    R(me, CNTHP_CTL) = 0;
}
static void pace(void)
{
    quiet_kicks();
    hw[me].outs++;
    for (u64 k = rnd(svc_gap); k != 0U; k--)
        life_yield();
}
static void operator1(void)
{
    for (;;) {
        if (settle) {
            quiet_kicks();
            sleep_irq();
        }
        service_op();
        pace();
    }
}
static void settle_down(void)
{
    settle_at = steps;
    quiet = false;
    settle = true;
    for (u32 i = 1; i < NR_VMS; i++)
        wdt_off(&vm[i]);
    while (!quiet) {
        quiet_kicks();
        hw[0].asleep = true;
        sleep_irq();                        /* a kick, or quiet */
        /* a watchdog written before it saw the end */
        for (u32 i = 1; quiet && i < NR_VMS; i++)
            wdt_off(&vm[i]);
    }
    running = false;
    check_quiet();
    running = true;
    settle = false;
    hw[1].kick = 1;
}
static void operator0(void)
{
    for (;;) {
        den = 1U << rnd(7);
        for (u64 end = steps + 500U + rnd(30000); steps < end;) {
            service_op();
            pace();
        }
        settle_down();
        if (steps >= max_steps)
            return;
        for (u32 i = 1; i < NR_VMS; i++) {  /* bring them back */
            do_resume(&vm[i]);
            if (rnd(2) != 0U && vm[i].lc == VM_LC_STARTED && !vm_any_vcpu_on(&vm[i]))
                dm_reset(&vm[i]);
        }
    }
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}
/* ---- the directed cases, pCPU0 in charge ------------------------------- */
#define V2 (&vm[2].vcpu[0])
#define V3 (&vm[3].vcpu[0])
static bool in_guest(u32 p, const struct vcpu *v) { return hw[p].in_guest && hw[p].res == v; }
static bool never(void) { return false; }
/* pCPU p alone runs until c holds, till it sleeps with nothing to do, or
 * for a while */
static void run(u32 p, bool (*c)(void))
{
    until = c;
    until_step = steps + 20000U;
    while (!c() && can(p) && steps < until_step)
        to(p);
    until = never;
}
static bool v2_up(void) { return in_guest(bound_to(V2), V2) && mv[SV(V2)].gic_up; }
static bool v3_up(void) { return in_guest(bound_to(V3), V3) && mv[SV(V3)].gic_up; }
static bool v2_off(void) { return V2->state == VCPU_OFF; }
static bool v2_blocked(void) { return V2->state == VCPU_BLOCKED; }
static bool v3_blocked(void) { return V3->state == VCPU_BLOCKED; }
static bool v2_quiesced(void) { return quiesced(&vm[2]); }
static bool v2_armed(void) { return mv[SV(V2)].armed; }
static bool v3_armed(void) { return mv[SV(V3)].armed; }
static bool v2_in_guest(void) { return in_guest(2, V2); }
static bool v2_timer_set(void) { return todo[SV(V2)] == TD_RUN; }
static bool v2_got0(void) { return (got[SV(V2)] & 1U) != 0U; }
static bool v3_got27(void) { return got27[SV(V3)] != 0U; }
static void create_on(struct vm *m, u32 p)
{
    u8 a[VCPUS_PER_VM] = { (u8)p, (u8)p, (u8)p, (u8)p };

    PRE(vm_create(m, &vm_configs[m->id]) == VM_LC_OK && vm_set_affinity(m, a, 1, false, false, false) == VM_LC_OK);
}
static void start_on(struct vm *m, u32 p)
{
    create_on(m, p);
    PRE(sched_vm_start(m) == VM_LC_OK);
}
/* VM2 rebuilt on pCPU3 and running there; pCPU2 has confirmed its pause */
static void rebuild_on_3(void)
{
    PRE(v2_quiesced() && vm_destroy(&vm[2]) == VM_LC_OK);
    start_on(&vm[2], 3);
    run(3, v2_up);
    PRE(v2_up());
}

/* The entry the pause queued on pCPU2 outlives the VM: picked after the slot
 * was built again for pCPU3 it is nobody's here. */
static void case_stale_entry(void)
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    PRE(v2_up());
    PRE(sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    PRE(v2_quiesced() && !sched_queue_empty(2));      /* VM2 alone was on pCPU2 */
    PRE(vm_destroy(&vm[2]) == VM_LC_OK);
    start_on(&vm[2], 3);
    PRE(!sched_queue_empty(2) && V2->state == VCPU_RUNNABLE);
    run(2, never);                          /* on to its idle sleep */
    PRE(sched_queue_empty(2) && hw[2].asleep);
    run(3, v2_up);
    CK(35, v2_up(), VN " never ran on the pCPU it was moved to", VA(V2));
}

/* prev, stopped before the pause, is not saved again over the next boot */
static void stale_save(enum todo how, bool (*stopped)(void))
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    todo[SV(V2)] = how;
    run(2, stopped);
    PRE(stopped() && sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    PRE(v2_quiesced() && stopped() && hw[2].res == V2);
    start_on(&vm[3], 2);                    /* first in the queue */
    PRE(vm_reset(&vm[2]) == VM_LC_OK && sched_vm_start(&vm[2]) == VM_LC_OK);
    run(2, v3_up);
    PRE(v3_up() && V2->state == VCPU_RUNNABLE);
    CK(5, V2->arch.el1.tpidr_el1 == 0U && V2->arch.fp.q[3] == 0U,
       "registers of its last boot are in " VN ", reset and not loaded yet", VA(V2));
}
static void case_save_off(void) { stale_save(TD_OFF, v2_off); }
static void case_save_blocked(void) { stale_save(TD_SUSPEND, v2_blocked); }

/* A kick into pCPU2's idle window, meant for another VM, leaves alone what
 * waits for the vCPU pCPU2 last ran. Shown by the loss itself: the check
 * at the flush is off. */
static void spi_must_arrive(void)
{
    mask |= 2U;
    got[SV(V2)] = 0;
    pulse(&vm[2], SPI(&vm[2]));
    cpu_arch_kick(2);
    run(2, never);
    PRE(hw[2].kick == 0U && hw[2].asleep);
    run(3, v2_got0);
    CK(36, v2_got0(), "SPI %u never reaches " VN ": idle pCPU2 took it", SPI(&vm[2]), VA(V2));
}
/* VM2's vCPU blocked on pCPU2, its VM confirmed paused */
static void block_and_pause(void)
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    todo[SV(V2)] = TD_TIMER;
    run(2, v2_armed);
    todo[SV(V2)] = TD_SUSPEND;
    run(2, v2_blocked);
    PRE(v2_blocked() && sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    PRE(v2_quiesced() && v2_blocked());
}
/* rebuilt before pCPU2 has got any further than its confirmation: what runs
 * on pCPU3 is not the vCPU pCPU2 came back from, RUNNING or not */
static void case_run_again(void)
{
    block_and_pause();
    rebuild_on_3();
    run(2, never);
    PRE(hw[2].asleep);
}
static void case_idle_kick(void)
{
    block_and_pause();
    run(2, never);
    PRE(hw[2].asleep);
    rebuild_on_3();
    spi_must_arrive();
}
/* the same of a pCPU that never ran it: its loop starts with the vCPU the
 * board bound there as its current one (secondary.c, smp.c) */
static void case_loop_entry(void)
{
    PRE(percpu[2].cur_vcpu == V2 && !co[2].live);
    start_on(&vm[2], 3);
    run(3, v2_up);
    PRE(v2_up());
    spi_must_arrive();
}

/* CNTV stays armed on pCPU2 for a vCPU that blocked: going off after the VM
 * moved it is nobody's interrupt, once, and the next vCPU's timer works. */
static void case_idle_timer(void)
{
    block_and_pause();
    run(2, never);
    PRE(hw[2].asleep && (R(2, CNTV_CTL) & 3U) == 1U);
    rebuild_on_3();
    mask |= 2U;                             /* by its effect, as above */
    now = R(2, CNTV_CVAL);
    run(2, never);
    PRE(hw[2].asleep);
    CK(44, V2->arch.ich_lr[0] == 0U, "a timer interrupt of its last life is listed for " VN " by pCPU2", VA(V2));
    start_on(&vm[3], 2);
    run(2, v3_up);
    PRE(v3_up());
    todo[SV(V3)] = TD_TIMER;
    run(2, v3_armed);
    now += 2000000U;
    run(2, v3_got27);
    CK(41, v3_got27(), VN " never gets its timer interrupt after pCPU2 took one for nobody", VA(V3));
}

/* VM2's guest on pCPU2 has ended all its list held, more still waits: the
 * maintenance interrupt, a level, is up and not taken yet. */
static void ended_slots(void)
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    todo[SV(V2)] = TD_HOLD;                 /* takes nothing */
    for (u32 i = 0; i < NSPI; i++)
        pulse(&vm[2], SPI(&vm[2]) + i);
    run(2, never);
    for (u32 i = 1; i < 4U; i++)            /* its handlers ran: all ended */
        hw[2].sr[R_LR0 + i] &= ~(3ULL << 62);
    PRE(line_maint(2));
}

/* The guest ended an interrupt its list marked for refill when the pause's
 * kick came first: the maintenance interrupt, a level, is still up when the
 * vCPU has been let go and the pCPU idles. */
static void case_idle_maintenance(void)
{
    ended_slots();
    PRE(sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    PRE(v2_quiesced());
    run(2, never);                          /* a storm fails check 39 */
    PRE(hw[2].asleep);
}

/* The same slots of a vCPU another pCPU stopped (its VM powered off): it is
 * still the current one here, and nobody refills or empties its list. */
static bool idle_window2(void) { return percpu[2].idle_window != 0U; }
static void stopped_maintenance(bool on_pending)
{
    ended_slots();
    vm_guest_stop(&vm[2], VM_LIFELINE_GUEST_OFF);
    run(2, idle_window2);
    PRE(idle_window2() && v2_off() && line_maint(2));
    if (on_pending)                         /* by hand: CPU_ON refuses while the VM stops */
        PRE(vcpu_state_step(&V2->state, VCPU_EV_CPU_ON) == 0);
    run(2, never);                          /* a storm fails check 39 */
    PRE(hw[2].asleep);
}
static void case_off_maintenance(void) { stopped_maintenance(false); }
static void case_on_pending_maintenance(void) { stopped_maintenance(true); }

/* A counter the guest left running overflows after its pCPU confirmed the
 * pause: nobody's then, and the guest's own once it is resumed. */
static bool v2_pmu_done(void) { return !hw[2].ovf23; }
static void start_pmu(void)                 /* VM2 real-time on pCPU2, with the PMU */
{
    PRE(vm_create(&vm[2], &vm_configs[2]) == VM_LC_OK &&
        vm_set_affinity(&vm[2], (u8[VCPUS_PER_VM]){ 2, 2, 2, 2 }, 1, true, true, false) == VM_LC_OK &&
        sched_vm_start(&vm[2]) == VM_LC_OK);
    run(2, v2_up);
    PRE(v2_up() && hw[2].en23);
}
static void case_idle_pmu(void)
{
    start_pmu();
    PRE(sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    PRE(v2_quiesced());
    hw[2].ovf23 = true;
    run(2, never);
    PRE(hw[2].asleep && hw[2].ovf23 && sched_vm_resume(&vm[2]) == 0);
    run(2, v2_pmu_done);
    CK(36, v2_pmu_done(), "the PMU overflow of " VN ", idle pCPU2 took it, is lost after the resume", VA(V2));
}
/* The same of a vCPU that was blocked: resuming its VM does not wake it, so
 * the overflow must, before the resume or after. */
static void blocked_pmu(bool resumed)
{
    start_pmu();
    todo[SV(V2)] = TD_SUSPEND;
    run(2, v2_blocked);
    PRE(v2_blocked() && sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    run(2, never);
    PRE(!resumed || sched_vm_resume(&vm[2]) == 0);
    PRE(v2_blocked() && percpu[2].cur_vcpu == NULL && hw[2].asleep);
    hw[2].ovf23 = true;
    run(2, never);
    PRE(resumed || (v2_quiesced() && hw[2].ovf23 && sched_vm_resume(&vm[2]) == 0));
    run(2, v2_pmu_done);
    CK(36, v2_pmu_done(), "a PMU overflow %s the resume does not wake " VN ", blocked: state %u",
       resumed ? "after" : "before", VA(V2), (unsigned)V2->state);
}
static void case_pmu_paused(void) { blocked_pmu(false); }
static void case_pmu_resumed(void) { blocked_pmu(true); }
/* Each pCPU's counters are its own vCPU's: here the VM's second one. */
#define V21 (&vm[2].vcpu[1])
static bool v21_up(void) { return in_guest(2, V21) && mv[SV(V21)].gic_up; }
static bool v21_blocked(void) { return V21->state == VCPU_BLOCKED; }
static void case_pmu_second(void)
{
    PRE(vm_create(&vm[2], &vm_configs[2]) == VM_LC_OK &&
        vm_set_affinity(&vm[2], (u8[VCPUS_PER_VM]){ 3, 2, 2, 2 }, 2, true, true, false) == VM_LC_OK &&
        sched_vm_start(&vm[2]) == VM_LC_OK);
    todo[SV(V2)] = TD_CPU_ON;
    run(3, never);
    run(2, v21_up);
    PRE(v21_up() && hw[2].en23);
    todo[SV(V21)] = TD_SUSPEND;
    run(2, v21_blocked);
    PRE(v21_blocked() && sched_vm_pause(&vm[2]) == 0);
    run(3, v2_quiesced);
    run(2, never);
    PRE(v2_quiesced() && sched_vm_resume(&vm[2]) == 0);
    PRE(v21_blocked() && percpu[2].cur_vcpu == NULL && hw[2].asleep);
    hw[2].ovf23 = true;
    run(2, v2_pmu_done);
    CK(36, v2_pmu_done(), "a PMU overflow on pCPU2 does not wake " VN ", its VM's second: state %u",
       VA(V21), (unsigned)V21->state);
}

/* A stale entry again, the new affinity and the start landing at each step
 * of pCPU2's way through the pick: a vCPU seen startable is seen bound to
 * where it was started, else it is loaded here (check 7). */
static void case_pick_race(void)
{
    static const u8 to3[VCPUS_PER_VM] = { 3, 3, 3, 3 };
    bool dropped = false;

    for (u32 n = 1; !dropped; n++) {
        start_on(&vm[2], 2);
        run(2, v2_up);
        PRE(v2_up() && sched_vm_pause(&vm[2]) == 0);
        run(2, v2_quiesced);
        PRE(v2_quiesced() && !sched_queue_empty(2) && vm_destroy(&vm[2]) == VM_LC_OK);
        create_on(&vm[2], 2);
        until = never;
        for (until_step = steps + n; steps < until_step && can(2);)
            to(2);
        dropped = hw[2].asleep;             /* n went past the pick */
        PRE(vm_set_affinity(&vm[2], to3, 1, false, false, false) == VM_LC_OK &&
            sched_vm_start(&vm[2]) == VM_LC_OK);
        run(2, never);
        run(3, v2_up);
        PRE(v2_up() && sched_vm_pause(&vm[2]) == 0);
        run(3, v2_quiesced);
        PRE(v2_quiesced() && vm_destroy(&vm[2]) == VM_LC_OK);
        run(3, never);
    }
}

static bool v2_got0_or_v3(void) { return v2_got0() || v3_up(); }
/* An SPI at every step of a trapped WFI that blocks: before its look for
 * pending ones, between that and BLOCKED, after. None waits for the timer. */
static bool v2_in_wfi(void) { return todo[SV(V2)] == TD_RUN && !in_guest(2, V2); }
static void case_wfi_race(void)
{
    start_on(&vm[2], 2);
    start_on(&vm[3], 2);                    /* waits: VM2's WFI traps */
    run(2, v2_up);
    for (u32 n = 0; n < 100U; n++) {
        todo[SV(V2)] = TD_TIMER;            /* armed too: must not be what wakes it */
        run(2, v2_in_guest);
        run(2, v2_timer_set);
        PRE(v2_timer_set() && !sched_queue_empty(2));
        got[SV(V2)] = 0;
        todo[SV(V2)] = TD_WFI;
        run(2, v2_in_wfi);
        PRE(v2_in_wfi());
        until = never;
        for (until_step = steps + n; n != 0U && steps < until_step;)
            to(2);
        crossing = true;                    /* it may hold a lock */
        pulse(&vm[2], SPI(&vm[2]));
        crossing = false;
        run(2, v2_got0_or_v3);
        now += R(2, CNTFRQ) / 50U;          /* VM3's quantum, not VM2's timer */
        run(2, v2_got0);
        CK(36, v2_got0(), "SPI %u, sent %u steps into its WFI, does not wake " VN, SPI(&vm[2]), n, VA(V2));
    }
}

/* VM2's and VM3's vCPU share pCPU2, neither with a timer set: Linux stops
 * the clock event device of a CPU that has no timer queued. */
static bool v3_in_guest(void) { return in_guest(2, V3); }
static bool v3_got0(void) { return (got[SV(V3)] & 1U) != 0U; }
static void quanta(u32 n, bool (*c)(void))  /* of the 10 ms slice, or till c */
{
    for (; n != 0U && !c(); n--) {
        now += R(2, CNTFRQ) / 50U;
        run(2, c);
    }
}
static void share_pcpu2(enum todo t2, enum todo t3)
{
    start_on(&vm[2], 2);
    start_on(&vm[3], 2);
    run(2, v2_up);
    PRE(v2_up());
    quanta(10, v3_up);
    PRE(v3_up() && !sched_queue_empty(2));
    PRE(!mv[SV(V2)].armed && !mv[SV(V3)].armed && (R(2, CNTV_CTL) & 1U) == 0U);
    todo[SV(V2)] = t2;
    todo[SV(V3)] = t3;
}

/* Both idle: the pCPU sleeps, and an interrupt for either, or for both,
 * arrives. Yielding to each other they would keep it awake for good. */
static void case_idle_pair(void)
{
    share_pcpu2(TD_IDLE, TD_IDLE);
    for (u32 n = 0; n < 21U; n++) {
        u64 w = cov[C_WFI];

        run(2, never);
        CK(45, hw[2].asleep && cov[C_WFI] - w <= 4U,
           "two idle vCPUs keep pCPU2 awake: round %u, %lu trapped WFIs", n, cov[C_WFI] - w);
        got[SV(V2)] = got[SV(V3)] = 0;
        if (n % 3U != 0U)
            pulse(&vm[2], SPI(&vm[2]));
        if (n % 3U != 1U)
            pulse(&vm[3], SPI(&vm[3]));
        if (n % 3U != 0U) {
            run(2, v2_got0);
            CK(36, v2_got0(), VN ", idle, is not woken by its SPI: round %u", VA(V2), n);
        }
        if (n % 3U != 1U) {
            run(2, v3_got0);
            CK(36, v3_got0(), VN ", idle, is not woken by its SPI: round %u", VA(V3), n);
        }
    }
}

/* A guest that never turned its interrupt interface on (VENG1 clear) waits
 * by polling: no interrupt would end its WFI, so it stays in the queue. */
static void case_wfi_no_gic(void)
{
    share_pcpu2(TD_RUN, TD_IDLE);
    u64 w = cov[C_WFI];

    PRE(v3_in_guest());
    R(2, ICH_VMCR) &= ~(u64)ICH_VMCR_VENG1;
    run(2, v2_in_guest);
    PRE(v2_in_guest() && cov[C_WFI] == w + 1U);
    CK(35, V3->state == VCPU_RUNNABLE && !sched_queue_empty(2),
       VN " waits in WFI with its interrupts off: state %u, not queued", VA(V3), (unsigned)V3->state);
    quanta(10, v3_in_guest);
    CK(35, v3_in_guest(), VN " never runs again after its WFI", VA(V3));
}

/* V2 has done its WFI, V3 has the pCPU and V2's CPU interface is off the
 * hardware: whatever makes an interrupt deliverable to V2 must wake it. What
 * waits undeliverable (disabled, Group 0, distributor off) must not be
 * slept on: the write that frees it only kicks the pCPU. The writer is
 * another vCPU of VM2, on pCPU0. */
static void vm2_wr(u64 addr, u32 val)       /* addr 0: sends SGI val */
{
    struct vcpu *was = percpu[0].cur_vcpu;

    percpu[0].cur_vcpu = &vm[2].vcpu[1];
    if (addr != 0U)
        wr(&vm[2], addr, 4, val);
    else
        vgic_sgi_trap(((u64)val << 24) | 1U, true);
    percpu[0].cur_vcpu = was;
}
static bool v2_got_sgi(void) { return mv[SV(V2)].owed == 0U; }
static bool v2_got27(void) { return got27[SV(V2)] != 0U; }
static void case_wfi_wakes(void)
{
    enum { SPI0, SGI1, T_SOON, T_DUE };
    const u64 d = BOARD_GIC_DIST_BASE, r = BOARD_GIC_RDIST_BASE + VGICR_SGI_OFFSET;
    const u32 w = 4U * (SPI(&vm[2]) / 32U), b = 1U << (SPI(&vm[2]) % 32U), t = 1U << T27;
    const struct { const char *name; u32 kind; u64 off; u32 offv; u64 on; u32 onv; bool by_on; } src[] = {
        { "SPI", SPI0, 0, 0, 0, 0, false },
        { "SGI", SGI1, 0, 0, 0, 0, false },
        { "SPI set pending", SPI0, 0, 0, d + VGICD_ISPENDR_BASE + w, b, true },
        { "SGI set pending", SGI1, 0, 0, r + VGICR_ISPENDR0, 2, true },
        { "SPI enabled late", SPI0, d + VGICD_ICENABLER_BASE + w, b, d + VGICD_ISENABLER_BASE + w, b, false },
        { "SPI made Group 1 late", SPI0, d + VGICD_IGROUPR_BASE + w, ~b, d + VGICD_IGROUPR_BASE + w, ~0U, false },
        { "SPI, distributor on late", SPI0, d + VGICD_CTLR, 0, d + VGICD_CTLR, 2, false },
        { "SGI enabled late", SGI1, r + VGICR_ICENABLER0, 2, r + VGICR_ISENABLER0, 2, false },
        { "SGI, distributor on late", SGI1, d + VGICD_CTLR, 0, d + VGICD_CTLR, 2, false },
        { "SGI made Group 1 late", SGI1, r + VGICR_IGROUPR0, ~2U, r + VGICR_IGROUPR0, ~0U, false },
        { "timer, its PPI enabled late", T_SOON, r + VGICR_ICENABLER0, t, r + VGICR_ISENABLER0, t, false },
        { "timer, its PPI enabled after it was due", T_DUE, r + VGICR_ICENABLER0, t, r + VGICR_ISENABLER0, t, false },
    };

    share_pcpu2(TD_IDLE, TD_RUN);
    for (u32 i = 0; i < sizeof(src) / sizeof(src[0]); i++) {
        const u32 kind = src[i].kind;
        bool (*taken)(void) = kind == SPI0 ? v2_got0 : kind == SGI1 ? v2_got_sgi : v2_got27;
        u64 n;

        if (src[i].off != 0U)
            vm2_wr(src[i].off, src[i].offv);
        if (kind >= T_SOON) {
            todo[SV(V2)] = TD_TIMER;
            pulse(&vm[2], SPI(&vm[2]) + 1U);        /* out of its WFI, to set it */
            quanta(10, v2_timer_set);
            PRE(v2_timer_set() && v2_armed());
            todo[SV(V2)] = TD_IDLE;
        }
        got[SV(V2)] = got27[SV(V2)] = 0;
        n = cov[C_WFI];
        quanta(2, never);
        quanta(10, v3_in_guest);
        PRE(v3_in_guest() && cov[C_WFI] != n);
        if (kind == SGI1)
            mv[SV(V2)].owed |= 2U;
        if (src[i].by_on)
            mm[2].spi_sent |= 1U;                   /* not through the virq core */
        else if (kind == SPI0)
            pulse(&vm[2], SPI(&vm[2]));
        else if (kind == SGI1)
            vm2_wr(0, 1);
        else if (kind == T_DUE)
            now = V2->arch.cntv_cval;
        if (src[i].off != 0U) {                     /* it looks, and cannot take it */
            quanta(4, never);
            quanta(10, v3_in_guest);
            PRE(v3_in_guest() && !taken());
        }
        if (src[i].on != 0U)
            vm2_wr(src[i].on, src[i].onv);
        if (kind == T_SOON)
            now = V2->arch.cntv_cval;
        quanta(10, taken);
        CK(36, taken(), "%s: does not wake " VN " out of its WFI", src[i].name, VA(V2));
    }
}

/* An SPI made pending while disabled, at every step of V2's trapped WFI. Its
 * sender wakes only a BLOCKED vCPU and the save lists only what is enabled:
 * the look after BLOCKED alone finds one that came just before. Enabled
 * once V3 runs, which kicks and wakes nobody. */
static void case_wfi_race_disabled(void)
{
    const u64 en = BOARD_GIC_DIST_BASE + VGICD_ISENABLER_BASE + 4U * (SPI(&vm[2]) / 32U);
    const u64 dis = en - VGICD_ISENABLER_BASE + VGICD_ICENABLER_BASE;
    const u32 bit = 1U << (SPI(&vm[2]) % 32U);
    u32 early = 0, late = 0;

    share_pcpu2(TD_RUN, TD_RUN);
    for (u32 n = 0; n < 100U; n++) {
        vm2_wr(dis, bit);
        quanta(10, v2_in_guest);
        PRE(v2_in_guest() && !sched_queue_empty(2));
        got[SV(V2)] = 0;
        todo[SV(V2)] = TD_WFI;
        run(2, v2_in_wfi);
        PRE(v2_in_wfi());
        until = never;
        for (until_step = steps + n; n != 0U && steps < until_step;)
            to(2);
        early += V2->state == VCPU_RUNNING;
        late += V2->state == VCPU_BLOCKED;
        crossing = true;                    /* it may hold a lock */
        pulse(&vm[2], SPI(&vm[2]));
        crossing = false;
        run(2, v3_in_guest);
        quanta(10, v3_in_guest);
        PRE(v3_in_guest() && !v2_got0());
        vm2_wr(en, bit);
        quanta(10, v2_got0);
        CK(36, v2_got0(), "SPI %u, pending %u steps into its WFI and enabled later, does not wake " VN,
           SPI(&vm[2]), n, VA(V2));
    }
    PRE(early > 1U && late > 1U);           /* both sides of BLOCKED */
}

/* V2 has pCPU2 to itself. One kick tells it of a pause of V3's VM and of an
 * interrupt for V2: the way out to confirm the pause must not lose the
 * other. No time slice helps: a WFI on the hardware ends by an interrupt. */
static bool v2_alone(void) { return v2_in_guest() && v3_blocked() && hw[2].kick == 0U; }
static void pause_kick(bool sgi)
{
    bool (*taken)(void) = sgi ? v2_got_sgi : v2_got0;

    share_pcpu2(TD_RUN, TD_IDLE);
    quanta(10, v2_alone);
    PRE(v2_alone() && sched_queue_empty(2));
    got[SV(V2)] = 0;
    PRE(sched_vm_pause(&vm[3]) == 0 && hw[2].kick != 0U);
    if (sgi) {
        mv[SV(V2)].owed |= 2U;
        vm2_wr(0, 1);
    } else {
        pulse(&vm[2], SPI(&vm[2]));
    }
    PRE(v2_in_guest() && hw[2].kick != 0U && sched_pause_pending(2) && !taken());
    todo[SV(V2)] = TD_IDLE;
    run(2, taken);
    CK(36, taken(), "%s for " VN " is lost, its kick shared with the pause of VM3", sgi ? "SGI 1" : "an SPI", VA(V2));
}
static void case_pause_kick_spi(void) { pause_kick(false); }
static void case_pause_kick_sgi(void) { pause_kick(true); }

/* V2, in its timer handler, pends PPI 27 again, turns the timer off, ends the
 * interrupt and sleeps before the PPI gets to EL2. V3 is queued: its
 * switch-in clears the physical pending. Not ended (Active) it cannot be
 * delivered: V2 sleeps, and does not take turns with V3. Nor when PPI 27 is
 * disabled: then the write that enables it, a sibling's, must wake V2. */
static bool v2_slept(void) { return todo[SV(V2)] == TD_RUN && V2->state != VCPU_RUNNING; }
static void hand_pend(enum todo how)
{
    share_pcpu2(TD_RUN, TD_RUN);
    quanta(10, v2_in_guest);
    todo[SV(V2)] = TD_TIMER;
    run(2, v2_timer_set);
    PRE(v2_timer_set() && v2_armed());
    todo[SV(V2)] = how;
    now = R(2, CNTV_CVAL);
    quanta(20, v2_slept);
    PRE(v2_slept());
    if (how >= TD_PEND_ACTIVE) {
        run(2, never);
        CK(45, v2_blocked(), VN " does not sleep, PPI 27 pended by hand but %s: state %u",
           VA(V2), how == TD_PEND_ACTIVE ? "Active" : "disabled", (unsigned)V2->state);
        return;
    }
    quanta(10, v2_got27);
    CK(36, v2_got27(), "PPI 27, pended by hand and ended just before " VN " sleeps, is lost: state %u",
       VA(V2), (unsigned)V2->state);
}
static void case_hand_wfi(void) { hand_pend(TD_PEND_WFI); }
static void case_hand_suspend(void) { hand_pend(TD_PEND_SUSPEND); }
static void case_hand_active(void) { hand_pend(TD_PEND_ACTIVE); }
static void case_hand_disabled(void) { hand_pend(TD_PEND_MASKED); }
static void case_hand_enabled(void)
{
    hand_pend(TD_PEND_MASKED);
    PRE(v3_in_guest() && !v2_got27() && V2->arch.timer_ppi_pend);
    vm2_wr(BOARD_GIC_RDIST_BASE + VGICR_SGI_OFFSET + VGICR_ISENABLER0, 1U << T27);
    quanta(10, v2_got27);
    CK(36, v2_got27(), "PPI 27, pended by hand and enabled only now, does not wake " VN ": state %u",
       VA(V2), (unsigned)V2->state);
}

/* PPI 27, pended by hand in its handler and ended, is at EL2's door when a
 * sibling disables it: it stays pending, for when it is enabled again. */
static bool v2_ended(void) { return ended; }
static void case_hand_sibling(void)
{
    const u64 r = BOARD_GIC_RDIST_BASE + VGICR_SGI_OFFSET;

    start_on(&vm[2], 2);
    run(2, v2_up);
    todo[SV(V2)] = TD_TIMER;
    run(2, v2_timer_set);
    PRE(v2_armed());
    todo[SV(V2)] = TD_PEND_EOI;
    now = R(2, CNTV_CVAL);
    run(2, v2_ended);
    PRE(v2_ended() && v2_in_guest() && line27(2) && hw[2].pend27);
    vm2_wr(r + VGICR_ICENABLER0, 1U << T27);
    run(2, never);
    PRE(!v2_got27() && !hw[2].en27 && !hw[2].act27);
    vm2_wr(r + VGICR_ISENABLER0, 1U << T27);
    run(2, v2_got27);
    CK(36, v2_got27(), "PPI 27 of " VN ", pended by hand, a sibling disabled and enabled it, is lost", VA(V2));
}
/* The same of PPI 23, its overflow gone, taken by EL2 once a pause let the
 * vCPU go. */
static bool v2_got23(void) { return got23[SV(V2)] != 0U; }
static void case_hand_pmu(void)
{
    start_pmu();
    todo[SV(V2)] = TD_PEND_EOI23;
    hw[2].ovf23 = true;
    run(2, v2_ended);
    PRE(v2_ended() && line23(2) && !hw[2].ovf23 && sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    run(2, never);
    PRE(hw[2].asleep && !hw[2].en23 && !hw[2].ovf23 && !v2_got23() && sched_vm_resume(&vm[2]) == 0);
    run(2, v2_got23);
    CK(36, v2_got23(), "PPI 23 of " VN ", pended by hand, idle pCPU2 took it, is lost", VA(V2));
}

/* VM2 with vCPU 0 on pCPU2 and vCPU 1, not started, on pCPU3 */
static void start_two(void)
{
    PRE(vm_create(&vm[2], &vm_configs[2]) == VM_LC_OK &&
        vm_set_affinity(&vm[2], (u8[VCPUS_PER_VM]){ 2, 3, 3, 3 }, 2, false, false, false) == VM_LC_OK &&
        sched_vm_start(&vm[2]) == VM_LC_OK);
    run(2, v2_up);
    PRE(v2_up() && V21->state == VCPU_OFF);
}
static bool v21_on3(void) { return in_guest(3, V21) && mv[SV(V21)].gic_up; }
static void second_on(void)
{
    todo[SV(V2)] = TD_CPU_ON;
    run(2, never);
    run(3, v21_on3);
    PRE(v21_on3());
}
/* vgic_inject_spi with a target read before the guest rerouted the SPI off
 * that vCPU, which is OFF: after a CPU_OFF, or since the VM started. */
static void raise_across_reroute(bool ran)
{
    const u32 id = SPI(&vm[2]);
    const u64 route = BOARD_GIC_DIST_BASE + VGICD_IROUTER_BASE + 8U * (id - 32U);

    start_two();
    if (ran) {
        second_on();
        todo[SV(V21)] = TD_OFF;
        run(3, never);
        PRE(V21->state == VCPU_OFF);
    }
    got[SV(V2)] = 0;
    vm2_wr(route, 1);
    struct vcpu *t = &vm[2].vcpu[vgicd_spi_target(&vm[2], id)];

    PRE(t == V21);
    vm2_wr(route, 0);
    PRE(vgicd_spi_target(&vm[2], id) == 0U);
    mm[2].spi_sent |= 1U;
    vgic_inject_spi(t, id);
    run(2, v2_got0);
    CK(36, v2_got0(), "SPI %u, raised across its reroute off " VN ", which %s, is lost", id, VA(V21),
       ran ? "went OFF" : "never ran");
}
static void case_raise_off(void) { raise_across_reroute(true); }
static void case_raise_never_on(void) { raise_across_reroute(false); }

static void bind_line(u32 i)                /* to VM2, on pCPU2 */
{
    PRE(ptdev_assign(&vm[2], PLID(i), PLID(i), LEVEL(i)) == 0 && pl[i].cpu == 2U);
    pl[i].vm = 2;
}
static bool lr_is(u32 p, u32 j, u32 state, u32 id)
{
    u64 lr = hw[p].sr[R_LR0 + j];

    return (lr >> 62) == state && (lr & ICH_LR_VINTID_MASK) == id;
}
/* Four lines, three list registers, all hardware-linked and so without an
 * EOI maintenance interrupt: the underflow one brings the last. */
static bool four_taken(void)
{
    u32 left = 0;

    for (u32 i = 0; i < 4U; i++)
        left += pl[i].owed || pl[i].line;
    return left == 0U;
}
static void case_lines_full(void)
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    todo[SV(V2)] = TD_HOLD;
    for (u32 i = 0; i < 4U; i++) {
        bind_line(i);
        pl[i].line = LEVEL(i);
        pl[i].pend = pl[i].owed = !LEVEL(i);
    }
    run(2, never);
    for (u32 j = 1; j < 4U; j++)
        PRE((hw[2].sr[R_LR0 + j] & ICH_LR_HW) != 0U && (hw[2].sr[R_LR0 + j] >> 62) == 1U);
    todo[SV(V2)] = TD_IDLE;                 /* no other exit helps */
    run(2, four_taken);
    CK(36, four_taken(), "of four passed-through lines the last never gets to " VN, VA(V2));
}
static bool v2_in_line(void) { return mv[SV(V2)].act == PLID(0) + 1U; }
static void case_line_off(void)
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    bind_line(0);
    pl[0].line = true;
    run(2, v2_in_line);
    PRE(v2_in_line() && pl[0].act);
    todo[SV(V2)] = TD_OFF_NOW;
    run(2, v2_off);
    PRE(v2_off());
    run(2, never);
    CK(59, !pl[0].act, "SPI %u stays Active, its vCPU went OFF servicing it", PLID(0));
}

/* LPIs 0-2 of VM2 fill vCPU 0's list, not taken, 3 waits in its set; vCPU 1
 * runs on pCPU3. The commands come from pCPU0. */
static bool lpi_pending(u32 cpu, u32 n) { return (vm[2].arch.its.lpi_pend[cpu][0] & lpi_bit(n)) != 0U; }
static void hold_lpis(void)
{
    start_two();
    second_on();
    todo[SV(V2)] = todo[SV(V21)] = TD_HOLD;
    its_coll(V21);
    for (u32 n = 0; n < 4U; n++) {
        lp[2][n].avail++;
        PRE(inject_msi(&vm[2], n) == 0);
    }
    run(2, never);
    for (u32 n = 0; n < 3U; n++)
        PRE(!lpi_pending(0, n) && (lr_is(2, 1, 1, LPI(n)) || lr_is(2, 2, 1, LPI(n)) || lr_is(2, 3, 1, LPI(n))));
    PRE(lpi_pending(0, 3) && v2_in_guest() && v21_on3());
}
static void case_lpi_disable(void)
{
    hold_lpis();
    set_prop(&vm[2], 0, false, 0xA0U);
    it_ok(&vm[2], INV, DEV_EMU, 0, 0);
    PRE(!vits_lpi_enabled(&vm[2], LPI(0)));
    run(2, never);
    for (u32 j = 1; j < 4U; j++)
        CK(56, !lr_is(2, j, 1, LPI(0)), "LPI %u, disabled and the INV done, is still listed for " VN, LPI(0), VA(V2));
    CK(56, lpi_pending(0, 0), "LPI %u, disabled, is not pending any more", LPI(0));
}
static void case_lpi_discard(void)
{
    hold_lpis();
    it_ok(&vm[2], DISCARD, DEV_EMU, 3, 0);
    CK(62, !lpi_pending(0, 3) && !lpi_pending(1, 3), "LPI %u, DISCARDed, is still pending", LPI(3));
}
/* Disabled and DISCARDed before its vCPU looks at its list again: the copy
 * there goes, not back to the pending set, where a new event with the same
 * INTID would find it. */
static void case_lpi_discard_listed(void)
{
    hold_lpis();
    set_prop(&vm[2], 0, false, 0xA0U);
    u64 at = it_put(&vm[2], vm[2].arch.its.cwriter, INV | (u64)DEV_EMU << 32, 0, 0);
    at = it_put(&vm[2], at, DISCARD | (u64)DEV_EMU << 32, 0, 0);
    wr(&vm[2], BOARD_GIC_ITS_BASE + 0x88U, 8, at);
    PRE(vm[2].arch.its.creadr == at && !vits_lpi_enabled(&vm[2], LPI(0)));
    run(2, never);
    for (u32 j = 1; j < 4U; j++)
        PRE(!lr_is(2, j, 1, LPI(0)));
    CK(62, !lpi_pending(0, 0) && !lpi_pending(1, 0), "LPI %u, DISCARDed while listed, is pending again", LPI(0));
}
static void case_lpi_off(void)              /* Linux: MOVI all away, then CPU_OFF */
{
    u32 n = 0;

    hold_lpis();
    for (u32 i = 0; i < 4U; i++)
        it_ok(&vm[2], MOVI, DEV_EMU, i, 1);
    todo[SV(V2)] = TD_OFF_NOW;
    run(2, v2_off);
    PRE(v2_off());
    run(3, never);
    for (u32 i = 0; i < 4U; i++)
        n += lpi_pending(1, i) || lr_is(3, 1, 1, LPI(i)) || lr_is(3, 2, 1, LPI(i)) || lr_is(3, 3, 1, LPI(i));
    CK(62, n == 4U, "%u of 4 LPIs moved off " VN " are at " VN " after its CPU_OFF", n, VA(V2), VA(V21));
}
/* An LPI at every step of a trapped WFI that blocks, as "interrupt in a WFI":
 * past the last flush and not BLOCKED yet nobody but the look after BLOCKED
 * finds it, in the pending set. */
static bool v2_got_lpi(void) { return (gotl[SV(V2)] & 1U) != 0U; }
static bool v2_got_lpi_or_v3(void) { return v2_got_lpi() || v3_up(); }
static void case_lpi_wfi(void)
{
    u32 saved = 0, late_ones = 0;

    start_on(&vm[2], 2);
    start_on(&vm[3], 2);                    /* waits: VM2's WFI traps */
    run(2, v2_up);
    PRE(v2_up() && its[2].up);
    for (u32 n = 0; n < 200U && late_ones < 5U; n++) {
        run(2, v2_in_guest);
        PRE(v2_in_guest() && !sched_queue_empty(2));
        gotl[SV(V2)] = 0;
        todo[SV(V2)] = TD_WFI;
        run(2, v2_in_wfi);
        PRE(v2_in_wfi());
        until = never;
        for (until_step = steps + n; n != 0U && steps < until_step;)
            to(2);
        bool running = V2->state == VCPU_RUNNING;

        late_ones += !running;
        lp[2][0].avail++;
        PRE(inject_msi(&vm[2], 0) == 0);
        if (running) {                      /* no wake: is the last flush past? */
            until = v2_blocked;
            until_step = steps + 20000U;
            while (!v2_blocked() && !v2_got_lpi() && steps < until_step)
                to(2);
            until = never;
            saved += v2_blocked() && lpi_pending(0, 0) && V2->arch.ich_lr[1] == 0U &&
                     V2->arch.ich_lr[2] == 0U && V2->arch.ich_lr[3] == 0U;
        }
        run(2, v2_got_lpi_or_v3);
        now += R(2, CNTFRQ) / 50U;          /* VM3's quantum */
        run(2, v2_got_lpi);
        CK(36, v2_got_lpi(), "LPI %u, sent %u steps into its WFI, does not wake " VN, LPI(0), n, VA(V2));
    }
    PRE(saved != 0U && late_ones != 0U);
}
/* The LPI disabled as it comes, and enabled by a sibling once VM3 has the
 * pCPU: the INV only kicks it, so vCPU 2.0 must not sleep on the pending one. */
static void case_lpi_wfi_disabled(void)
{
    u32 early = 0, late = 0;

    share_pcpu2(TD_RUN, TD_RUN);
    quanta(10, v2_in_guest);
    PRE(v2_up() && its[2].up);
    for (u32 n = 0; n < 100U && late < 5U; n++) {
        set_prop(&vm[2], 0, false, 0xA0U);
        it_ok(&vm[2], INV, DEV_EMU, 0, 0);
        quanta(10, v2_in_guest);
        PRE(v2_in_guest() && !sched_queue_empty(2));
        gotl[SV(V2)] = 0;
        todo[SV(V2)] = TD_WFI;
        run(2, v2_in_wfi);
        PRE(v2_in_wfi());
        until = never;
        for (until_step = steps + n; n != 0U && steps < until_step;)
            to(2);
        early += V2->state == VCPU_RUNNING;
        late += V2->state == VCPU_BLOCKED;
        lp[2][0].avail++;
        PRE(inject_msi(&vm[2], 0) == 0);
        run(2, v3_in_guest);
        quanta(10, v3_in_guest);
        PRE(v3_in_guest() && !v2_got_lpi() && lpi_pending(0, 0));
        set_prop(&vm[2], 0, true, 0xA0U);
        it_ok(&vm[2], INV, DEV_EMU, 0, 0);
        quanta(10, v2_got_lpi);
        CK(36, v2_got_lpi(), "LPI %u, pending %u steps into its WFI and enabled later, does not wake " VN,
           LPI(0), n, VA(V2));
    }
    PRE(early > 1U && late > 1U);           /* both sides of BLOCKED */
}

/* pCPU2 is kicked again as soon as it took a kick, as by siblings that send
 * SGIs without end: its loop still leaves the idle window. */
static void case_idle_pause_flood(void)
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    PRE(sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    run(2, never);
    PRE(hw[2].asleep && percpu[2].idle_window);
    flood = 2;
    gic_kick_pcpu(2);
    run(2, v2_quiesced);
    PRE(sched_vm_resume(&vm[2]) == 0);
    run(2, v2_in_guest);
    CK(60, v2_in_guest(), "kicks without end keep pCPU2 in its idle window");
    flood = 0;
}

/* The same while VM3 waits for pCPU2: the time slice of VM2, which its
 * siblings keep kicked, still ends. */
static void case_slice_flood(void)
{
    share_pcpu2(TD_RUN, TD_RUN);
    quanta(10, v2_in_guest);
    PRE(v2_in_guest() && !sched_queue_empty(2));
    flood = 2;
    gic_kick_pcpu(2);
    quanta(50, v3_in_guest);
    CK(60, v3_in_guest(), "kicks without end keep the time slice of " VN " from ending: " VN " waits, 50 are over",
       VA(V2), VA(V3));
    flood = 0;
}

/* vCPU 2.1, on pCPU3, sends vCPU 2.0 an interrupt, and stops after k of its
 * steps; pCPU2 does n of its own, then the sender ends. vCPU 2.0 meanwhile
 * is switched in after VM3, or sleeps (VM3 is switched in). LIFE_CROSS=1:
 * every k and n; by default every k, and one n in 97. Whatever the order,
 * once the sender is done nobody is on the way: the interrupt is listed, or
 * a kick or the pCPU's queue brings it. */
static bool v21_sent(void) { return in_guest(3, V21) && todo[SV(V21)] == TD_HOLD; }
static bool v2_or_v3(void) { return v2_in_guest() || v3_in_guest(); }
static bool v2_got_it(void) { return mv[SV(V2)].owed == 0U && v2_got0(); }
static void steps_of(u32 p, u32 n, bool (*c)(void))
{
    until = c;
    for (until_step = steps + n; !c() && can(p) && steps < until_step;)
        to(p);
    until = never;
}
static void send_across(enum todo how, bool sleeps)
{
    const u64 dis = BOARD_GIC_DIST_BASE + VGICD_ICENABLER_BASE + 4U * (SPI(&vm[2]) / 32U);
    const char *const name = how == TD_SGI ? "an SGI" : how == TD_ISPENDR ? "GICD_ISPENDR" : "GICD_ISENABLER";
    const u32 stride = (u32)env("LIFE_CROSS", 97);
    u32 orders = 0, away = 0;

    for (u32 k = 0, sent = 0; sent == 0U; k++)
        for (u32 n = k % stride, over = 0; over == 0U; n += stride) {
            quanta(10, sleeps ? v2_in_guest : v3_in_guest);
            PRE(sleeps ? v2_in_guest() : v3_in_guest());
            PRE(sleeps ? !sched_queue_empty(2) : V2->state == VCPU_RUNNABLE);
            got[SV(V2)] = how == TD_SGI ? 1U : 0U;
            if (how == TD_SGI) {
                mv[SV(V2)].owed |= 2U;
            } else {
                mm[2].spi_sent |= 1U;
                if (how == TD_ISENABLER) {
                    vm2_wr(dis, 1U << (SPI(&vm[2]) % 32U));
                    pulse(&vm[2], SPI(&vm[2]));
                    hw[2].kick = 0;         /* spent, nothing to list */
                }
            }
            if (sleeps) {
                todo[SV(V2)] = TD_WFI;
                run(2, v2_in_wfi);
                PRE(v2_in_wfi());
            } else {
                now += R(2, CNTFRQ) / 50U;  /* VM3's time is over */
            }
            todo[SV(V21)] = how;
            steps_of(3, k, v21_sent);
            sent = v21_sent();
            steps_of(2, n, sleeps ? v3_in_guest : v2_in_guest);
            away += percpu[2].cur_vcpu != V2;
            over = sleeps ? v3_in_guest() : v2_in_guest();
            run(3, v21_sent);
            PRE(v21_sent());
            orders++;
            run(2, v2_or_v3);               /* out of the hypervisor */
            CK(47, stays(V2) == NULL, VN " stays %s: %s, stopped after %u steps, crosses %u of its pCPU's", VA(V2),
               stays(V2), name, k, n);
            if (v2_in_guest())
                run(2, v2_got_it);
            quanta(10, v2_got_it);
            CK(36, v2_got_it(), "%s, stopped after %u steps, crosses %u of pCPU2's: " VN " never gets it",
               name, k, n, VA(V2));
        }
    PRE(orders > 100U && away != 0U);
}
static void across(bool sleeps)
{
    start_two();
    second_on();
    start_on(&vm[3], 2);
    quanta(10, v3_up);
    PRE(v3_up() && v21_on3());
    todo[SV(V21)] = TD_HOLD;
    crossing = true;
    for (enum todo how = TD_SGI; how <= TD_ISENABLER; how++)
        send_across(how, sleeps);
}
static void case_send_switch_in(void) { across(false); }
static void case_send_sleep(void) { across(true); }

/* An SPI at every step of VM2's pause: with cur_vcpu gone nobody is kicked,
 * so the resume has to bring it. */
static void case_send_pause(void)
{
    start_on(&vm[2], 2);
    run(2, v2_up);
    crossing = true;
    for (u32 n = 0, over = 0; over == 0U; n++) {
        run(2, v2_in_guest);
        PRE(v2_in_guest() && sched_vm_pause(&vm[2]) == 0);
        steps_of(2, n, v2_quiesced);
        over = v2_quiesced();
        got[SV(V2)] = 0;
        pulse(&vm[2], SPI(&vm[2]));
        run(2, v2_quiesced);
        PRE(v2_quiesced() && percpu[2].cur_vcpu == NULL && sched_vm_resume(&vm[2]) == 0);
        run(2, v2_got0);
        CK(36, v2_got0(), "SPI %u, sent %u steps into the pause of " VN ", is lost", SPI(&vm[2]), n, VA(V2));
    }
}

/* VM3's vCPU runs on pCPU2, vCPU 2.0 waits in the queue there. What vCPU 2.1
 * does, again and again, to the passed-through line routed to vCPU 2.0, or to
 * its timer interrupt, costs VM3 an interrupt or two, not one each time; and
 * vCPU 2.0 has them all once it runs. */
#define GD(r)   (BOARD_GIC_DIST_BASE + VGICD_##r##_BASE)
#define ROUTE(i) (GD(IROUTER) + 8U * (PLID(i) - 32U))
#define LINE(i) (1U << (PLID(i) - 32U))     /* in GICD register 1 */
#define EDGE    4U                          /* an edge line, which boot() routes to vCPU 0 */
#define ROUNDS  20U
static u32 line;                            /* the one a case is about */
static void a_while(void)                   /* a small part of VM3's slice */
{
    steps_of(2, 60U, never);
    run(2, v3_in_guest);
}
static bool v21_in_line(void) { return mv[SV(V21)].act == PLID(line) + 1U; }
static bool v21_ended(void) { return !v21_in_line() && !pl[line].act; }
static bool v21_ended_all(void) { return v21_ended() && !pl[line].pend; }
static bool v21_wrote(void) { return todo[SV(V21)] != TD_WR; }
static bool v21_back(void) { return v21_on3() && hw[3].kick == 0U; }
static bool line_taken(void) { return !pl[line].line && !pl[line].owed; }
static bool line_quiet(void)
{
    const struct pl *q = &pl[line];

    return q->en && !q->act && !q->pend && !q->line;
}
static bool v2_line_quiet(void) { return v2_in_guest() && line_quiet(); }
/* by vCPU 2.1 on pCPU3: a write from pCPU0 in its name would use pCPU0's
 * list registers for what follows a reroute to it */
static void v21_wr(u64 at, u32 val)
{
    wr_at = at;
    wr_val = val;
    todo[SV(V21)] = TD_WR;
    run(3, v21_wrote);
    PRE(v21_wrote());
}
static void edge(void) { pl[line].pend = pl[line].owed = true; }    /* the device's */
static void steal_start(u32 i, enum todo t3)    /* i: the line, NPL for none */
{
    line = i;
    start_two();
    second_on();
    start_on(&vm[3], 2);
    quanta(10, v3_up);
    PRE(v3_up() && v21_on3());
    if (i < NPL) {
        vm2_wr(ROUTE(i), 0);
        bind_line(i);
    }
    todo[SV(V3)] = t3;
    todo[SV(V21)] = TD_HOLD;
    quanta(10, v2_in_guest);
    quanta(10, v3_in_guest);                /* the start of its slice */
    a_while();
    PRE(v3_in_guest() && V2->state == VCPU_RUNNABLE);
    stolen[0] = stolen[1] = 0;
}
static void steal_end(bool ppi, const char *how)
{
    PRE(v3_in_guest() && V2->state == VCPU_RUNNABLE);   /* one slice, all of it */
    CK(60, stolen[ppi] <= 2U, "%s: " VN " loses the time of %u interrupts in %u rounds", how, VA(V3), stolen[ppi],
       ROUNDS);
    if (ppi)
        return;
    quanta(10, v2_line_quiet);
    CK(59, v2_line_quiet(), "%s: SPI %u never gets to rest at " VN, how, PLID(line), VA(V2));
    if (LEVEL(line))
        pl[line].line = true;
    else
        edge();
    run(2, line_taken);
    CK(59, line_taken(), "%s: the next interrupt of SPI %u never reaches " VN ", which runs", how, PLID(line), VA(V2));
}
static bool line_pending(void) { return (rd(&vm[2], GD(ISPENDR) + 4U) & LINE(line)) != 0U; }
static bool vm2_sees_pending(void)          /* GICD_ISPENDR, by vCPU 2.1 */
{
    struct vcpu *was = percpu[0].cur_vcpu;
    bool p;

    percpu[0].cur_vcpu = V21;
    p = line_pending();
    percpu[0].cur_vcpu = was;
    return p;
}
static void case_steal_edge(void)
{
    steal_start(EDGE, TD_HOLD);
    for (u32 n = 0; n < ROUNDS; n++) {
        v21_wr(GD(ISPENDR) + 4U, LINE(EDGE));
        a_while();
        CK(59, vm2_sees_pending(), "GICD_ISPENDR of SPI %u reads 0 after it was set", PLID(EDGE));
        v21_wr(GD(ICPENDR) + 4U, LINE(EDGE));
        CK(59, !vm2_sees_pending(), "GICD_ISPENDR of SPI %u reads 1 after it was cleared", PLID(EDGE));
        gic_kick_pcpu(3);                   /* vCPU 2.1's own switch-in opens nothing */
        run(3, v21_back);
        a_while();
    }
    steal_end(false, "ISPENDR, ICPENDR");
}
static void case_steal_level(void)
{
    steal_start(0, TD_HOLD);
    pl[0].line = true;
    for (u32 n = 0; n < ROUNDS; n++) {
        a_while();
        v21_wr(GD(ICPENDR) + 4U, LINE(0));
        CK(59, vm2_sees_pending(), "SPI %u, a level still high, does not read pending", PLID(0));
    }
    a_while();
    steal_end(false, "ICPENDR, the level high");
}
static void steal_route(bool inside)        /* routed back before its EOI, or after */
{
    steal_start(EDGE, TD_HOLD);
    for (u32 n = 0; n < ROUNDS; n++) {
        v21_wr(ROUTE(EDGE), 1);
        v21_wr(GD(ISPENDR) + 4U, LINE(EDGE));
        todo[SV(V21)] = TD_RUN;
        run(3, v21_in_line);
        PRE(v21_in_line());
        if (inside)
            v21_wr(ROUTE(EDGE), 0);
        todo[SV(V21)] = TD_RUN;
        run(3, inside ? v21_ended : v21_ended_all);
        PRE(inside ? v21_ended() : v21_ended_all());
        if (!inside)
            v21_wr(ROUTE(EDGE), 0);
        v21_wr(GD(ISPENDR) + 4U, LINE(EDGE));
        a_while();
    }
    steal_end(false, inside ? "routed back in the handler, ISPENDR" : "routed back after the handler, ISPENDR");
}
static void case_steal_route(void) { steal_route(false); }
static void case_steal_inside(void) { steal_route(true); }
static void case_steal_ppi(void)
{
    steal_start(NPL, TD_MASKED);
    PRE(!hw[2].en27 && (R(2, CNTV_CTL) & 3U) == 1U);
    for (u32 n = 0; n < ROUNDS; n++) {
        v21_wr(BOARD_GIC_RDIST_BASE + VGICR_SGI_OFFSET + VGICR_ISENABLER0, 1U << T27);
        a_while();
    }
    steal_end(true, "ISENABLER0 of a sibling's PPI 27");
}

/* vCPU 2.1's ICPENDR of a level line, or its reroute of an edge to vCPU 2.0,
 * stops after k of its steps, vCPU 2.0 is switched in, the write ends: the
 * line, still high, or the device's next edge reaches vCPU 2.0. */
static void hold_across(u32 i)
{
    u32 k, crossed = 0;

    steal_start(i, TD_HOLD);
    for (k = 1; k < 400U; k++) {
        quanta(10, v3_in_guest);
        PRE(v3_in_guest());
        todo[SV(V2)] = TD_HOLD;
        if (LEVEL(i)) {
            pl[i].line = true;
            a_while();
        } else {
            v21_wr(ROUTE(i), 1);
        }
        wr_at = LEVEL(i) ? GD(ICPENDR) + 4U : ROUTE(i);
        wr_val = LEVEL(i) ? LINE(i) : 0U;
        todo[SV(V21)] = TD_WR;
        crossing = true;
        steps_of(3, k, v21_wrote);
        if (v21_wrote())
            break;
        quanta(10, v2_in_guest);
        crossed += v2_in_guest();
        run(3, v21_wrote);
        crossing = false;
        PRE(v21_wrote());
        if (!LEVEL(i))
            edge();
        todo[SV(V2)] = TD_RUN;
        run(2, line_taken);
        CK(59, line_taken(), "SPI %u, %s %u steps before " VN " is switched in, never reaches it: %s", PLID(i),
           LEVEL(i) ? "cleared by a sibling" : "rerouted", k, VA(V2), pl[i].en ? "enabled" : "disabled");
    }
    PRE(k < 400U && crossed > 5U);
}
static void case_hold_switch_in(void) { hold_across(0); }
static void case_hold_route_in(void) { hold_across(EDGE); }

/* The line is routed to vCPU 2.0 while that does not run. Whatever becomes of
 * vCPU 2.0, the device's next edge reaches whoever has the line then. */
static bool vm3_has(void) { return pl[line].avail[3] == 0U && line_taken() && line_quiet(); }
static void held(enum todo t2, bool (*c)(void))
{
    steal_start(EDGE, TD_HOLD);
    v21_wr(ROUTE(EDGE), 1);
    todo[SV(V2)] = t2;
    quanta(10, c);
    run(2, v3_in_guest);
    PRE(c() && v3_in_guest());
    v21_wr(ROUTE(EDGE), 0);
}
static void held_edge(const char *how)
{
    edge();
    quanta(10, line_taken);
    CK(59, line_taken(), "an edge of SPI %u is lost: " VN " %s with the line routed to it while switched out",
       PLID(EDGE), VA(V2), how);
}
static bool v2_queued(void) { return V2->state == VCPU_RUNNABLE; }
static void case_hold_asleep(void)
{
    held(TD_IDLE, v2_blocked);
    quanta(10, v2_blocked);                 /* woken by the reroute or not */
    PRE(v2_blocked());
    held_edge("slept");
}
static void case_hold_off(void)
{
    held(TD_OFF, v2_off);
    vm2_wr(GD(ISPENDR) + 4U, LINE(EDGE));
    a_while();
    CK(60, stolen[0] <= 2U, "%u interrupts for an OFF vCPU", stolen[0]);
    quanta(2, never);
    PRE(v2_off() && v3_in_guest());
    cpu_on_0 = true;
    todo[SV(V21)] = TD_CPU_ON;
    run(3, never);
    cpu_on_0 = false;
    quanta(10, v2_line_quiet);
    CK(59, v2_line_quiet(), "SPI %u never gets to rest at " VN ", ON again", PLID(EDGE), VA(V2));
    held_edge("was OFF");
}
static void pause_vm2(void)
{
    PRE(sched_vm_pause(&vm[2]) == 0);
    run(3, never);
    run(2, v2_quiesced);
    PRE(v2_quiesced());
}
static void case_hold_paused(void)
{
    held(TD_HOLD, v2_queued);
    pause_vm2();
    quanta(2, never);
    PRE(sched_vm_resume(&vm[2]) == 0);
    todo[SV(V2)] = TD_RUN;
    held_edge("was paused");
}
static void case_hold_reset(void)
{
    held(TD_HOLD, v2_queued);
    pause_vm2();
    PRE(vm_reset(&vm[2]) == VM_LC_OK && sched_vm_start(&vm[2]) == VM_LC_OK);
    todo[SV(V2)] = TD_RUN;
    quanta(10, v2_up);
    PRE(v2_up());
    held_edge("was reset");
}
/* given to VM3, or VM2 destroyed first: VM2's switch-in, if there is one,
 * leaves the line alone */
static void hold_given(bool destroy)
{
    held(TD_HOLD, v2_queued);
    if (destroy) {
        pause_vm2();
        PRE(vm_destroy(&vm[2]) == VM_LC_OK);
    } else {
        PRE(ptdev_release(&vm[2], PLID(EDGE)) == 0);
        pl[EDGE].vm = 0;
    }
    ptdev_settle(PLID(EDGE));               /* kicks vCPU 2.1 to look */
    run(3, never);
    CK(59, !pl[EDGE].en, "SPI %u, nobody's, is enabled", PLID(EDGE));
    if (!destroy) {
        quanta(10, v2_in_guest);
        PRE(v2_in_guest());
        CK(59, !pl[EDGE].en, "SPI %u, released, is enabled by the switch-in of " VN, PLID(EDGE), VA(V2));
    }
    PRE(ptdev_assign(&vm[3], PLID(EDGE), PLID(EDGE), false) == 0 && pl[EDGE].cpu == 2U);
    pl[EDGE].vm = 3;
    todo[SV(V3)] = TD_RUN;
    edge();
    quanta(10, vm3_has);
    CK(59, vm3_has(), "an edge of SPI %u, given to VM3 while routed to " VN ", switched out, never reaches it",
       PLID(EDGE), VA(V2));
}
static void case_hold_released(void) { hold_given(false); }
static void case_hold_destroyed(void) { hold_given(true); }

/* vCPU 2.0 sleeps with its CNTP set, PPI 30 disabled; a sibling enables it:
 * the WFI ends when the timer is due. */
static bool v2_cntp_due(void) { return todo[SV(V2)] == TD_HOLD; }
static void case_cntp_late(void)
{
    steal_start(NPL, TD_HOLD);
    todo[SV(V2)] = TD_CNTP;
    quanta(10, v2_blocked);
    run(2, v3_in_guest);
    PRE(v2_blocked() && v3_in_guest());
    v21_wr(BOARD_GIC_RDIST_BASE + VGICR_SGI_OFFSET + VGICR_ISENABLER0, 1U << 30);
    quanta(20, v2_cntp_due);
    CK(41, v2_cntp_due(), VN " sleeps past its CNTP, PPI 30 enabled by a sibling after its WFI", VA(V2));
}

/* ---- a real-time vCPU's EL1 physical timer. VM2 has pCPU2 to itself (and
 * pCPU3 for vCPU 2.1): its WFI does not trap, so only the physical PPI 30
 * ends it, enabled as the guest's own ISENABLER0 says. ---- */
#define GR(r) (BOARD_GIC_RDIST_BASE + VGICR_SGI_OFFSET + VGICR_##r)     /* of its vCPU 0 */
#define B30   (1U << T30)
static bool v2_got30(void) { return got30[SV(V2)] != 0U; }
static bool v2_wrote(void) { return todo[SV(V2)] == TD_HOLD; }
static bool v3_wrote(void) { return todo[SV(V3)] == TD_HOLD; }
static bool v2_listed30(void)
{
    for (u32 i = 1; i < 4U; i++)
        if ((hw[2].sr[R_LR0 + i] >> 62) == 1U && (hw[2].sr[R_LR0 + i] & ICH_LR_VINTID_MASK) == T30)
            return v2_in_guest();
    return false;
}
/* Back in its guest, to do what the case says next: an SPI of its own ends
 * its WFI, which traps too if the pCPU had work of its own. */
static void rouse(void)
{
    todo[SV(V2)] = TD_HOLD;
    if (hw[2].asleep)
        pulse(&vm[2], SPI(&vm[2]));
    run(2, v2_in_guest);
    PRE(v2_in_guest());
}
static void v2_wr(u64 at, u32 val)
{
    rouse();
    wr_at = at;
    wr_val = val;
    todo[SV(V2)] = TD_WR;
    run(2, v2_wrote);
    PRE(v2_wrote());
}
static void cntp(u64 ctl, u64 in)           /* its guest's own, untrapped */
{
    rouse();
    R(2, CNTP_CVAL) = now + in;
    R(2, CNTP_CTL) = ctl;
}
#define SOON 1000000U
static void to_wfi(void)                    /* it takes what there is, and sleeps */
{
    todo[SV(V2)] = TD_IDLE;
    run(2, never);
    CK(45, hw[2].asleep, VN " finds no rest: %u CNTP interrupts", VA(V2), got30[SV(V2)]);
}
/* n CNTP interrupts since the count began, each ended, none on its way */
static void had30(u32 n, const char *when)
{
    to_wfi();
    CK(41, got30[SV(V2)] == n, VN ", CNTP %s: %u interrupts, not %u", VA(V2), when, got30[SV(V2)], n);
    CK(41, !hw[2].act30 && !waits(V2), VN ", CNTP %s: PPI 30 is left %s", VA(V2), when,
       hw[2].act30 ? "Active" : "waiting");
    got30[SV(V2)] = 0;
}
static void takes30(const char *when)       /* asleep before, one interrupt at the time set */
{
    cntp(1, SOON);
    got30[SV(V2)] = 0;
    to_wfi();
    PRE(!v2_got30() && now < R(2, CNTP_CVAL));
    now = R(2, CNTP_CVAL);
    had30(1, when);
}
static bool rt_pmu;
static void start_rt(u32 n)
{
    PRE(vm_create(&vm[2], &vm_configs[2]) == VM_LC_OK &&
        vm_set_affinity(&vm[2], (u8[VCPUS_PER_VM]){ 2, 3, 3, 3 }, n, true, rt_pmu, false) == VM_LC_OK &&
        sched_vm_start(&vm[2]) == VM_LC_OK);
    run(2, v2_up);
    PRE(v2_up());
    if (n > 1U) {
        second_on();
        todo[SV(V21)] = TD_HOLD;
    }
}
static void start_rt30(u32 n)
{
    start_rt(n);
    v2_wr(GR(ISENABLER0), B30);
}
/* due with its interrupts masked: in a list register, not taken */
static void listed30(void)
{
    cntp(1, 0);
    got30[SV(V2)] = 0;
    run(2, v2_listed30);
    CK(41, v2_listed30(), VN ", its CNTP due, has no PPI 30 listed", VA(V2));
}
static void in_handler30(void)
{
    listed30();
    todo[SV(V2)] = TD_RUN;
    run(2, v2_got30);
    PRE(v2_got30() && hw[2].act30);
}
static void rt_pause(void)
{
    PRE(sched_vm_pause(&vm[2]) == 0);
    run(2, v2_quiesced);
    run(3, v2_quiesced);
    PRE(v2_quiesced());
}
static void case_rt_cntp(void)
{
    start_rt30(1);
    takes30("asleep");
    takes30("asleep again");
}
static void case_rt_cntp_level(void)        /* a level: again after the EOI, once each */
{
    start_rt30(1);
    high30 = 3;
    cntp(1, 0);
    had30(4, "left due by three handlers");
    end30 = 3;                              /* a handler that sets IMASK */
    takes30("masked by its handler");
    cntp(3, 0);
    had30(0, "due with IMASK set");
    cntp(1, 0);
    had30(1, "due, IMASK cleared");
}
static void case_rt_cntp_off(void)          /* gone while disabled: not taken later */
{
    start_rt30(1);
    v2_wr(GR(ICENABLER0), B30);
    cntp(1, 0);
    had30(0, "due, PPI 30 disabled");
    cntp(0, 0);
    v2_wr(GR(ISENABLER0), B30);
    had30(0, "gone while PPI 30 was disabled");
    takes30("once PPI 30 is enabled again");
}
/* The guest takes back what is listed: as a GIC may, it still gets one, or
 * none; the next one comes. By ICPENDR0 none, or one more if still due. */
static void case_rt_cntp_disarmed(void)
{
    start_rt30(1);
    for (u32 ctl = 0; ctl < 4U; ctl += 3U) {
        listed30();
        R(2, CNTP_CTL) = ctl;
        to_wfi();
        CK(41, got30[SV(V2)] <= 1U, VN ": %u interrupts of a CNTP disarmed", VA(V2), got30[SV(V2)]);
        takes30("after one disarmed while listed");
    }
    listed30();
    R(2, CNTP_CTL) = 0;
    v2_wr(GR(ICPENDR0), B30);
    had30(0, "disarmed, ICPENDR0");
    listed30();
    v2_wr(GR(ICPENDR0), B30);
    had30(1, "still due after ICPENDR0");
    in_handler30();
    v2_wr(GR(ICACTIVER0), B30);
    mv[SV(V2)].act = 0;
    got30[SV(V2)] = 0;
    takes30("after ICACTIVER0 in its handler");
}
/* With PPI 27, the PMU's and five SPIs: more than the list holds. PPI 30 at
 * each place among them, the first to come (evicted) or the last. */
static void case_rt_cntp_full(void)
{
    const u32 spi = SPI(&vm[2]);
    const u16 other[] = { BOARD_PMU_IRQ, (u16)(spi + 4U), (u16)spi, T27, (u16)(spi + 3U), (u16)(spi + 1U),
                          (u16)(spi + 2U) };
    const u32 n = sizeof(other) / sizeof(other[0]);
    u32 pr[128 / 4] = { 0 };

    start_pmu();
    v2_wr(GR(ISENABLER0), B30);
    for (u32 i = 0; i < n; i++)
        pr[other[i] / 4U] |= (0x20U + 0x10U * i) << (8U * (other[i] % 4U));
    for (u32 k = 0; k < 2U * (n + 1U); k++) {
        const u32 at = k / 2U, p30 = pr[T30 / 4U] | (0x18U + 0x10U * at) << (8U * (T30 % 4U));

        for (u32 w = 0; w < sizeof(pr) / sizeof(pr[0]); w++)
            if (pr[w] != 0U || w == T30 / 4U)
                v2_wr(w < 8U ? GR(IPRIORITYR_BASE) + 4U * w : BOARD_GIC_DIST_BASE + VGICD_IPRIORITYR_BASE + 4U * w,
                      w == T30 / 4U ? p30 : pr[w]);
        got30[SV(V2)] = firsts = 0;
        if (k % 2U == 0U)
            listed30();
        for (u32 i = 0; i < 5U; i++)
            pulse(&vm[2], spi + i);
        hw[2].ovf23 = true;
        R(2, CNTV_CVAL) = now;
        R(2, CNTV_CTL) = 1;
        mv[SV(V2)].armed = true;
        steps_of(2, 2000, never);
        PRE(waits(V2));
        if (k % 2U != 0U)
            cntp(1, 0);
        steps_of(2, 2000, never);
        had30(1, "with a full list");
        CK(41, firsts == n + 1U, VN " takes %u different interrupts, not %u", VA(V2), firsts, n + 1U);
        for (u32 i = 0; i <= n; i++) {
            u32 id = i == at ? T30 : other[i - (i > at)];

            CK(41, first[i] == id, VN ", PPI 30 number %u of %u by priority: takes %u in place of %u", VA(V2), at,
               n + 1U, first[i], id);
        }
        takes30("after a full list");
    }
}
static void case_rt_cntp_paused(void)
{
    start_rt30(1);
    cntp(1, SOON);
    to_wfi();
    rt_pause();
    now += 2U * SOON;
    run(2, never);
    PRE(hw[2].asleep && !v2_got30() && sched_vm_resume(&vm[2]) == 0);
    rt_pause();                             /* again, before it was back in its guest or just after */
    PRE(!v2_got30() && sched_vm_resume(&vm[2]) == 0);
    had30(1, "due in a pause");
    takes30("after the pause");
    listed30();
    rt_pause();
    run(2, never);
    PRE(sched_vm_resume(&vm[2]) == 0);
    had30(1, "listed before a pause");
    in_handler30();
    rt_pause();
    run(2, never);
    PRE(sched_vm_resume(&vm[2]) == 0);
    had30(1, "in its handler at a pause");
    takes30("after a pause in its handler");
}
/* asleep in EL2, its VM paused: a resume does not wake it, the timer must */
static void case_rt_cntp_suspended(void)
{
    start_rt30(1);
    for (u32 i = 0; i < 3U; i++) {
        cntp(1, SOON);
        got30[SV(V2)] = 0;
        todo[SV(V2)] = TD_SUSPEND;
        run(2, v2_blocked);
        PRE(v2_blocked());
        if (i != 0U)
            rt_pause();
        run(2, never);
        PRE(i != 2U || sched_vm_resume(&vm[2]) == 0);
        PRE(v2_blocked() && hw[2].asleep);
        now += 2U * SOON;
        run(2, never);
        PRE(i != 1U || sched_vm_resume(&vm[2]) == 0);
        had30(1, i == 0U ? "due in CPU_SUSPEND" : i == 1U ? "due in CPU_SUSPEND and a pause" :
                 "due in CPU_SUSPEND after a pause");
    }
}
/* due while still in Group 0, which holds it back; then made Group 1, by itself
 * or by a sibling while it sleeps */
static void rt_grouped(u32 ppi, bool sibling)
{
    const u32 *n = ppi == T30 ? &got30[SV(V2)] : &got23[SV(V2)];

    rt_pmu = ppi == BOARD_PMU_IRQ;
    start_rt(sibling ? 2 : 1);
    v2_wr(GR(IGROUPR0), ~(1U << ppi));
    v2_wr(GR(ISENABLER0), 1U << ppi);
    if (ppi == T30)
        cntp(1, 0);
    else
        hw[2].ovf23 = true;
    got30[SV(V2)] = got23[SV(V2)] = 0;
    to_wfi();
    PRE(*n == 0U && (V2->arch.spi_pend[0] & (1ULL << ppi)) != 0ULL);
    if (sibling)
        v21_wr(GR(IGROUPR0), ~0U);
    else
        v2_wr(GR(IGROUPR0), ~0U);
    to_wfi();
    CK(41, *n == 1U && (ppi == T30 ? !hw[2].act30 : !hw[2].act23), VN ", PPI %u due in Group 0, made Group 1: %u interrupts%s",
       VA(V2), ppi, *n, hw[2].act30 || hw[2].act23 ? ", left Active" : "");
}
static void case_rt_cntp_group(void) { rt_grouped(T30, false); }
static void case_rt_cntp_group_sib(void) { rt_grouped(T30, true); }
static void case_rt_pmu_group(void) { rt_grouped(BOARD_PMU_IRQ, true); }
/* pended by hand, its timer off: only PPI 30's handler can wake it */
static void case_rt_cntp_hand(void)
{
    start_rt30(1);
    got30[SV(V2)] = 0;
    todo[SV(V2)] = TD_SUSPEND;
    run(2, v2_blocked);
    PRE(v2_blocked());
    rt_pause();
    hw[2].pend30 = true;
    run(2, never);
    PRE(sched_vm_resume(&vm[2]) == 0);
    had30(1, "pended by hand in a pause, CPU_SUSPEND");
}
/* due at each step of the pCPU's way into a pause, or out of one */
static void case_rt_cntp_pause_race(void)
{
    start_rt30(1);
    for (u32 out = 0; out < 2U; out++) {
        bool past = false;

        for (u32 n = 1; !past; n++) {
            PRE(n < 1000U);
            cntp(1, SOON);
            to_wfi();
            if (out != 0U) {
                rt_pause();
                run(2, never);
                PRE(sched_vm_resume(&vm[2]) == 0);
            } else {
                PRE(sched_vm_pause(&vm[2]) == 0);
            }
            crossing = true;                /* it may hold a lock */
            steps_of(2, n, never);
            past = hw[2].asleep;
            now += 2U * SOON;
            if (out == 0U) {
                run(2, v2_quiesced);
                PRE(v2_quiesced() && sched_vm_resume(&vm[2]) == 0);
            }
            crossing = false;
            had30(1, out != 0U ? "due in a switch-in" : "due while the pause is confirmed");
        }
    }
}
static bool v21_ran(void) { return in_guest(3, V21) && todo[SV(V21)] == TD_RUN; }
static void to_off(void)
{
    run(2, v2_off);
    run(2, never);
    PRE(v2_off() && hw[2].asleep);
}
static void on_again(void)                  /* by vCPU 2.1; pCPU2 has not looked yet */
{
    cpu_on_0 = true;
    todo[SV(V21)] = TD_CPU_ON;
    run(3, v21_ran);
    cpu_on_0 = false;
    PRE(v21_ran() && V2->state == VCPU_ON_PENDING);
    todo[SV(V21)] = TD_HOLD;
}
static void case_rt_cntp_cpu_off(void)      /* its timer, left on, comes due while it is OFF */
{
    start_rt30(2);
    for (u32 in = 0; in < 2U; in++) {       /* in the handler of one, or not */
        if (in != 0U)
            in_handler30();
        else
            rouse();
        todo[SV(V2)] = TD_OFF_NOW;
        to_off();
        R(2, CNTP_CVAL) = now;
        R(2, CNTP_CTL) = 1;
        run(2, never);                      /* a storm fails check 39 */
        PRE(hw[2].asleep);
        on_again();
        got30[SV(V2)] = 0;
        run(2, v2_up);
        PRE(v2_up());
        had30(0, "of its last life");
        takes30("after a CPU_OFF");
    }
}
/* its CNTP was on when it was last switched out: a CPU_ON finds it off (enter) */
static void case_rt_cntp_cpu_on(void)
{
    start_rt(2);
    cntp(3, SOON);
    rt_pause();
    PRE(V2->arch.cntp_ctl == 3U && V2->arch.cntp_cval != 0U && sched_vm_resume(&vm[2]) == 0);
    run(2, v2_in_guest);
    todo[SV(V2)] = TD_OFF_NOW;
    to_off();
    on_again();
    run(2, v2_up);
    PRE(v2_up());
}
static void case_rt_cntp_reset(void)
{
    start_rt30(1);
    in_handler30();
    rt_pause();
    R(2, CNTP_CTL) = 1;                     /* due all the time */
    PRE(vm_reset(&vm[2]) == VM_LC_OK);
    run(2, never);
    PRE(hw[2].asleep && sched_vm_start(&vm[2]) == VM_LC_OK);
    got30[SV(V2)] = 0;
    run(2, v2_up);
    PRE(v2_up());
    cntp(1, 0);
    had30(0, "due after a reset, PPI 30 not enabled yet");
    cntp(0, 0);
    v2_wr(GR(ISENABLER0), B30);
    had30(0, "of its last boot");
    takes30("after a reset in its handler");
}
static void v3_enables30(void)
{
    wr_at = GR(ISENABLER0);
    wr_val = B30;
    todo[SV(V3)] = TD_WR;
    run(2, v3_wrote);
    PRE(v3_wrote());
}
/* VM2 destroyed with PPI 30 Active, or only enabled; then VM3, not
 * real-time, its own CNTP due, and VM2 once more */
static void rt_cntp_next(bool active)
{
    start_rt30(1);
    if (active)
        in_handler30();
    else
        takes30("asleep");
    rt_pause();
    PRE(vm_destroy(&vm[2]) == VM_LC_OK);
    start_on(&vm[3], 2);
    run(2, v3_up);
    PRE(v3_up());
    v3_enables30();
    R(2, CNTP_CVAL) = now;
    R(2, CNTP_CTL) = 1;
    acks = 0;
    steps_of(2, 2000, never);
    todo[SV(V3)] = TD_RUN;
    steps_of(2, 2000, never);
    CK(44, got30[SV(V3)] == 0U && !waits(V3), VN ", not real-time, gets a CNTP interrupt", VA(V3));
    CK(60, acks <= 1U, "%u interrupts of a PPI 30 nobody on pCPU2 owns", acks);
    bool en = hw[2].en30;

    hw[2].en30 = false;
    v3_enables30();
    CK(60, !hw[2].en30, VN ", not real-time, enables the physical PPI 30", VA(V3));
    hw[2].en30 = en;
    PRE(sched_vm_pause(&vm[3]) == 0);
    run(2, never);
    PRE(quiesced(&vm[3]) && vm_destroy(&vm[3]) == VM_LC_OK);
    start_rt30(1);
    got30[SV(V2)] = 0;
    had30(0, "of the pCPU's last VMs");
    takes30("after them");
}
static void case_rt_cntp_next(void) { rt_cntp_next(true); }
static void case_rt_cntp_left(void) { rt_cntp_next(false); }
/* asleep in a WFI EL2 does not see: a sibling enables or disables PPI 30 */
static void case_rt_cntp_asleep(void)
{
    start_rt(2);
    cntp(1, SOON);
    to_wfi();
    now += 2U * SOON;
    had30(0, "due, PPI 30 never enabled");
    v21_wr(GR(ISENABLER0), B30);
    had30(1, "due, PPI 30 enabled by a sibling");
    cntp(1, SOON);
    to_wfi();
    v21_wr(GR(ICENABLER0), B30);
    now += 2U * SOON;
    had30(0, "due, PPI 30 disabled by a sibling");
    R(2, CNTP_CTL) = 0;
    v21_wr(GR(ISENABLER0), B30);
    had30(0, "gone, PPI 30 enabled again by a sibling");
    takes30("after that");
}
/* A sibling's write at each step of pCPU2's way through a switch-in, a
 * CPU_ON, or vCPU 2.0's own write of the opposite: the physical enable ends
 * up as the frame says. */
static bool v2_left(void) { return !v2_in_guest(); }
enum way { RESUME, LOAD, OWN };
static void follows(enum way way, bool on)
{
    static const char *const name[] = { "a switch-in", "a CPU_ON", "its own write" };
    const u64 set = GR(ISENABLER0), clr = GR(ICENABLER0);
    u32 n;
    bool past = false;

    for (n = 1; !past; n++) {
        PRE(n < 1000U);
        if (way == LOAD) {
            todo[SV(V2)] = TD_OFF;
            to_off();
        }
        v21_wr(on ? clr : set, B30);
        if (way == RESUME) {
            rt_pause();
            PRE(sched_vm_resume(&vm[2]) == 0);
            run(3, v21_on3);
            PRE(v21_on3());
        } else if (way == LOAD) {
            on_again();
        } else {
            wr_at = on ? clr : set;
            wr_val = B30;
            todo[SV(V2)] = TD_WR;
            run(2, v2_left);                /* it has read wr_at */
        }
        crossing = true;
        steps_of(2, n, way == OWN ? v2_wrote : v2_in_guest);
        past = way == OWN ? v2_wrote() : v2_in_guest();
        v21_wr(on ? set : clr, B30);
        run(2, way == OWN ? v2_wrote : v2_up);
        crossing = false;
        PRE(v2_up());
        todo[SV(V2)] = TD_HOLD;
        CK(41, hw[2].en30 == ((vm[2].arch.vgicr[0].isenabler0 & B30) != 0U),
           "PPI 30 of " VN " %s by a sibling %u steps into %s: the physical one is %s, the frame's is not", VA(V2),
           on ? "enabled" : "disabled", n, name[way], hw[2].en30 ? "enabled" : "disabled");
    }
    PRE(n > 5U);
}
static void case_rt_cntp_resume(void) { start_rt(2); follows(RESUME, true); follows(RESUME, false); }
static void case_rt_cntp_load(void) { start_rt(2); follows(LOAD, true); }
static void case_rt_cntp_own(void) { start_rt(2); follows(OWN, true); follows(OWN, false); }
/* Taken by EL2, and at each step of that disabled by a sibling, then enabled
 * again: one interrupt, neither lost nor doubled, or, disarmed meanwhile, at
 * the most one. */
static void case_rt_cntp_take_race(void)
{
    start_rt30(2);
    for (u32 gone = 0; gone < 2U; gone++) {
        bool past = false;

        for (u32 n = 0; !past; n++) {
            PRE(n < 1000U);
            cntp(1, SOON);
            got30[SV(V2)] = 0;
            to_wfi();
            now += 2U * SOON;
            crossing = true;
            steps_of(2, n, v2_got30);
            past = v2_got30();
            v21_wr(GR(ICENABLER0), B30);
            steps_of(2, 200, never);
            if (gone != 0U && !v2_got30())
                R(2, CNTP_CTL) = 0;
            v21_wr(GR(ISENABLER0), B30);
            crossing = false;
            to_wfi();
            CK(41, got30[SV(V2)] == 1U || (gone != 0U && got30[SV(V2)] == 0U),
               VN ": %u CNTP interrupts, PPI 30 off and on by a sibling %u steps into its delivery%s", VA(V2),
               got30[SV(V2)], n, gone != 0U ? ", disarmed" : "");
            takes30("after that");
        }
    }
}

/* ---- a passed-through function's MSIs. VM3's vCPU runs on pCPU2, whose
 * vCPU 2.0 the function's vector 0 (LPI n = FN0, event 0) goes to. Each MSI
 * EL2 takes meanwhile is VM3's time: one for each time VM2 leaves the pCPU,
 * whatever vCPU 2.1 does on pCPU3; and no edge is lost. ---- */
#define FN0     NEMU
#define CWR     (BOARD_GIC_ITS_BASE + 0x88U)
static u32 fn_cpu(void)
{
    u32 k = ev_slot(DEV_PT, 0);

    PRE(k < PTDEV_MSI_MAX);
    return sl[k].cpu;
}
static void fn_msi(void)                    /* the device sends it */
{
    if (ev_slot(DEV_PT, 0) == PTDEV_MSI_MAX)
        return;                             /* off right now: nowhere to go */
    lp[fn.vm][FN0].avail++;
    lp[fn.vm][FN0].owed = lp[fn.vm][FN0].map;
    fn_send(0);
}
static bool fn_taken(void) { return !lp[fn.vm][FN0].owed; }
static bool fn_all_taken(void) { return fn_taken() && lp[2][FN0 + 1U].owed == 0U; }
static void fn_set(struct vm *m, u32 ev)
{
    u64 pa;
    u32 pd;

    PRE(ptdev_msi_set(m, DEV_PT, ev, DOORBELL, ev, &pa, &pd) >= 0);
}
static void fn_give(struct vm *m)
{
    fn.vm = m->id;
    fn_set(m, 0);
}
static void fn_ev(u32 op, u64 d1, u64 d2) { it_ok(&vm[2], op, DEV_PT, d1, d2); }
static void fn_discard(void)
{
    fn_ev(DISCARD, 0, 0);
    lp[2][FN0].map = lp[2][FN0].owed = false;
}
static void fn_prop(bool on, u32 inv)       /* the guest's own mask */
{
    set_prop(&vm[2], FN0, on, 0xA0U);
    if (inv == INV)
        fn_ev(INV, 0, 0);
    else
        it_ok(&vm[2], INVALL, 0, 0, 0);
    lp[2][FN0].en = on;
    lp[2][FN0].off = !on;
}
static void sleep_v2(void)                  /* with VM3 in its guest after it */
{
    todo[SV(V2)] = TD_IDLE;
    quanta(10, v2_blocked);
    quanta(10, v3_in_guest);
    a_while();
    PRE(v3_in_guest() && v2_blocked());
}
static void v3_slice(void)                  /* vCPU 2.0 has had the pCPU; the start of VM3's slice */
{
    quanta(10, v2_in_guest);
    PRE(v2_in_guest());
    quanta(10, v3_in_guest);
    a_while();
    PRE(v3_in_guest());
    lpi_stolen = 0;
}
static void fn_start(void)
{
    steal_start(NPL, TD_HOLD);
    fn_give(&vm[2]);
    its_coll(V21);
    PRE(fn_cpu() == 2U && lp[2][FN0].map);
    v3_slice();
}
/* the next one, vCPU 2.0 in its guest, and one while it is switched out */
static void fn_reaches(const char *how)
{
    todo[SV(V2)] = TD_RUN;
    quanta(10, v2_in_guest);
    quanta(4, fn_taken);
    CK(58, fn_taken(), "%s: the MSIs never reach " VN, how, VA(V2));
    v3_slice();
    quanta(10, v2_in_guest);
    fn_msi();
    run(2, fn_taken);
    CK(58, fn_taken(), "%s: the next MSI never reaches " VN ", which runs", how, VA(V2));
    quanta(10, v3_in_guest);
    fn_msi();
    quanta(4, fn_taken);
    CK(58, fn_taken(), "%s: the next MSI never reaches " VN ", switched out", how, VA(V2));
}
enum { S_PLAIN, S_UNMAPPED, S_MOVI, S_FN, S_ASLEEP, S_INV, S_MAPTI, S_MAPC };
static void msi_steal(u32 kind)
{
    static const char *const how[] = { "MSIs", "MSIs, the event unmapped", "MSIs, MOVI away and back",
        "MSIs, MSI off and on", "MSIs of a vCPU asleep, the LPI disabled", "MSIs, INV and INVALL",
        "MSIs, DISCARD and MAPTI", "MSIs, MAPC" };

    fn_start();
    if (kind == S_UNMAPPED)
        fn_discard();
    if (kind == S_ASLEEP) {
        fn_prop(false, INV);
        sleep_v2();
    }
    lpi_stolen = 0;
    for (u32 n = 0; n < ROUNDS; n++) {
        if (kind == S_MOVI) {
            fn_ev(MOVI, 0, 1);
            fn_ev(MOVI, 0, 0);
        } else if (kind == S_FN) {
            ptdev_msi_clear(&vm[2], DEV_PT, 0);
            fn_set(&vm[2], 0);
        } else if (kind == S_INV) {
            fn_prop(n % 4U < 2U, n % 2U != 0U ? INVALL : INV);
        } else if (kind == S_MAPTI) {
            fn_discard();
            it_map(&vm[2], FN0, 0);
        } else if (kind == S_MAPC) {
            it_ok(&vm[2], MAPC, 0, 0, VALID);
        }
        fn_msi();
        a_while();
        PRE(kind == S_ASLEEP || v3_in_guest());
    }
    CK(60, lpi_stolen <= 2U, "%s: " VN " loses the time of %u LPIs in %u rounds", how[kind], VA(V3), lpi_stolen, ROUNDS);
    if (kind == S_UNMAPPED)
        it_map(&vm[2], FN0, 0);
    if (kind == S_ASLEEP || kind == S_INV)
        fn_prop(true, INV);
    fn_reaches(how[kind]);
}
static void case_msi_plain(void) { msi_steal(S_PLAIN); }
static void case_msi_unmapped(void) { msi_steal(S_UNMAPPED); }
static void case_msi_movi(void) { msi_steal(S_MOVI); }
static void case_msi_off_on(void) { msi_steal(S_FN); }
static void case_msi_asleep(void) { msi_steal(S_ASLEEP); }
static void case_msi_inv(void) { msi_steal(S_INV); }
static void case_msi_mapti(void) { msi_steal(S_MAPTI); }
static void case_msi_mapc(void) { msi_steal(S_MAPC); }

/* vCPU 2.1 brings the vector back to vCPU 2.0 and stops after k of its steps:
 * a MOVI, MSI off and on, or a DISCARD and a MAPTI. */
enum { X_MOVI, X_FN, X_MAPTI, X_NR };
static const char *const x_name[X_NR] = { "a MOVI", "MSI off and on", "DISCARD, MAPTI" };
static bool v21_done(void) { return in_guest(3, V21) && todo[SV(V21)] == TD_HOLD; }
static void x_away(u32 how)
{
    if (how == X_FN)
        return;
    fn_ev(MOVI, 0, 1);
    lp[2][FN0].col = 1;
    steps_of(3, 100, never);                /* one that was pending goes to vCPU 2.1 */
    run(3, v21_done);
    PRE(fn_cpu() == 3U && v21_done());
}
static void x_back(u32 how)
{
    u64 at = vm[2].arch.its.cwriter;

    if (how == X_FN) {
        todo[SV(V21)] = TD_FN;
        return;
    }
    if (how == X_MOVI) {
        at = it_put(&vm[2], at, MOVI | (u64)DEV_PT << 32, 0, 0);
    } else {
        at = it_put(&vm[2], at, DISCARD | (u64)DEV_PT << 32, 0, 0);
        at = it_put(&vm[2], at, MAPTI | (u64)DEV_PT << 32, (u64)LPI(FN0) << 32, 0);
    }
    lp[2][FN0].col = 0;
    wr_at = CWR;
    wr_val = (u32)at;
    todo[SV(V21)] = TD_WR;
}
/* The device sends one right there, four times in one slice of VM3. */
static void msi_steal_at(u32 how)
{
    bool over = false;

    fn_start();
    crossing = true;
    for (u32 k = 1; !over; k++) {
        v3_slice();
        fn_msi();                           /* the one it may cost */
        a_while();
        for (u32 n = 0; n < 4U; n++) {
            x_away(how);
            x_back(how);
            steps_of(3, k, v21_done);
            over = v21_done();
            fn_msi();
            a_while();
            run(3, v21_done);
            PRE(v21_done());
            a_while();
        }
        PRE(v3_in_guest() && fn_cpu() == 2U);
        CK(60, lpi_stolen <= 2U, "%s by a sibling, an MSI after %u of its steps: " VN " loses the time of %u LPIs in 4 rounds",
           x_name[how], k, VA(V3), lpi_stolen);
        fn_msi();
        PRE(k < 2000U);
    }
    fn_reaches(x_name[how]);
}
static void case_msi_at_movi(void) { msi_steal_at(X_MOVI); }
static void case_msi_at_off_on(void) { msi_steal_at(X_FN); }
static void case_msi_at_mapti(void) { msi_steal_at(X_MAPTI); }

/* vCPU 2.0 is switched in right there: the vector ends enabled, and the
 * device's next MSI arrives without another switch. */
static void msi_switch_in(u32 how)
{
    u32 crossed = 0;
    bool over = false;

    fn_start();
    crossing = true;
    for (u32 k = 1; !over; k++) {
        todo[SV(V2)] = TD_RUN;
        v3_slice();
        todo[SV(V2)] = TD_HOLD;
        fn_msi();
        a_while();
        x_away(how);
        x_back(how);
        steps_of(3, k, v21_done);
        over = v21_done();
        quanta(10, v2_in_guest);
        crossed += v2_in_guest() && !v21_done();
        run(3, v21_done);
        quanta(1, v2_in_guest);
        PRE(v21_done() && v2_in_guest());
        fn_msi();
        todo[SV(V2)] = TD_RUN;
        run(2, fn_taken);
        CK(58, fn_taken(), "%s by a sibling, " VN " switched in after %u of its steps: the next MSI never reaches it",
           x_name[how], VA(V2), k);
        PRE(k < 2000U);
    }
    PRE(crossed > 5U);
}
static void case_msi_in_movi(void) { msi_switch_in(X_MOVI); }
static void case_msi_in_off_on(void) { msi_switch_in(X_FN); }
static void case_msi_in_mapti(void) { msi_switch_in(X_MAPTI); }

/* The other way round: pCPU2, VM3 on it, stops after k steps of taking the
 * MSI, and vCPU 2.1 moves the vector away, back, or off and on meanwhile.
 * And two siblings at once: pCPU0 moves it for the second. */
static void msi_taken_across(u32 how, bool away, bool two)
{
    bool over = false;

    fn_start();
    crossing = true;
    for (u32 k = 1; !over; k++) {
        todo[SV(V2)] = todo[SV(V21)] = TD_RUN;
        quanta(4, fn_taken);
        todo[SV(V21)] = TD_HOLD;
        if (fn_cpu() == 3U) {
            fn_ev(MOVI, 0, 0);
            lp[2][FN0].col = 0;
        }
        v3_slice();
        if (two)
            x_away(X_MOVI);
        else
            fn_msi();
        if (two) {                          /* 2.1 back to 2.0, in the middle of it away again */
            x_back(how);
            steps_of(3, k, v21_done);
            over = v21_done();
            fn_ev(MOVI, 0, 1);
            lp[2][FN0].col = 1;
        } else {
            steps_of(2, k, never);
            over = k > 20U && v3_in_guest() && hw[2].rpr == 0U && rdist[2].pend == 0U;
            x_back(how);
            if (away) {
                wr_val = (u32)it_put(&vm[2], vm[2].arch.its.cwriter, MOVI | (u64)DEV_PT << 32, 0, 1);
                lp[2][FN0].col = 1;
            }
        }
        run(3, v21_done);
        run(2, v3_in_guest);
        PRE(v21_done() && v3_in_guest() && fn_cpu() == (away ? 3U : 2U));
        lpi_stolen = 0;
        for (u32 n = 0; n < 4U; n++) {
            fn_msi();
            a_while();
        }
        CK(60, lpi_stolen <= 2U, "%s crosses an MSI at its step %u: " VN " loses the time of %u more", x_name[how], k,
           VA(V3), lpi_stolen);
        todo[SV(V2)] = todo[SV(V21)] = TD_RUN;
        steps_of(3, 400, fn_taken);
        quanta(4, fn_taken);
        CK(58, fn_taken(), "%s crosses an MSI at its step %u: the next never reaches vCPU 2.%u", x_name[how], k, away);
        PRE(k < 2000U);
    }
}
static void case_msi_take_movi(void) { msi_taken_across(X_MOVI, true, false); }
static void case_msi_take_off_on(void) { msi_taken_across(X_FN, false, false); }
static void case_msi_two_movi(void) { msi_taken_across(X_MOVI, true, true); }

/* One MSI at each step of VM2's switch-in and of its switch-out. */
static void case_msi_switch(void)
{
    const u32 stride = (u32)env("LIFE_CROSS", 41);

    fn_start();
    for (u32 in = 0; in < 2U; in++)
        for (u32 k = 1, over = 0; over == 0U; k += stride) {
            todo[SV(V2)] = TD_RUN;
            quanta(10, in != 0U ? v3_in_guest : v2_in_guest);
            if (in != 0U) {                 /* disabled, if it ever is */
                fn_msi();
                a_while();
            }
            now += R(2, CNTFRQ) / 50U;
            steps_of(2, k, in != 0U ? v2_in_guest : v3_in_guest);
            over = in != 0U ? v2_in_guest() : v3_in_guest();
            fn_msi();
            quanta(3, fn_taken);
            CK(58, fn_taken(), "an MSI %u steps into the switch-%s of " VN " is lost", k, in != 0U ? "in" : "out", VA(V2));
            PRE(k < 5000U);
        }
}

/* vCPU 2.0 sleeps; an MSI its guest does not take has the vector disabled. A
 * sibling then makes the event deliverable: the next one wakes vCPU 2.0. */
static void msi_wake(bool cleared)
{
    fn_start();
    if (cleared)
        wr(&vm[2], BOARD_GIC_ITS_BASE, 4, 0);
    else
        fn_discard();
    sleep_v2();
    for (u32 n = 0; n < 3U; n++) {
        fn_msi();
        a_while();
    }
    sleep_v2();
    lp[2][FN0].owed = false;                /* dropped: its guest's tables say so */
    if (cleared)
        wr(&vm[2], BOARD_GIC_ITS_BASE, 4, 1);
    else
        it_map(&vm[2], FN0, 0);
    sleep_v2();
    fn_msi();
    quanta(10, fn_taken);
    CK(58, fn_taken(), "an MSI does not wake " VN ", which slept with the vector disabled: %s", VA(V2),
       cleared ? "the ITS off, on again" : "mapped again");
}
static void case_msi_wake_ctlr(void) { msi_wake(true); }
static void case_msi_wake_map(void) { msi_wake(false); }
/* It sleeps while a sibling binds the vector to it, disabled till it is back:
 * a new one, then one that moves there. */
static void case_msi_wake_bind(void)
{
    fn_start();
    for (u32 n = 0; n < 2U; n++) {
        sleep_v2();
        if (n == 0U) {
            ptdev_msi_clear(&vm[2], DEV_PT, 0);
            fn_set(&vm[2], 0);
        } else {
            fn_ev(MOVI, 0, 1);
            fn_ev(MOVI, 0, 0);
        }
        fn_msi();
        quanta(10, fn_taken);
        CK(58, fn_taken(), "an MSI does not wake " VN ", which slept while the vector was %s", VA(V2),
           n == 0U ? "bound" : "moved to it");
    }
}

/* The second vCPU of the pCPU, the first one OFF. */
static bool v21_blocked2(void) { return v21_blocked() && v3_in_guest(); }
static void case_msi_second(void)
{
    PRE(vm_create(&vm[2], &vm_configs[2]) == VM_LC_OK &&
        vm_set_affinity(&vm[2], (u8[VCPUS_PER_VM]){ 2, 2, 2, 2 }, 2, false, false, false) == VM_LC_OK &&
        sched_vm_start(&vm[2]) == VM_LC_OK);
    run(2, v2_up);
    todo[SV(V2)] = TD_CPU_ON;
    quanta(10, v21_up);
    PRE(v21_up());
    fn_give(&vm[2]);
    its_coll(V21);
    fn_ev(MOVI, 0, 1);
    lp[2][FN0].col = 1;
    todo[SV(V2)] = TD_OFF;
    quanta(10, v2_off);
    start_on(&vm[3], 2);
    quanta(10, v3_up);
    todo[SV(V3)] = TD_HOLD;
    PRE(v2_off() && v3_up());
    fn_discard();
    todo[SV(V21)] = TD_IDLE;
    quanta(10, v21_blocked2);
    PRE(v21_blocked2());
    lpi_stolen = 0;
    for (u32 n = 0; n < ROUNDS; n++) {
        fn_msi();
        a_while();
    }
    CK(60, lpi_stolen <= 2U, "MSIs for the second vCPU of the pCPU: " VN " loses the time of %u LPIs", VA(V3), lpi_stolen);
    quanta(10, v21_blocked2);
    it_map(&vm[2], FN0, 1);
    quanta(10, v21_blocked2);
    PRE(v21_blocked2());
    fn_msi();
    quanta(10, fn_taken);
    CK(58, fn_taken(), "an MSI does not wake " VN ", the second vCPU of its pCPU, the first one OFF", VA(V21));
}

/* Two vectors, of vCPU 2.0 (out) and 2.1 (in its guest): each its own way.
 * Then both of vCPU 2.0. */
static void fn_msi1(void)
{
    lp[2][FN0 + 1U].avail++;
    lp[2][FN0 + 1U].owed = true;
    fn_send(1);
}
static bool fn1_taken(void) { return !lp[2][FN0 + 1U].owed; }
static void case_msi_two(void)
{
    fn_start();
    fn_set(&vm[2], 1);
    fn_ev(MOVI, 1, 1);
    lp[2][FN0 + 1U].col = 1;
    todo[SV(V21)] = TD_RUN;
    for (u32 n = 0; n < ROUNDS; n++) {
        fn_msi();
        a_while();
        fn_msi1();
        steps_of(3, 400, fn1_taken);
        CK(58, fn1_taken(), "the MSI of " VN ", in its guest, waits: another vector's vCPU is switched out", VA(V21));
    }
    CK(60, lpi_stolen <= 2U, "two vectors: " VN " loses the time of %u LPIs", VA(V3), lpi_stolen);
    fn_ev(MOVI, 1, 0);
    lp[2][FN0 + 1U].col = 0;
    for (u32 n = 0; n < 4U; n++) {
        fn_msi();
        fn_msi1();
        a_while();
    }
    CK(60, lpi_stolen <= 2U, "two vectors of one vCPU: " VN " loses the time of %u LPIs", VA(V3), lpi_stolen);
    quanta(10, v2_in_guest);
    run(2, fn_all_taken);
    CK(58, fn_all_taken(), "two vectors disabled: %u%u wait after the switch-in of " VN, lp[2][FN0].owed,
       lp[2][FN0 + 1U].owed, VA(V2));
}

/* Neither pCPU runs VM2: VM3's vCPUs do. The vector, enabled at pCPU3 before,
 * goes there and back disabled: a Redistributor that still has the old
 * configuration must be told. */
#define V31 (&vm[3].vcpu[1])
static bool v31_in_guest(void) { return in_guest(3, V31) && mv[SV(V31)].gic_up; }
static bool v21_in_guest(void) { return in_guest(3, V21); }
static void quanta3(bool (*c)(void))
{
    for (u32 n = 0; n < 10U && !c(); n++) {
        now += R(3, CNTFRQ) / 50U;
        run(3, c);
    }
    PRE(c());
}
static void vm3_both(void)
{
    start_two();
    second_on();
    PRE(vm_create(&vm[3], &vm_configs[3]) == VM_LC_OK &&
        vm_set_affinity(&vm[3], (u8[VCPUS_PER_VM]){ 2, 3, 3, 3 }, 2, false, false, false) == VM_LC_OK &&
        sched_vm_start(&vm[3]) == VM_LC_OK);
    quanta(10, v3_up);
    todo[SV(V3)] = TD_CPU_ON;
    run(2, never);
    quanta3(v31_in_guest);
    quanta3(v21_in_guest);
    fn_give(&vm[2]);
    its_coll(V21);
    todo[SV(V2)] = todo[SV(V3)] = todo[SV(V21)] = todo[SV(V31)] = TD_HOLD;
}
static void case_msi_stale(void)
{
    vm3_both();
    crossing = true;                        /* a pCPU left midway may hold a lock */
    for (u32 n = 0; n < 2U; n++) {          /* enabled at both, vCPU 2.0 and 2.1 current */
        quanta(10, v2_in_guest);
        fn_msi();
        steps_of(2, 200, never);
        quanta3(v21_in_guest);
        fn_ev(MOVI, 0, 1);
        fn_msi();
        steps_of(3, 200, never);
        run(3, v21_in_guest);
        PRE(v21_in_guest() && rdist[3].pend == 0U);
        fn_ev(MOVI, 0, 0);
    }
    quanta(10, v3_in_guest);
    quanta3(v31_in_guest);
    for (u32 n = 0; n < 4U; n++) {
        u32 p = 2U + n % 2U;

        PRE(fn_cpu() == p);
        for (u32 i = 0; i < 4U; i++) {
            fn_msi();
            steps_of(p, 200, never);
        }
        CK(60, foreign[p][2].n <= 2U, "a vector moved between two vCPUs, both switched out: VM3 loses the time of %u LPIs",
           foreign[p][2].n);
        fn_ev(MOVI, 0, 1U - n % 2U);
    }
    lp[2][FN0].col = 0;
    fn_reaches("moved between two vCPUs");
}

/* A vector is enabled, as its Redistributor will read it. */
static bool ev_open(u32 ev)
{
    u32 k = ev_slot(DEV_PT, ev);

    PRE(k < PTDEV_MSI_MAX);
    return (lpi_prop(sl[k].cpu)[k] & 1U) != 0U;
}
/* The first one disables vCPU 2.0's vectors, and those of vCPU 2.1 on pCPU3
 * neither while that runs nor while it sleeps, VM3 there too. */
static bool v21_out(void) { return v21_blocked() && v31_in_guest(); }
static void case_msi_sibling(void)
{
    vm3_both();
    fn_set(&vm[2], 1);
    fn_ev(MOVI, 1, 1);
    lp[2][FN0 + 1U].col = 1;
    quanta3(v21_in_guest);
    for (u32 n = 0; n < 2U; n++) {
        if (n != 0U) {
            todo[SV(V21)] = TD_IDLE;
            quanta3(v21_out);
        }
        v3_slice();
        PRE((n == 0U ? v21_in_guest() : v21_out()) && ev_open(0) && ev_open(1));
        fn_msi();
        a_while();
        PRE(v3_in_guest() && !ev_open(0));
        CK(61, ev_open(1), "an MSI of " VN " disables a vector of " VN " on another pCPU, which %s", VA(V2), VA(V21),
           n == 0U ? "runs" : "sleeps");
        CK(61, n == 0U || v21_out(), "an MSI of " VN " wakes " VN " on another pCPU", VA(V2), VA(V21));
        fn_msi1();
        todo[SV(V21)] = TD_RUN;
        quanta3(fn1_taken);
        todo[SV(V21)] = TD_HOLD;
    }
    fn_reaches("a sibling on another pCPU");
}
/* Disabled along with another one, none of its own pending: enabled again at
 * the switch-in, as it moves, and as it is bound anew. */
static void case_msi_along(void)
{
    fn_start();
    fn_set(&vm[2], 1);
    lp[2][FN0 + 1U].col = 0;
    for (u32 n = 0; n < 3U; n++) {
        v3_slice();
        PRE(ev_open(1));
        fn_msi();
        a_while();
        PRE(v3_in_guest());
        CK(60, !ev_open(1), "an MSI of " VN " leaves another vector of it enabled there", VA(V2));
        if (n == 1U) {
            fn_ev(MOVI, 1, 1);
            CK(58, ev_open(1), "a vector moved to " VN ", in its guest, stays disabled", VA(V21));
            fn_ev(MOVI, 1, 0);
        } else if (n == 2U) {
            ptdev_msi_clear(&vm[2], DEV_PT, 1);
            fn_set(&vm[2], 1);
        }
        CK(60, !ev_open(1), "a vector is enabled while " VN " is switched out", VA(V2));
        todo[SV(V2)] = TD_RUN;
        quanta(10, v2_in_guest);
        CK(58, ev_open(1), "a vector disabled with no MSI pending stays so past the switch-in of " VN, VA(V2));
        fn_msi1();
        run(2, fn_all_taken);
        CK(58, fn_all_taken(), "an MSI is lost at a vector that was disabled along with another one");
    }
}
/* One of VM2's two vectors is VM3's now, enabled in its time: VM2's own MSI
 * leaves it so. */
static void case_msi_others(void)
{
    fn_start();
    fn_set(&vm[2], 1);
    v3_slice();
    u32 k = ev_slot(DEV_PT, 0);

    ptdev_msi_clear(&vm[2], DEV_PT, 0);
    fn_give(&vm[3]);
    PRE(ev_slot(DEV_PT, 0) == k && ev_open(0) && ev_open(1));
    fn_send(1);
    a_while();
    PRE(v3_in_guest() && !ev_open(1));
    CK(58, ev_open(0), "an MSI of VM2 disables a vector that VM2 had and VM3 has");
}
/* Nobody's vCPU is current: a wakeup disables and enables one vector. */
static void case_msi_idle(void)
{
    fn_start();
    for (u32 e = 1; e < 8U; e++)
        fn_set(&vm[2], e);
    v3_slice();
    sleep_v2();
    PRE(sched_vm_pause(&vm[3]) == 0);
    run(2, never);
    PRE(percpu[2].cur_vcpu == NULL && v2_blocked() && ev_open(0) && ev_open(7));
    its_cmds = 0;
    fn_msi();
    todo[SV(V2)] = TD_RUN;
    run(2, fn_taken);
    CK(58, fn_taken(), "an MSI does not wake " VN " on an idle pCPU", VA(V2));
    CK(61, its_cmds <= 4U, "one MSI on an idle pCPU takes %u ITS commands", its_cmds);
}

/* Every slot: the first MSI disables them all, the switch-in enables them all,
 * and waits for one SYNC only, published with one write: EL2's interrupts are
 * off meanwhile. */
static bool slots_open(void) { return lready(2) == rdist[2].pend; }
static bool all_in(void) { return rdist[2].pend == 0U && fn_taken(); }
static void case_msi_64(void)
{
    u32 n;

    fn_start();
    for (n = 1; n < PTDEV_MSI_MAX; n++)
        fn_set(&vm[2], n);
    v3_slice();                             /* bound while VM2 was out: enabled since */
    PRE(ev_open(0) && ev_open(PTDEV_MSI_MAX - 1U));
    for (n = 0; n < 2U; n++) {
        for (u32 e = 0; e < PTDEV_MSI_MAX; e++) {
            if (e < NLPI - NEMU)
                lp[2][FN0 + e].avail++;
            fn_send(e);
            if (e % 32U == 31U) {           /* 32 in a row, then the guest's turn */
                steps_of(2, n + e == 31U ? 600U : 100U, never); /* disabled: nothing to take */
                run(2, v3_in_guest);
            }
        }
    }
    CK(60, lpi_stolen <= 2U, "%u vectors, 2 MSIs each: " VN " loses the time of %u LPIs", PTDEV_MSI_MAX, VA(V3),
       lpi_stolen);
    PRE(rdist[2].pend == ~0ULL && lready(2) == 0U && v3_in_guest());
    u32 syncs = its_syncs, cmds = its_cmds, writes = its_cwr;

    quanta(10, v2_in_guest);
    PRE(v2_in_guest());
    CK(58, slots_open(), "vectors %lx stay disabled past the switch-in of " VN, rdist[2].pend & ~lready(2), VA(V2));
    CK(61, its_syncs - syncs <= 1U, "a switch-in with %u vectors to enable waits for %u SYNCs, %u commands", PTDEV_MSI_MAX,
       its_syncs - syncs, its_cmds - cmds);
    CK(61, its_cwr - writes <= 1U, "a switch-in with %u vectors to enable writes GITS_CWRITER %u times", PTDEV_MSI_MAX,
       its_cwr - writes);
    todo[SV(V2)] = TD_RUN;
    run(2, all_in);
    CK(58, all_in(), "vectors %lx: their MSI never arrives", rdist[2].pend);
}

/* MAPC takes every vector from vCPU 2.0 to 2.1 and back, both in their guests:
 * each step for all of them, then a SYNC for each redistributor concerned. */
static void case_msi_mapc_64(void)
{
    fn_start();
    quanta(10, v2_in_guest);
    second_on();
    fn_ev(MAPD, 5, VALID | (GRAM + G_ITT + 0x400U));        /* 64 events, none mapped yet */
    for (u32 e = 0; e < PTDEV_MSI_MAX; e++) {
        fn_set(&vm[2], e);
        fn_ev(MAPTI, (u64)(e == 0U ? LPI(FN0) : LPI(NLPI) + e) << 32 | e, 0);
    }
    quanta(10, v3_in_guest);                /* a slice of its own for vCPU 2.0 */
    quanta(10, v2_in_guest);
    PRE(v2_in_guest() && in_guest(3, V21));
    for (u32 to = 1; to < 2U; to--) {
        u32 syncs = its_syncs, cmds = its_cmds;

        PRE((lpi_prop(3U - to)[PTDEV_MSI_MAX - 1U] & 1U) != 0U);    /* enabled: every step is needed */
        it_ok(&vm[2], MAPC, 0, 0, VALID | (u64)to << 16);
        for (u32 k = 0; k < PTDEV_MSI_MAX; k++)
            CK(58, sl[k].cpu == 2U + to && (lpi_prop(2U + to)[k] & 1U) != 0U,
               "MAPC to vCPU 2.%u: vector %u is on pCPU%u, or disabled", to, k, sl[k].cpu);
        CK(61, its_syncs - syncs <= 4U * 2U, "a MAPC that moves %u vectors waits for %u SYNCs, %u commands",
           PTDEV_MSI_MAX, its_syncs - syncs, its_cmds - cmds);
    }
}

/* VM2 with the vector disabled for vCPU 2.0, one more pending: whatever
 * becomes of VM2, who has the function then gets its MSIs. */
static void msi_held(void)
{
    fn_start();
    for (u32 n = 0; n < 4U; n++) {
        fn_msi();
        a_while();
    }
    CK(60, lpi_stolen <= 2U, "4 MSIs: " VN " loses the time of %u LPIs", VA(V3), lpi_stolen);
    PRE(v3_in_guest() && (rdist[2].pend & ~lready(2)) != 0U);
}
static void case_msi_moved(void)            /* the pending one goes along */
{
    msi_held();
    lp[2][FN0].avail++;
    quanta(0, never);
    lp[2][FN0].owed = true;
    gotl[SV(V21)] = 0;
    fn_ev(MOVI, 0, 1);
    lp[2][FN0].col = 1;
    todo[SV(V21)] = TD_RUN;
    steps_of(3, 1000, fn_taken);
    CK(58, fn_taken() && rdist[3].pend == 0U, "an MSI pending at a disabled vector is lost when it moves to " VN, VA(V21));
}
static bool v3_quiesced(void) { return quiesced(&vm[3]); }
static void case_msi_off(void)
{
    fn_start();
    todo[SV(V2)] = TD_OFF;
    quanta(10, v2_off);
    run(2, v3_in_guest);
    lpi_stolen = 0;
    for (u32 n = 0; n < ROUNDS; n++) {
        fn_msi();
        a_while();
    }
    CK(60, lpi_stolen <= 2U, "%u LPIs taken for an OFF vCPU", lpi_stolen);
    PRE(v2_off() && v3_in_guest());
    PRE(sched_vm_pause(&vm[3]) == 0);       /* the CPU_ON is the only switch-in */
    run(2, v3_quiesced);
    cpu_on_0 = true;
    todo[SV(V21)] = TD_CPU_ON;
    run(3, never);
    cpu_on_0 = false;
    todo[SV(V21)] = TD_HOLD;
    run(2, v2_up);
    PRE(v3_quiesced() && v2_up());
    todo[SV(V2)] = TD_RUN;
    run(2, fn_taken);                       /* the first one waits in its vITS */
    fn_msi();
    run(2, fn_taken);
    CK(58, fn_taken(), "an MSI never reaches " VN ", ON again and not switched out since", VA(V2));
    PRE(sched_vm_resume(&vm[3]) == 0);
    fn_reaches("CPU_OFF, CPU_ON");
}
static void case_msi_paused(void)
{
    msi_held();
    pause_vm2();
    run(2, v3_in_guest);
    lpi_stolen = 0;
    for (u32 n = 0; n < ROUNDS; n++) {
        fn_msi();
        a_while();
    }
    CK(60, lpi_stolen <= 2U, "MSIs of a paused VM: " VN " loses the time of %u LPIs", VA(V3), lpi_stolen);
    PRE(sched_vm_resume(&vm[2]) == 0);
    run(3, v21_on3);
    fn_reaches("pause, resume");
}
/* paused in its guest: nobody current there, the vector enabled */
static void case_msi_paused_in(void)
{
    fn_start();
    quanta(10, v2_in_guest);
    pause_vm2();
    run(2, v3_in_guest);
    lpi_stolen = 0;
    for (u32 n = 0; n < ROUNDS; n++) {
        fn_msi();
        a_while();
    }
    CK(60, lpi_stolen <= 2U, "MSIs of a VM paused in its guest: " VN " loses the time of %u LPIs", VA(V3), lpi_stolen);
    PRE(sched_vm_resume(&vm[2]) == 0);
    todo[SV(V2)] = TD_RUN;
    run(3, v21_on3);
    quanta(10, fn_taken);
    CK(58, fn_taken(), "an MSI sent while VM2 was paused is lost");
    fn_reaches("pause in its guest");
}
static void case_msi_reset(void)
{
    msi_held();
    pause_vm2();
    PRE(vm_reset(&vm[2]) == VM_LC_OK && ev_slot(DEV_PT, 0) == PTDEV_MSI_MAX && sched_vm_start(&vm[2]) == VM_LC_OK);
    todo[SV(V2)] = TD_RUN;
    quanta(10, v2_up);
    PRE(v2_up());
    unholds = 0;
    v3_slice();
    quanta(10, v2_in_guest);
    CK(61, unholds == 0U, "a VM that was reset still looks for vectors to enable");
    fn_give(&vm[2]);
    fn_reaches("reset");
}
/* To VM3, in the same slot, at once while VM3's vCPU is current. */
static void msi_given(bool destroy)
{
    msi_held();
    u32 k = ev_slot(DEV_PT, 0), n;

    if (destroy) {
        pause_vm2();
        PRE(vm_destroy(&vm[2]) == VM_LC_OK);
    } else {
        ptdev_msi_release_dev(&vm[2], DEV_PT);
    }
    PRE(ev_slot(DEV_PT, 0) == PTDEV_MSI_MAX);
    run(2, v3_in_guest);
    fn_give(&vm[3]);
    PRE(ev_slot(DEV_PT, 0) == k && fn_cpu() == 2U);
    todo[SV(V3)] = TD_RUN;
    fn_msi();
    run(2, fn_taken);
    CK(58, fn_taken(), "a vector left disabled by VM2: VM3, given it, never gets its MSI");
    if (destroy)
        return;
    unholds = its_cmds = 0;
    quanta(10, v2_in_guest);
    PRE(v2_in_guest());
    CK(61, unholds == 0U && its_cmds == 0U, "VM2 still looks for vectors to enable, it has none (%u ITS commands)", its_cmds);
    for (n = 0; n < 4U; n++) {
        fn_msi();
        steps_of(2, 60, never);
        run(2, v2_in_guest);
    }
    CK(60, foreign[2][3].n <= 2U, "given to VM3: " VN " loses the time of %u LPIs", VA(V2), foreign[2][3].n);
    quanta(10, v3_in_guest);
    run(2, fn_taken);
    CK(58, fn_taken(), "given to VM3: its MSI never reaches it, switched out");
}
static void case_msi_released(void) { msi_given(false); }
static void case_msi_destroyed(void) { msi_given(true); }

/* vCPU 2.1's MOVI stops at its n-th full barrier, and pCPU2 switches vCPU 2.0
 * in. At one of them the mark "enable it at the switch-in" is in memory: the
 * switch-in goes for the lock; and whether vCPU 2.0 is current is looked at
 * after it: the MOVI leaves the vector enabled itself. Without such a barrier
 * both could read the old values. */
static u32 bars_left;
static bool at_bar;
static bool v21_at_bar(void) { return at_bar; }
static void bar_stop(void)
{
    if (me != 3U || bars_left-- != 0U) {
        bars_left += me != 3U;
        host_on_barrier = bar_stop;
        return;
    }
    at_bar = true;
    to(0);
}
static bool v2_in_or_spins(void) { return spun || v2_in_guest(); }
static void case_msi_barrier(void)
{
    bool both = false;

    fn_start();
    crossing = true;
    for (u32 n = 0; ; n++) {
        todo[SV(V2)] = TD_RUN;
        v3_slice();
        todo[SV(V2)] = TD_HOLD;
        fn_msi();
        a_while();
        x_away(X_MOVI);
        x_back(X_MOVI);
        at_bar = spun = false;
        bars_left = n;
        host_on_barrier = bar_stop;
        run(3, v21_at_bar);
        if (!at_bar) {
            host_on_barrier = NULL;
            run(3, v21_done);
            break;
        }
        halt_spin = true;
        now += R(2, CNTFRQ) / 50U;
        until = v2_in_or_spins;
        for (until_step = steps + 20000U; !v2_in_or_spins() && steps < until_step;)
            to(2);
        until = never;
        bool saw = spun;

        fn_msi();                           /* so that enabled or not shows */
        until_step = steps + 20000U;
        until = v21_done;
        while (!v21_done() && steps < until_step)
            to(3);
        until = never;
        halt_spin = false;
        PRE(v21_done());
        both = both || (saw && percpu[2].cur_vcpu == V2 && lready(2) != 0U);
        todo[SV(V2)] = TD_RUN;
        run(2, v2_in_guest);
        run(2, fn_taken);
        CK(58, fn_taken(), VN " switched in at barrier %u of a sibling's MOVI: the MSI never reaches it", VA(V2), n);
        PRE(n < 100U);
    }
    CK(58, both, "no barrier between a vector's mark and the look whether its vCPU is current");
}
/* The other half: a barrier after cur_vcpu, before the look at the marks. */
static bool in_early;
static void in_bar(void)
{
    if (me == 2U && percpu[2].cur_vcpu == V2)
        in_early = in_early || (lready(2) == 0U && unholds == 0U);
    host_on_barrier = in_bar;
}
static void case_msi_in_barrier(void)
{
    msi_held();
    todo[SV(V2)] = TD_HOLD;
    in_early = false;
    unholds = 0;
    host_on_barrier = in_bar;
    quanta(10, v2_in_guest);
    host_on_barrier = NULL;
    PRE(v2_in_guest());
    CK(58, in_early && lp[2][FN0].avail != 0U, "a switch-in has no barrier between its cur_vcpu and its look at the vectors");
}

/* vCPU 2.0 sleeps, its device's interrupt wakes it; meanwhile VM3's vCPU has
 * pCPU2, or left it OFF and idle, and its siblings kick it without end. */
static void flood_v3(void)
{
    flood = 2;
    flood_for = V3;
    gic_kick_pcpu(2);
}
static void flood_device(bool msi, bool off)
{
    if (msi)
        fn_start();
    else
        steal_start(EDGE, TD_HOLD);
    sleep_v2();
    if (off) {
        todo[SV(V3)] = TD_OFF;
        run(2, idle_window2);
        PRE(idle_window2() && V3->state == VCPU_OFF);
    }
    flood_v3();
    steps_of(2, 200U, never);
    PRE(percpu[2].cur_vcpu == V3 && v2_blocked() && hw[2].kick != 0U);
    if (msi)
        fn_msi();
    else
        edge();
    quanta(50, msi ? fn_taken : line_taken);
    CK(60, msi ? fn_taken() : line_taken(), "kicks without end for a vCPU %s keep %s from " VN ", asleep: 50 time slices are over",
       off ? "OFF" : "in its guest", msi ? "an MSI" : "an SPI", VA(V2));
}
static void case_flood_spi(void) { flood_device(false, false); }
static void case_flood_msi(void) { flood_device(true, false); }
static void case_flood_spi_off(void) { flood_device(false, true); }
static void case_flood_msi_off(void) { flood_device(true, true); }

/* The current VM's vCPU is kicked, and its device sends MSIs, both without
 * end: no guest gets an instruction, but the time slice ends on time. */
static bool v2_current(void) { return percpu[2].cur_vcpu == V2; }
static void case_flood_both(void)
{
    fn_start();
    ptdev_msi_release_dev(&vm[2], DEV_PT);
    fn_give(&vm[3]);
    PRE(fn_cpu() == 2U && v3_in_guest() && V2->state == VCPU_RUNNABLE);
    flood_msi = true;
    flood_v3();
    fn_msi();
    steps_of(2, 2000U, never);
    PRE(percpu[2].cur_vcpu == V3 && hw[2].kick != 0U && lready(2) != 0U);
    for (u32 n = 0; n < 7U; n++) {          /* the slice ends at any point of it */
        steps_of(2, 1U, never);
        acks = 0;
        now += R(2, CNTFRQ) / 50U;
        run(2, v2_current);
        CK(60, v2_current() && acks <= 3U, "kicks and MSIs without end: %u interrupts past the end of the time slice of " VN,
           acks, VA(V3));
        quanta(10, v3_in_guest);
        PRE(percpu[2].cur_vcpu == V3);
        gic_kick_pcpu(2);
        steps_of(2, 200U + n, never);
    }
}

/* vCPU 2.0 has pCPU2 to itself. An SGI's kick is taken, and with it the end of
 * the time slice, which comes a moment later: it goes on with no switch-in. */
static bool v2_sgi1_done(void) { return (mv[SV(V2)].owed & 2U) == 0U; }
static void case_kick_and_tick(void)
{
    start_two();
    second_on();
    run(2, v2_in_guest);
    PRE(v2_in_guest() && sched_queue_empty(2));
    todo[SV(V2)] = TD_RUN;
    mv[SV(V2)].owed |= 2U;
    todo[SV(V21)] = TD_SGI;
    run(3, v21_sent);
    PRE(v21_sent() && hw[2].kick != 0U);
    late_tick = true;
    run(2, v2_sgi1_done);
    CK(36, !late_tick && v2_sgi1_done(), "the SGI of a kick taken with the end of the time slice never reaches " VN, VA(V2));
}

static const struct { const char *name; void (*fn)(void); } cases[] = {
    { "stale queue entry", case_stale_entry },
    { "save of an OFF vCPU", case_save_off },
    { "save of a blocked vCPU", case_save_blocked },
    { "vCPU run again", case_run_again },
    { "kick while idle", case_idle_kick },
    { "timer while idle", case_idle_timer },
    { "maintenance while idle", case_idle_maintenance },
    { "maintenance, vCPU OFF", case_off_maintenance },
    { "maintenance, vCPU ON_PENDING", case_on_pending_maintenance },
    { "PMU overflow while idle", case_idle_pmu },
    { "PMU overflow, blocked and paused", case_pmu_paused },
    { "PMU overflow, blocked and resumed", case_pmu_resumed },
    { "PMU overflow of a second vCPU", case_pmu_second },
    { "restart during the pick", case_pick_race },
    { "loop entry", case_loop_entry },
    { "interrupt in a WFI", case_wfi_race },
    { "two idle vCPUs", case_idle_pair },
    { "WFI, interrupts off", case_wfi_no_gic },
    { "what ends a WFI", case_wfi_wakes },
    { "disabled interrupt in a WFI", case_wfi_race_disabled },
    { "one kick, a pause and an SPI", case_pause_kick_spi },
    { "one kick, a pause and an SGI", case_pause_kick_sgi },
    { "timer pended by hand, WFI", case_hand_wfi },
    { "timer pended by hand, CPU_SUSPEND", case_hand_suspend },
    { "timer pended by hand, Active", case_hand_active },
    { "timer pended by hand, disabled", case_hand_disabled },
    { "timer pended by hand, enabled late", case_hand_enabled },
    { "timer pended by hand, disabled by a sibling", case_hand_sibling },
    { "PMU interrupt pended by hand while idle", case_hand_pmu },
    { "SPI raised across a reroute, CPU_OFF", case_raise_off },
    { "SPI raised across a reroute, never on", case_raise_never_on },
    { "more lines than list registers", case_lines_full },
    { "CPU_OFF in a line's handler", case_line_off },
    { "LPI disabled while listed", case_lpi_disable },
    { "LPI DISCARDed", case_lpi_discard },
    { "LPI discarded while listed", case_lpi_discard_listed },
    { "LPIs of a CPU going off", case_lpi_off },
    { "LPI in a WFI", case_lpi_wfi },
    { "disabled LPI in a WFI", case_lpi_wfi_disabled },
    { "idle, kicks without end", case_idle_pause_flood },
    { "time slice, kicks without end", case_slice_flood },
    { "kicks without end, an SPI for a vCPU asleep", case_flood_spi },
    { "kicks without end, an MSI for a vCPU asleep", case_flood_msi },
    { "kicks without end, an SPI, the pCPU idle", case_flood_spi_off },
    { "kicks without end, an MSI, the pCPU idle", case_flood_msi_off },
    { "kicks and MSIs without end", case_flood_both },
    { "a kick and the end of the time slice", case_kick_and_tick },
    { "interrupt sent across a switch-in", case_send_switch_in },
    { "interrupt sent across a WFI", case_send_sleep },
    { "SPI sent across a pause", case_send_pause },
    { "steal: ISPENDR, ICPENDR", case_steal_edge },
    { "steal: ICPENDR of a high level", case_steal_level },
    { "steal: rerouted after its EOI", case_steal_route },
    { "steal: rerouted before its EOI", case_steal_inside },
    { "steal: PPI 27 of a sibling", case_steal_ppi },
    { "CNTP, its PPI enabled late", case_cntp_late },
    { "real-time CNTP: asleep, twice", case_rt_cntp },
    { "real-time CNTP: due at its EOI, IMASK", case_rt_cntp_level },
    { "real-time CNTP: gone while disabled", case_rt_cntp_off },
    { "real-time CNTP: disarmed while listed", case_rt_cntp_disarmed },
    { "real-time CNTP: a full list", case_rt_cntp_full },
    { "real-time CNTP: paused", case_rt_cntp_paused },
    { "real-time CNTP: CPU_SUSPEND and a pause", case_rt_cntp_suspended },
    { "real-time CNTP: pended by hand in a pause", case_rt_cntp_hand },
    { "real-time CNTP: due in Group 0, then Group 1", case_rt_cntp_group },
    { "real-time CNTP: due in Group 0, a sibling makes it Group 1", case_rt_cntp_group_sib },
    { "PMU overflow in Group 0, a sibling makes it Group 1", case_rt_pmu_group },
    { "real-time CNTP: due at each step of a pause", case_rt_cntp_pause_race },
    { "real-time CNTP: due while OFF", case_rt_cntp_cpu_off },
    { "real-time CNTP: a CPU_ON after a switch-out", case_rt_cntp_cpu_on },
    { "real-time CNTP: reset in its handler", case_rt_cntp_reset },
    { "real-time CNTP: the pCPU's next VMs", case_rt_cntp_next },
    { "real-time CNTP: PPI 30 left enabled", case_rt_cntp_left },
    { "real-time CNTP: enabled by a sibling while asleep", case_rt_cntp_asleep },
    { "real-time CNTP: a sibling's write in a switch-in", case_rt_cntp_resume },
    { "real-time CNTP: a sibling's write in a CPU_ON", case_rt_cntp_load },
    { "real-time CNTP: a sibling's write in its own", case_rt_cntp_own },
    { "real-time CNTP: off and on by a sibling in its delivery", case_rt_cntp_take_race },
    { "line cleared across a switch-in", case_hold_switch_in },
    { "line rerouted across a switch-in", case_hold_route_in },
    { "line of a vCPU asleep", case_hold_asleep },
    { "line of a vCPU OFF", case_hold_off },
    { "line of a VM paused", case_hold_paused },
    { "line of a VM reset", case_hold_reset },
    { "line released", case_hold_released },
    { "line of a VM destroyed", case_hold_destroyed },
    { "steal: MSIs", case_msi_plain },
    { "steal: MSIs unmapped", case_msi_unmapped },
    { "steal: MSIs, MOVI", case_msi_movi },
    { "steal: MSIs, MSI off and on", case_msi_off_on },
    { "steal: MSIs asleep", case_msi_asleep },
    { "steal: MSIs, INV and INVALL", case_msi_inv },
    { "steal: MSIs, DISCARD and MAPTI", case_msi_mapti },
    { "steal: MSIs, MAPC", case_msi_mapc },
    { "steal: an MSI in a MOVI", case_msi_at_movi },
    { "steal: an MSI in MSI off and on", case_msi_at_off_on },
    { "steal: an MSI in DISCARD and MAPTI", case_msi_at_mapti },
    { "MOVI across a switch-in", case_msi_in_movi },
    { "MSI off and on across a switch-in", case_msi_in_off_on },
    { "DISCARD and MAPTI across a switch-in", case_msi_in_mapti },
    { "MSI taken across a MOVI", case_msi_take_movi },
    { "MSI taken across MSI off and on", case_msi_take_off_on },
    { "two MOVIs at once", case_msi_two_movi },
    { "MSI in a switch-in and a switch-out", case_msi_switch },
    { "MSI held, the ITS off and on", case_msi_wake_ctlr },
    { "MSI held, mapped again", case_msi_wake_map },
    { "MSI held, bound to a vCPU asleep", case_msi_wake_bind },
    { "MSI held, moved", case_msi_moved },
    { "MSI held, moved between vCPUs switched out", case_msi_stale },
    { "MSIs of the pCPU's second vCPU", case_msi_second },
    { "MSIs of two vectors", case_msi_two },
    { "MSIs, a sibling on another pCPU", case_msi_sibling },
    { "MSIs of two vectors, one pending", case_msi_along },
    { "MSI, a vector given to another VM", case_msi_others },
    { "an MSI on an idle pCPU", case_msi_idle },
    { "MSIs of 64 vectors", case_msi_64 },
    { "MAPC of 64 vectors", case_msi_mapc_64 },
    { "MSIs of a vCPU OFF", case_msi_off },
    { "MSIs of a VM paused", case_msi_paused },
    { "MSIs of a VM paused in its guest", case_msi_paused_in },
    { "MSIs of a VM reset", case_msi_reset },
    { "MSI vector released", case_msi_released },
    { "MSIs of a VM destroyed", case_msi_destroyed },
    { "MSI held, the barrier", case_msi_barrier },
    { "MSI held, the switch-in's barrier", case_msi_in_barrier },
};
#define NCASE (sizeof(cases) / sizeof(cases[0]))
static void (*directed)(void);

/* ---- one run ----------------------------------------------------------- */
static void finish(void)
{
    if (directed != NULL)
        printf("ok %s: %lu steps\n", what, steps);
    fflush(stdout);
    _exit(0);
}
static void start(void)
{
    if (me >= NG) {
        co[me].live = true;
        sched_loop(me);
    }
    if (me == 1U)
        operator1();
}
static void one_run(void)
{
    char stacks[NR_CPUS][STK] __attribute__((aligned(16)));

    rng = seed * 0x9E3779B97F4A7C15ULL + 1U;
    for (u32 i = 0; i < 8U; i++)
        (void)rnd(2);
    /* each seed its own mix: what one hides or ends early another shows */
    hot = (u32)rnd(20);
    gic_w = 2U << rnd(4);
    wdt_mode = (u32)rnd(4) % 3U;            /* half none, then sane, then any load */
    move_w = rnd(2) != 0U ? 60U : 0U;
    svc_gap = rnd(3) == 0U ? 20U : 200U;
    calm = rnd(4) == 0U;
    pair = directed == NULL && rnd(6) == 0U;
    if (pair) {
        memset(vm_configs[1].vcpu_pcpu, 4, sizeof(vm_configs[1].vcpu_pcpu));
        memset(vm_configs[3].vcpu_pcpu, 4, sizeof(vm_configs[3].vcpu_pcpu));
    }
    irq_owner_reset();
    vm_configs[0].ram_pa = (uintptr_t)gram;     /* a launched VM's RAM is the Service VM's */
    vm_configs[0].mem_size = sizeof(gram);
    for (u32 i = 2; i < NR_VMS; i++) {
        vm_configs[i].mem_base = GRAM;
        vm_configs[i].mem_size = GRAM_SZ;
    }
    for (u32 i = 0; i < IMG_LEN; i++)
        image[i] = (u8)(i * 7U + 1U);
    memcpy(ram + IMG_OFF, image, IMG_LEN);
    vm_configs[1].ram_pa = (uintptr_t)ram;
    vm_configs[1].mem_size = sizeof(ram);
    vm_configs[1].boot_off = IMG_OFF;
    vm_configs[1].boot_len = IMG_LEN;
    vm_configs[1].boot_copy_pa = (uintptr_t)image_copy;
    for (u32 i = 1; i < NR_VMS; i++) {
        vm_configs[i].vwdt_base = BOARD_VWDT_BASE;
        vm_configs[i].vwdt_irq = 64U + 8U * i + NSPI;
    }
    if (directed != NULL) {                 /* VM1 out of the way, pCPU2 VM2's */
        memset(vm_configs[1].vcpu_pcpu, 4, sizeof(vm_configs[1].vcpu_pcpu));
        memset(vm_configs[2].vcpu_pcpu, 2, sizeof(vm_configs[2].vcpu_pcpu));
        until = never;
    }
    u64 freq = 1000000ULL << rnd(4);

    for (u32 p = 0; p < NR_CPUS; p++) {
        percpu[p].cpu_id = p;
        percpu[p].online = 1;
        hw[p].en27 = true;
        R(p, CNTFRQ) = freq;
        R(p, CNTVOFF) = ~0ULL;              /* UNKNOWN at reset */
        R(p, DFR0) = 1ULL << 8;             /* PMUv3, one counter */
        R(p, PMCR) = 1ULL << 11;
        R(p, PFR0) = 1ULL << 28;            /* FEAT_RAS */
        R(p, VTR) = (4ULL << 29) | (4ULL << 26) | 3ULL;     /* 5 bits, 4 list registers */
    }
    vgic_probe();
    vm_init();
    for (u32 j = 0; j < NG; j++)
        vm[0].vcpu[j].state = VCPU_RUNNING;
    for (u32 p = 0; p < NR_CPUS; p++) {
        void **sp = (void **)(void *)(stacks[p] + STK - 16U);

        percpu[p].cur_vcpu = vcpu_for_pcpu(p);      /* as secondary.c leaves it */
        *--sp = NULL;
        *--sp = (void *)start;
        for (u32 i = 0; i < 6U; i++)
            *--sp = NULL;
        co[p].sp = sp;
    }
    running = true;
    if (directed != NULL)
        directed();
    else
        operator0();
    running = false;
    finish();
}
/* the pCPUs' stacks are not ones ASan could tell a fake frame's owner by */
const char *__asan_default_options(void) { return "detect_stack_use_after_return=0"; }

/* a child each: every global as it was */
static bool forked(u32 *bad)
{
    int st = 0;
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        alarm(120);
        one_run();
    }
    if (pid < 0 || waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        if (pid < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != CHECKED)
            printf("FAIL %s: seed %lu: crashed or hung (status %x)\n", what, seed, (unsigned)st);
        (*bad)++;
        return false;
    }
    return true;
}
int main(void)
{
    u64 first = env("LIFE_SEED", 1), n = env("LIFE_SEEDS", 28);
    u32 bad = 0;

    max_steps = env("LIFE_STEPS", 1000000);
    mask = env("LIFE_MASK", 0);
    cov = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (cov == MAP_FAILED)
        return 1;
    its_hw();
    for (u32 i = 0; i < NCASE && env("LIFE_CASES", 1) != 0U; i++) {
        what = cases[i].name;
        directed = cases[i].fn;
        (void)forked(&bad);
    }
    directed = NULL;
    what = "random";
    memset(cov, 0, 4096);
    for (seed = first; seed < first + n; seed++)
        (void)forked(&bad);
    printf("lifecycle_model: seeds %lu-%lu, %lu steps each:", first, first + n - 1U, max_steps);
    for (u32 i = 0; i < C_NR; i++)
        printf("%s %lu %s", i != 0U ? "," : "", cov[i], cov_name[i]);
    printf("\n");
    for (u32 i = 0; i < C_NR && bad == 0U && n >= 20U && max_steps >= 1000000U; i++)
        if (cov[i] == 0U && i != C_IDLE_PPI && i != C_FULL &&     /* rare; a case has them */
            (i != C_REFUSED || n >= 200U)) {
            printf("FAIL random: no %s: the mix proves nothing about them\n", cov_name[i]);
            bad++;
        }
    printf(bad != 0U ? "FAIL lifecycle_model: %u failures\n" : "PASS lifecycle_model\n", bad);
    return bad != 0U;
}
