/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtual ITS -- registers, the command subset, MSI translation
 * and its drops, and (R3) that guest-programmed table addresses can never
 * make it touch memory outside the VM's RAM: every map_ram here is checked
 * against the one buffer standing in for that RAM. */
#include <stdio.h>
#include <string.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include <board.h>
#include "vgic_its.h"
#include "host_test.h"

int tests_run, tests_failed;

#define RAM      0x40000000ULL              /* the VM's RAM window ... */
#define RAM_SZ   0x100000ULL
#define MAPPED   0x80000ULL                 /* ... of which Stage-2 maps the first half */
#define PA       0x880000000ULL             /* where the Service VM's pages are */
#define FOREIGN  (RAM + 0x7F000ULL)         /* mapped, but to a PA no Service VM page has */
#define ITS      BOARD_GIC_ITS_BASE
#define DOORBELL (ITS + GITS_TRANSLATER)

#define DEVT (RAM + 0x10000)
#define COLT (RAM + 0x11000)
#define CMDQ (RAM + 0x20000)
#define PROP (RAM + 0x30000)
#define ITT  (RAM + 0x40000)
#define ITT2 (RAM + 0x41000)

struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .ram_pa = PA, .mem_size = RAM_SZ, .nr_vcpus = 2 },
};
static const struct vm_config cfg1 = {
    .load_order = VM_LOAD_POST_LAUNCHED, .mem_base = RAM, .mem_size = RAM_SZ,
    .nr_vcpus = 2,
};
/* static VMs, with and without a PCI function. Their RAM is
 * their own (ram_pa), here from PA + 0x18000: CMDQ and ITT inside it, DEVT
 * and COLT -- Service VM pages to the fake Stage-2 -- outside. */
static const struct vm_config cfg_static = {
    .load_order = VM_LOAD_STATIC, .mem_base = RAM, .mem_size = RAM_SZ, .ram_pa = PA + 0x18000ULL,
    .arch.pt_bdf = { 0x10 },
};
static const struct vm_config cfg_static_nopt = {
    .load_order = VM_LOAD_STATIC, .mem_base = RAM, .mem_size = RAM_SZ, .ram_pa = PA + 0x18000ULL,
};
static u8 ram[RAM_SZ];
static int maps, bad_maps, refills, reprios, injected;
static u32 inj_vcpu, inj_intid, q;          /* q: the next command slot */
static mmio_handler_t handler;
static void *hctx;

/* Stage-2: the first MAPPED bytes, plus FOREIGN to a stranger's page. */
int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    (void)m;
    if (gpa >= FOREIGN && gpa < FOREIGN + 0x1000)
        *pa = 0x100000000ULL + (gpa - FOREIGN);
    else if (gpa >= RAM && gpa < RAM + MAPPED)
        *pa = PA + (gpa - RAM);
    else if (gpa >= 0x10000000ULL && gpa < 0x10001000ULL)   /* a BAR the DM backs */
        *pa = PA + (gpa - 0x10000000ULL);
    else
        return VM_MEM_EINVAL;
    return 0;
}

void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    maps++;
    if (pa < PA || pa + len > PA + MAPPED) {
        bad_maps++;
        return NULL;
    }
    return ram + (pa - PA);
}

void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }

int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    TEST_ASSERT(m == &vm[1] && base == ITS && len == VITS_SIZE);
    handler = h;
    hctx = ctx;
    return 0;
}

void vgic_vm_refill(struct vm *m) { (void)m; refills++; }
/* INV/INVALL: every vCPU (an LPI in an LR shows in no pending set);
 * INT and MOVI: the vCPUs they made an LPI pending on */
static u32 reprio_mask;

void vgic_vm_reprio(struct vm *m, u32 mask)
{
    TEST_ASSERT(m == &vm[1] && mask != 0U && mask < (1U << VCPUS_PER_VM));
    reprios++;
    reprio_mask = mask;
}

/* INT, an MSI and a MOVI of a pending LPI wake their target with the vITS lock free, after the flush */
static int wakes, wake_locked;
static u32 wake_vcpu;

void sched_wake(struct vcpu *v)
{
    struct spinlock *l = &vm[1].arch.its.lock;

    wakes++;
    wake_vcpu = (u32)(v - vm[1].vcpu);
    TEST_ASSERT(wake_vcpu < (u32)VCPUS_PER_VM && (reprio_mask & (1U << wake_vcpu)) != 0U);
    if (l->owner != l->next)
        wake_locked++;
}

/* vits_inject_msi, and what it made pending (under the vITS lock, with
 * its pending set): injected, on vCPU inj_vcpu, LPI inj_intid */
static int msi(struct vm *m, u64 addr, u32 data, u32 devid)
{
    u64 was[VCPUS_PER_VM][VGIC_LPI_WORDS];
    int rc;

    __builtin_memcpy(was, m->arch.its.lpi_pend, sizeof(was));
    __builtin_memset(m->arch.its.lpi_pend, 0, sizeof(was));
    rc = vits_inject_msi(m, addr, data, devid);
    for (u32 c = 0; c < (u32)VCPUS_PER_VM; c++)
        for (u32 w = 0; w < VGIC_LPI_WORDS; w++) {
            if (m->arch.its.lpi_pend[c][w] != 0ULL) {
                injected++;
                inj_vcpu = c;
                inj_intid = 8192U + 64U * w + (u32)__builtin_ctzll(m->arch.its.lpi_pend[c][w]);
            }
            m->arch.its.lpi_pend[c][w] |= was[c][w];
        }
    return rc;
}

/* what the bind would see when a command moved an event --
 * asked only with the vITS lock free (else the bind would deadlock). */
static int retargets, retarget_locked;
static u32 rt_dev, rt_ev, rt_vcpu;

void ptdev_msi_retarget(struct vm *m)
{
    struct spinlock *l = &m->arch.its.lock;

    TEST_ASSERT(m == &vm[1]);
    retargets++;
    if (l->owner != l->next)
        retarget_locked++;
    else
        rt_vcpu = vits_msi_vcpu(m, rt_dev, rt_ev);
}

static u64 rd(u64 off)
{
    struct mmio_access a = { .offset = off, .size = 8 };

    handler(&a, hctx);
    return a.data;
}

static void wr(u64 off, u64 v)
{
    struct mmio_access a = { .offset = off, .size = 8, .is_write = true, .data = v };

    handler(&a, hctx);
}

static void wr32(u64 off, u32 v)
{
    struct mmio_access a = { .offset = off, .size = 4, .is_write = true, .data = v };

    handler(&a, hctx);
}

static u64 mem(u64 gpa) { u64 v; memcpy(&v, ram + (gpa - RAM), 8); return v; }
static void set(u64 gpa, u64 v) { memcpy(ram + (gpa - RAM), &v, 8); }

/* Queue one command and move CWRITER past it. */
static void cmd(u64 d0, u64 d1, u64 d2)
{
    set(CMDQ + q, d0);
    set(CMDQ + q + 8, d1);
    set(CMDQ + q + 16, d2);
    set(CMDQ + q + 24, 0);
    q = (q + 32) % 0x1000;
    wr(0x88, q);
}

#define V (1ULL << 63)
#define MAPD(dev, bits, itt, v) cmd(0x08 | (u64)(dev) << 32, (bits) - 1, (v) | (itt))
#define MAPC(icid, cpu, v)      cmd(0x09, 0, (v) | (u64)(cpu) << 16 | (icid))
#define MAPTI(dev, ev, lpi, ic) cmd(0x0A | (u64)(dev) << 32, (ev) | (u64)(lpi) << 32, (ic))
#define MAPI(dev, ev, ic)       cmd(0x0B | (u64)(dev) << 32, (ev), (ic))
#define INV(dev, ev)            cmd(0x0C | (u64)(dev) << 32, (ev), 0)
#define INVALL(ic)              cmd(0x0D, 0, (ic))
#define SYNC(cpu)               cmd(0x05, 0, (u64)(cpu) << 16)
#define DISCARD(dev, ev)        cmd(0x0F | (u64)(dev) << 32, (ev), 0)
#define MOVI(dev, ev, ic)       cmd(0x01 | (u64)(dev) << 32, (ev), (ic))
#define INT(dev, ev)            cmd(0x03 | (u64)(dev) << 32, (ev), 0)
#define CLEAR(dev, ev)          cmd(0x04 | (u64)(dev) << 32, (ev), 0)

static u32 errs(void) { return vm[1].arch.its.cmd_err; }

/*
 * The table attributes read back as EL2 reaches the tables (its_mem:
 * Normal Write-Back, Inner Shareable): Shareability reads Inner Shareable
 * and OuterCache "same as inner" whatever was written (both may be fixed,
 * deprecated); InnerCache Device-nGnRnE or Non-cacheable reads RaWaWb,
 * any cacheable value as written (as KVM and Xen sanitise it).
 */
#define ATTR_IN   59                        /* GITS_CBASER, GITS_BASER<n> */
#define ATTR_OUT  53
#define ATTR_SH   10
#define ATTR      (7ULL << ATTR_IN | 7ULL << ATTR_OUT | 3ULL << ATTR_SH)

static u64 attr_want(u64 v)
{
    u64 in = v >> ATTR_IN & 7ULL;

    return (v & ~ATTR) | (in < 2ULL ? 7ULL : in) << ATTR_IN | 1ULL << ATTR_SH;
}

/* Every InnerCache x OuterCache x Shareability value written into `off`
 * on top of `base`, whole and by halves; `fixed` are the bits that read
 * as `ro` whatever is written (BASER Type, Entry_Size, Indirect). */
static void attr_reg(u64 off, u64 base, u64 fixed, u64 ro)
{
    u32 bad64 = 0, bad32 = 0, badhalf = 0;

    for (u64 a = 0; a < 256; a++) {
        u64 v = (base & ~ATTR) | (a & 7) << ATTR_IN | (a >> 3 & 7) << ATTR_OUT |
                (a >> 6) << ATTR_SH;
        u64 want = attr_want((v & ~fixed) | ro);

        wr(off, v);
        bad64 += rd(off) != want;
        wr32(off, (u32)v);                  /* the same, by halves */
        wr32(off + 4, (u32)(v >> 32));
        bad32 += rd(off) != want || (u32)rd(off) != (u32)want;
        /* one half rewritten: the other half's fields stay as they read */
        wr(off, base);
        wr32(off + 4, (u32)(v >> 32));
        badhalf += rd(off) != attr_want((((attr_want((base & ~fixed) | ro) & 0xFFFFFFFFULL) |
                                          (v & ~0xFFFFFFFFULL)) & ~fixed) | ro);
    }
    if (bad64 + bad32 + badhalf != 0)
        printf("  attributes of GITS 0x%llx: %u / %u / %u of 256 wrong (64-bit, halves, one half)\n",
               (unsigned long long)off, bad64, bad32, badhalf);
    TEST_ASSERT(bad64 == 0 && bad32 == 0 && badhalf == 0);
}

static void test_attrs(void)
{
    const u64 ro0 = 1ULL << 56 | 7ULL << 48, ro1 = 4ULL << 56 | 7ULL << 48;
    const u64 fixed = 7ULL << 56 | 0x1FULL << 48 | 1ULL << 62;

    /* reset: the fixed fields already read so */
    TEST_ASSERT(rd(0x80) == attr_want(0));
    TEST_ASSERT(rd(0x100) == attr_want(ro0) && rd(0x108) == attr_want(ro1));
    TEST_ASSERT(rd(0x110) == 0);                                     /* no table */
    TEST_ASSERT(vits_propbaser(&vm[1]) == (7ULL << 7 | 1ULL << 10)); /* GICR_PROPBASER's */
    /* Valid, address, Size (and BASER Page_Size) untouched */
    attr_reg(0x80, V | CMDQ | 0xF, 0, 0);
    attr_reg(0x100, V | DEVT | 2ULL << 8 | 0x3, fixed, ro0);
    attr_reg(0x108, V | COLT | 1ULL << 8 | 0x1, fixed, ro1);
    /* what Linux writes reads back exactly (its_setup_baser fails the
     * ITS on any difference) */
    wr(0x80, V | CMDQ | 7ULL << 59 | 1ULL << 10 | 0xF);
    TEST_ASSERT(rd(0x80) == (V | CMDQ | 7ULL << 59 | 1ULL << 10 | 0xF));
    wr(0x100, V | DEVT | ro0 | 7ULL << 59 | 1ULL << 10);
    TEST_ASSERT(rd(0x100) == (V | DEVT | ro0 | 7ULL << 59 | 1ULL << 10));
    wr(0x108, V | COLT | ro1 | 7ULL << 59 | 1ULL << 10);
    TEST_ASSERT(rd(0x108) == (V | COLT | ro1 | 7ULL << 59 | 1ULL << 10));
}

/*
 * Random use, run under ASan and UBSan (the Makefile builds this test with
 * them). Steps: a register access anywhere in the frame; a table base --
 * mostly where the tables are, else anywhere; enable or CWRITER; a word
 * scribbled anywhere in the RAM the tables, the queue and the ITTs live
 * in; a command, mostly one the vITS decodes, with small IDs so mappings
 * meet, queued at CWRITER; an MSI; PROPBASER or a redistributor's
 * EnableLPIs; lookups. The vITS reads all of that as untrusted: it must
 * neither index past its own arrays (UBSan bounds, ASan) nor map outside
 * the VM's RAM, and what it injects must be an LPI it keeps state for, on
 * a vCPU the VM has. xorshift, fixed seed: a failure replays.
 */
static u64 seed = 0x9E3779B97F4A7C15ULL;

static u64 rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

/* `fixed` seven times in eight, else FOREIGN (mapped, but not to this VM's
 * RAM), a page anywhere in the low RAM, or anywhere */
static u64 rnd_gpa(u64 r, u64 fixed)
{
    if ((r & 7U) != 0U)
        return fixed;
    if ((r & 8U) == 0U)
        return r & 0xFFFFFFFFF000ULL;
    return ((r & 0x10U) != 0U) ? FOREIGN : (RAM + (r & 0xFF000ULL));
}

static void test_fuzz(void)
{
    static const u8 ops[] = { 0x01, 0x03, 0x04, 0x05, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0F };
    u32 bad = 0U, msis = 0U, sent = 0U;
    int maps0 = bad_maps, rt0 = retargets, w0 = wakes;

    vm[1].config = &cfg1;
    vits_vm_init(&vm[1]);
    vits_set_propbaser(&vm[1], PROP | 13);
    injected = 0;
    for (u32 i = 0; i < 200000U; i++) {
        u64 r = rnd(), v = rnd();

        switch (r & 15U) {
        case 0:                                             /* a register, any */
            if ((r & 16U) != 0U)
                wr32(((r >> 8) % VITS_SIZE) & ~3ULL, (u32)v);
            else
                wr(((r >> 8) % VITS_SIZE) & ~7ULL, v);
            break;
        case 1: {                                           /* a table base, 1..4 pages */
            /* Page_Size [9:8] random one time in eight: 16 KB and 64 KB tables, PA[51:48] */
            u64 b = (v & 0x7800000000000003ULL) | (((v & 0x70U) != 0U) ? V : 0U) |
                    (((v & 0x7000U) == 0U) ? (v & 0x300ULL) : 0U);

            switch ((r >> 4) % 3U) {
            case 0:  wr(0x80, b | rnd_gpa(r >> 8, CMDQ)); break;
            case 1:  wr(0x100, b | rnd_gpa(r >> 8, DEVT)); break;
            default: wr(0x108, b | rnd_gpa(r >> 8, COLT)); break;
            }
            break;
        }
        case 2:                                             /* enable, CWRITER */
            if ((r & 16U) != 0U)
                wr32(0x0, (u32)((v & 7U) != 0U));
            else
                wr(0x88, v & 0x3FE0ULL);
            break;
        case 3:                                             /* the guest scribbles */
            set(RAM + (((r >> 8) % MAPPED) & ~7ULL), v);
            break;
        case 4:                                             /* PROPBASER, EnableLPIs */
            if ((r & 16U) != 0U)
                vits_set_propbaser(&vm[1], (v & 0x1FU) | rnd_gpa(r >> 8, PROP));
            else
                vm[1].arch.vgicr[(r >> 8) % VCPUS_PER_VM].ctlr = (u32)((v & 3U) != 0U);
            vits_lpis_enabled(&vm[1]);
            break;
        case 5:                                             /* lookups */
            /* callers pass only LPIs they keep state for */
            (void)vits_lpi_enabled(&vm[1], 8192U + (u32)v % VGIC_LPI_NR);
            (void)vits_lpi_prio(&vm[1], 8192U + (u32)(v >> 32) % VGIC_LPI_NR);
            if (vits_msi_vcpu(&vm[1], (u32)(r >> 8) & 7U, (u32)(v >> 8) & 7U) >=
                (u32)VCPUS_PER_VM)
                bad++;
            {
                /* sent to one vCPU at most, one the VM has */
                u32 n = (u32)(v >> 16) & 0x3FU, rows = 0U, lv = 99U;   /* the commands' LPIs */

                for (u32 c = 0; c < (u32)VCPUS_PER_VM; c++)
                    rows += (u32)((vm[1].arch.its.lpi_to[c][n / 64U] >> (n % 64U)) & 1U);
                if (rows > 1U || (vits_lpi_vcpu(&vm[1], 8192U + n, &lv) ? lv >= (u32)VCPUS_PER_VM
                                                                         : lv != 99U))
                    bad++;
                if (rows != 0U)
                    sent++;
            }
            (void)rd(((r >> 8) % VITS_SIZE) & ~7ULL);
            break;
        case 6:
        case 7:                                             /* an MSI */
            if (msi(&vm[1], ((r & 0xF0U) != 0U) ? DOORBELL : (DOORBELL + (r >> 60)),
                                (u32)(((r & 0x700U) != 0U) ? ((v >> 8) & 7U) : v),
                                (u32)(((r & 0x3800U) != 0U) ? ((r >> 16) & 7U) : (v >> 32))) == 0)
                msis++;
            break;
        default: {                                          /* a command at CWRITER */
            u64 op = ((r & 0x70U) != 0U) ? ops[(r >> 8) % sizeof(ops)] : (v & 0xFFU);
            u64 dev = (r >> 16) & 7U, ev = (v >> 8) & 7U;
            u64 lpi = 8192U + ((v >> 16) & 0x3FU) + (((v & 0x400000U) != 0U) ? VGIC_LPI_NR - 32U : 0U);
            u64 icid = (v >> 24) & 1U, rdb = (v >> 26) & 3U;
            u64 valid = ((v & 0x70000000U) != 0U) ? V : 0U;
            u64 d1 = (op == 0x08U) ? ((v >> 32) % 7U) : (ev | (lpi << 32));
            /* MAPD: the device's own ITT (at most 1 KB) seven times in eight */
            u64 itt = ITT + ((((v >> 40) & 7U) != 0U) ? (dev * 0x400U) : (((v >> 43) & 0x3FU) * 0x100U));
            u64 d2 = (op == 0x08U) ? itt : (icid | (rdb << 16));
            u64 w = rd(0x88) & 0x3FE0ULL;
            u64 qa = (rd(0x80) & 0xFFFFFFFFF000ULL) + w;

            if (qa >= RAM && qa + 32U <= RAM + RAM_SZ) {
                set(qa, op | (dev << 32));
                set(qa + 8, d1);
                set(qa + 16, d2 | valid);
                set(qa + 24, 0);
            }
            wr(0x88, (w + 32U) % (((rd(0x80) & 0xFFU) + 1U) * 0x1000U));
            break;
        }
        }
        if (injected != 0 && (inj_vcpu >= (u32)VCPUS_PER_VM || inj_intid < 8192U ||
                              inj_intid >= 8192U + VGIC_LPI_NR))
            bad++;
        injected = 0;
    }
    TEST_ASSERT(bad == 0U && bad_maps == maps0 && retarget_locked == 0 && wake_locked == 0);
    TEST_ASSERT(msis > 600U && retargets - rt0 > 4000 && wakes - w0 > 200 && sent > 100U);  /* it reaches the paths */
}

int main(void)
{
    vm[0].config = &vm_configs[0];
    vm[1].config = &cfg1;
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        vm[1].vcpu[i] = (struct vcpu){ .owner = &vm[1], .vcpu_idx = i };
    TEST_ASSERT(!vits_present(&vm[0]) && vits_present(&vm[1]));
    vits_mmio_init();
    TEST_ASSERT(handler != NULL && hctx == &vm[1]);
    vits_vm_init(&vm[1]);
    test_attrs();
    vits_vm_init(&vm[1]);

    /* Registers as Linux probes them. */
    TEST_ASSERT(rd(0x0) == (1ULL << 31 | 0x43BULL << 32));          /* quiescent, off */
    TEST_ASSERT((rd(0x8) & 1) == 1 && (rd(0x8) >> 4 & 0xF) == 7 &&
                (rd(0x8) >> 8 & 0x1F) == 15 && (rd(0x8) >> 13 & 0x1F) == 7);
    TEST_ASSERT((rd(0x100) >> 56 & 7) == 1 && (rd(0x108) >> 56 & 7) == 4 && rd(0x110) == 0);
    /* BASER: Type and Entry_Size stick, Indirect reads 0, the rest is the
     * guest's (Linux's "doesn't stick" check: write, read back equal). */
    wr(0x100, V | 1ULL << 62 | 0x2ULL << 56 | DEVT);
    TEST_ASSERT((rd(0x100) & ~ATTR) == (V | 1ULL << 56 | 7ULL << 48 | DEVT));
    wr(0x108, V | 7ULL << 48 | 4ULL << 56 | COLT);
    TEST_ASSERT((rd(0x108) & ~ATTR) == (V | 4ULL << 56 | 7ULL << 48 | COLT));
    wr(0x80, V | CMDQ);                                              /* one 4K page */
    TEST_ASSERT((rd(0x80) & ~ATTR) == (V | CMDQ) && rd(0x90) == 0);
    wr32(0x0, 1);                                                    /* enable */
    TEST_ASSERT((rd(0x0) & 1) == 1);
    /* An enabled ITS keeps its tables. */
    wr(0x100, V | 0x1234000ULL);
    TEST_ASSERT((rd(0x100) & 0xFFFFFFFFF000ULL) == DEVT);
    vits_set_propbaser(&vm[1], PROP | 13);                           /* 14 ID bits */
    vm[1].arch.vgicr[1].ctlr = 1;                                    /* EnableLPIs on vCPU1 */

    /* The mappings, written into guest memory where the tables say. */
    MAPD(8, 5, ITT, V);
    TEST_ASSERT(mem(DEVT + 8 * 8) == (V | ITT | 4));
    /* a 1-vCPU VM has no redistributor 1 to map a collection to */
    struct vm_config one = cfg1;
    one.nr_vcpus = 1;
    vm[1].config = &one;
    MAPC(0, 1, V);
    TEST_ASSERT(mem(COLT) == 0 && errs() == 1);
    SYNC(1);
    TEST_ASSERT(errs() == 2);
    /* nor does an entry the guest wrote into the table itself name one */
    set(COLT, V | 1);
    MAPTI(8, 3, 8200, 0);
    TEST_ASSERT(msi(&vm[1], DOORBELL, 3, 8) == VITS_ENODEV && injected == 0);
    set(COLT, 0);
    vm[1].config = &cfg1;
    vm[1].arch.its.cmd_err = 0;
    vm[1].arch.its.dropped = 0;
    MAPC(0, 1, V);
    TEST_ASSERT(mem(COLT) == (V | 1));
    MAPTI(8, 3, 8200, 0);
    TEST_ASSERT(mem(ITT + 3 * 8) == (V | 8200));
    TEST_ASSERT(rd(0x90) == q && errs() == 0);                       /* CREADR caught up */

    /* Translation: the LPI goes pending on the collection's vCPU whatever
     * its configuration; the cached enable follows INV. */
    TEST_ASSERT(msi(&vm[1], DOORBELL, 3, 8) == 0 && injected == 1 &&
                inj_vcpu == 1 && inj_intid == 8200);
    TEST_ASSERT(!vits_lpi_enabled(&vm[1], 8200));
    ram[PROP - RAM + 8200 - 8192] = 0xA1;
    TEST_ASSERT(!vits_lpi_enabled(&vm[1], 8200));                    /* cached */
    int r = reprios;
    INV(8, 3);
    TEST_ASSERT(vits_lpi_enabled(&vm[1], 8200) && reprios == r + 1);
    ram[PROP - RAM + 8201 - 8192] = 0x01;
    INVALL(0);
    TEST_ASSERT(vits_lpi_enabled(&vm[1], 8201) && vm[1].arch.its.lpi_cfg[8] == 0xA1 &&
                reprios == r + 2);

    /* Drops: counted, ENODEV; a wrong doorbell or a VM with no vITS: EINVAL. */
    u32 dropped = vm[1].arch.its.dropped;
    TEST_ASSERT(msi(&vm[1], DOORBELL, 4, 8) == VITS_ENODEV);     /* unmapped event */
    TEST_ASSERT(msi(&vm[1], DOORBELL, 32, 8) == VITS_ENODEV);    /* past its ITT */
    TEST_ASSERT(msi(&vm[1], DOORBELL, 3, 9) == VITS_ENODEV);     /* unmapped device */
    TEST_ASSERT(msi(&vm[1], DOORBELL, 3, 256) == VITS_ENODEV);   /* past Devbits */
    TEST_ASSERT(vm[1].arch.its.dropped == dropped + 4 && injected == 1);
    TEST_ASSERT(msi(&vm[1], DOORBELL + 4, 3, 8) == VITS_EINVAL);
    TEST_ASSERT(msi(&vm[0], DOORBELL, 3, 8) == VITS_EINVAL);
    /* A redistributor without EnableLPIs takes none. */
    MAPC(1, 0, V);
    MAPTI(8, 5, 8202, 1);
    TEST_ASSERT(msi(&vm[1], DOORBELL, 5, 8) == VITS_ENODEV);
    vm[1].arch.vgicr[0].ctlr = 1;
    TEST_ASSERT(msi(&vm[1], DOORBELL, 5, 8) == 0 && inj_vcpu == 0);
    /* The Collection table is guest memory: an entry rewritten there to a
     * vCPU the VM does not have is dropped, never indexed. */
    int before = injected;
    for (u64 cpu = VCPUS_PER_VM; cpu < 64; cpu++) {
        set(COLT + 8, V | cpu);
        TEST_ASSERT(msi(&vm[1], DOORBELL, 5, 8) == VITS_ENODEV && injected == before);
    }
    set(COLT + 8, V | 0);

    /* MAPI: the EventID is the LPI. */
    MAPD(9, 14, ITT2, V);
    MAPI(9, 8195, 0);
    TEST_ASSERT(msi(&vm[1], DOORBELL, 8195, 9) == 0 && inj_intid == 8195);
    MAPI(9, 100, 0);                                                 /* not an LPI */
    TEST_ASSERT(errs() == 1);

    /* Where each LPI was last sent: 8200 to vCPU1 (collection 0), 8202 to
     * vCPU0 (collection 1), 8195 to vCPU1; 100 was refused. */
    u32 lv = 7U;
    TEST_ASSERT(vits_lpi_vcpu(&vm[1], 8200, &lv) && lv == 1U);
    TEST_ASSERT(vits_lpi_vcpu(&vm[1], 8202, &lv) && lv == 0U);
    TEST_ASSERT(vits_lpi_vcpu(&vm[1], 8195, &lv) && lv == 1U);
    lv = 7U;
    TEST_ASSERT(!vits_lpi_vcpu(&vm[1], 8201, &lv) && lv == 7U);      /* never mapped */
    vm[1].arch.vgicr[1].ctlr = 0;                                    /* no EnableLPIs */
    TEST_ASSERT(!vits_lpi_vcpu(&vm[1], 8200, &lv) && lv == 7U);
    vm[1].arch.vgicr[1].ctlr = 1;
    MAPTI(8, 4, 8201, 7);                                            /* collection 7 unmapped */
    TEST_ASSERT(mem(ITT + 4 * 8) == (V | 7ULL << 32 | 8201) && !vits_lpi_vcpu(&vm[1], 8201, &lv));
    DISCARD(8, 4);

    /* DISCARD: the mapping and its pending state go. */
    vm[1].arch.its.lpi_pend[1][0] = 1ULL << 8;                       /* 8200 pending */
    DISCARD(8, 3);
    TEST_ASSERT(mem(ITT + 3 * 8) == 0 && vm[1].arch.its.lpi_pend[1][0] == 0);
    TEST_ASSERT(!vits_lpi_vcpu(&vm[1], 8200, &lv) && lv == 7U);      /* sent nowhere now */
    TEST_ASSERT(msi(&vm[1], DOORBELL, 3, 8) == VITS_ENODEV);
    DISCARD(8, 3);                                                   /* nothing there */
    TEST_ASSERT(errs() == 2);

    /* MOVI. Event 5 of device 8 (LPI 8202, bit 10) is on
     * collection 1 (vCPU0); collection 0 is vCPU1. The ITE takes the new
     * ICID, a pending LPI moves with it, and the passed-through MSIs are
     * retargeted after the lock is dropped, seeing the new vCPU. */
    TEST_ASSERT(vits_msi_vcpu(&vm[1], 8, 5) == 0);
    TEST_ASSERT(vits_msi_vcpu(&vm[1], 8, 3) == 0 && vits_msi_vcpu(&vm[1], 9, 5) == 0 &&
                vits_msi_vcpu(&vm[1], 300, 5) == 0);                 /* nowhere: vCPU0 */
    int r0 = retargets;
    rt_dev = 8;
    rt_ev = 5;
    vm[1].arch.its.lpi_pend[0][0] = 1ULL << 10;
    int mw = wakes, mk = reprios;
    MOVI(8, 5, 0);
    /* flushed and woken once, the new vCPU alone, the lock free */
    TEST_ASSERT(reprios == mk + 1 && reprio_mask == 2U && "MOVI of a pending LPI: one kick, its target's");
    TEST_ASSERT(wakes == mw + 1 && wake_vcpu == 1U && wake_locked == 0 && "MOVI of a pending LPI: its target woken");
    TEST_ASSERT(errs() == 2 && mem(ITT + 5 * 8) == (V | 8202));
    TEST_ASSERT(vm[1].arch.its.lpi_pend[0][0] == 0 && vm[1].arch.its.lpi_pend[1][0] == 1ULL << 10);
    TEST_ASSERT(retargets == r0 + 1 && retarget_locked == 0 && rt_vcpu == 1);
    TEST_ASSERT(vits_msi_vcpu(&vm[1], 8, 5) == 1);
    TEST_ASSERT(vits_lpi_vcpu(&vm[1], 8202, &lv) && lv == 1U);      /* MOVI sent it on */
    TEST_ASSERT(msi(&vm[1], DOORBELL, 5, 8) == 0 && inj_vcpu == 1 && inj_intid == 8202);
    /* Not pending: nothing pends on the new vCPU. */
    vm[1].arch.its.lpi_pend[1][0] = 0;
    mw = wakes;
    mk = reprios;
    MOVI(8, 5, 1);
    TEST_ASSERT(reprios == mk && wakes == mw && "MOVI of nothing pending: no kick, no wake");
    TEST_ASSERT(mem(ITT + 5 * 8) == (V | 1ULL << 32 | 8202) && rt_vcpu == 0 &&
                vm[1].arch.its.lpi_pend[0][0] == 0 && vm[1].arch.its.lpi_pend[1][0] == 0);
    /* Refused, ITE kept, nothing retargeted: an unmapped event, an unmapped
     * new collection, an unmapped old one. */
    MAPC(2, 0, 0);
    r0 = retargets;
    MOVI(8, 4, 0);
    MOVI(8, 5, 2);
    TEST_ASSERT(errs() == 4 && mem(ITT + 5 * 8) == (V | 1ULL << 32 | 8202) && retargets == r0);
    MAPC(1, 0, 0);
    r0 = retargets;
    MOVI(8, 5, 0);
    TEST_ASSERT(errs() == 5 && mem(ITT + 5 * 8) == (V | 1ULL << 32 | 8202) && retargets == r0);
    /* MAPC and MAPTI retarget too: a collection remapped, an event mapped
     * again; INV, INVALL, SYNC and DISCARD do not. */
    MAPC(1, 1, V);
    TEST_ASSERT(retargets == r0 + 1 && rt_vcpu == 1);
    MAPTI(8, 5, 8202, 0);
    TEST_ASSERT(retargets == r0 + 2 && rt_vcpu == 1);
    INV(8, 5);
    INVALL(0);
    SYNC(0);
    MAPTI(8, 6, 8203, 0);
    DISCARD(8, 6);
    TEST_ASSERT(retargets == r0 + 3 && errs() == 5);
    MAPC(1, 0, V);
    MAPTI(8, 5, 8202, 1);
    TEST_ASSERT(vits_msi_vcpu(&vm[1], 8, 5) == 0 && retargets == r0 + 5);
    /* MAPD V=0 unmaps the whole device; MAPC V=0 the collection. */
    MAPD(9, 14, 0, 0);
    TEST_ASSERT(msi(&vm[1], DOORBELL, 8195, 9) == VITS_ENODEV);
    MAPC(1, 0, 0);
    TEST_ASSERT(msi(&vm[1], DOORBELL, 5, 8) == VITS_ENODEV);

    /* INT: the event's LPI pends on its collection's vCPU, which is
     * flushed and woken once the lock is free; CLEAR takes it back. Event 7
     * of device 8 (LPI 8204, bit 12) on collection 0 (vCPU1). */
    MAPTI(8, 7, 8204, 0);
    int w0 = wakes, rp0 = reprios;
    u32 e1 = errs();
    vm[1].arch.its.lpi_pend[0][0] = 0;
    vm[1].arch.its.lpi_pend[1][0] = 0;
    INT(8, 7);
    TEST_ASSERT(errs() == e1 && vm[1].arch.its.lpi_pend[1][0] == 1ULL << 12 &&
                vm[1].arch.its.lpi_pend[0][0] == 0);
    TEST_ASSERT(reprios == rp0 + 1 && reprio_mask == 2U && wakes == w0 + 1 && wake_vcpu == 1 &&
                wake_locked == 0);
    CLEAR(8, 7);
    TEST_ASSERT(errs() == e1 && vm[1].arch.its.lpi_pend[1][0] == 0 && wakes == w0 + 1);
    /* Refused, nothing pends or wakes: no EnableLPIs on the target, an
     * unmapped collection (event 5 is on 1), an unmapped event. */
    vm[1].arch.vgicr[1].ctlr = 0;
    INT(8, 7);
    vm[1].arch.vgicr[1].ctlr = 1;
    INT(8, 5);
    INT(8, 4);
    CLEAR(8, 4);
    TEST_ASSERT(errs() == e1 + 4 && vm[1].arch.its.lpi_pend[1][0] == 0 &&
                vm[1].arch.its.lpi_pend[0][0] == 0 && wakes == w0 + 1);
    /* CLEAR of an LPI pending by other means (an MSI), and INT then
     * CLEAR in one queue write: nothing left pending. */
    vm[1].arch.its.lpi_pend[1][0] = 1ULL << 12;
    CLEAR(8, 7);
    TEST_ASSERT(vm[1].arch.its.lpi_pend[1][0] == 0);
    set(CMDQ + q, 0x03 | 8ULL << 32);
    set(CMDQ + q + 8, 7);
    set(CMDQ + q + 16, 0);
    set(CMDQ + q + 24, 0);
    set(CMDQ + (q + 32) % 0x1000, 0x04 | 8ULL << 32);
    set(CMDQ + (q + 32) % 0x1000 + 8, 7);
    set(CMDQ + (q + 32) % 0x1000 + 16, 0);
    set(CMDQ + (q + 32) % 0x1000 + 24, 0);
    q = (q + 64) % 0x1000;
    wr(0x88, q);
    TEST_ASSERT(errs() == e1 + 4 && vm[1].arch.its.lpi_pend[1][0] == 0 && wakes == w0 + 2);
    DISCARD(8, 7);

    /* Unknown, malformed commands and a MOVI, INT or CLEAR of nothing
     * are skipped, counted, and the queue goes on. */
    u32 e0 = errs();
    cmd(0x01, 0, 0);
    cmd(0x03, 0, 0);
    cmd(0x04, 0, 0);
    MAPC(2, 2, V);                                                   /* no vCPU 2 */
    MAPD(8, 17, ITT, V);                                             /* > 16 EventID bits */
    MAPTI(8, 6, 16384, 0);                                           /* past the LPIs */
    MAPTI(8, 6, 8191, 0);                                            /* below them */
    SYNC(5);
    TEST_ASSERT(errs() == e0 + 8 && rd(0x90) == q);
    SYNC(1);
    TEST_ASSERT(errs() == e0 + 8);

    /* ---- R3: hostile table addresses never leave the VM's RAM. ---- */
    TEST_ASSERT(bad_maps == 0);
    int m0 = maps;
    /* ITT outside the RAM window, in the window but not mapped, and mapped
     * to a page that is not the Service VM's: each refused before any map. */
    e0 = errs();
    MAPD(10, 5, 0x80000000ULL, V);                                   /* the DTE itself is fine */
    MAPTI(10, 0, 8200, 0);
    MAPD(10, 5, RAM + MAPPED + 0x1000, V);
    MAPTI(10, 0, 8200, 0);
    MAPD(10, 5, FOREIGN, V);
    MAPTI(10, 0, 8200, 0);
    TEST_ASSERT(errs() == e0 + 3 && bad_maps == 0);
    TEST_ASSERT(msi(&vm[1], DOORBELL, 0, 10) == VITS_ENODEV && bad_maps == 0);
    /* Device and Collection tables moved outside RAM, to a BAR the DM
     * backs (mapped by Stage-2, outside the RAM window) and past it. */
    wr32(0x0, 0);
    wr(0x100, V | 0x10000000ULL);
    wr(0x108, V | (RAM + RAM_SZ - 0x1000) | 1);                      /* 2 pages: 2nd past RAM */
    wr32(0x0, 1);
    e0 = errs();
    MAPD(8, 5, ITT, V);
    MAPC(600, 0, V);                                                 /* in page 2: outside */
    MAPC(1100, 0, V);                                                /* past Size */
    TEST_ASSERT(errs() == e0 + 3 && bad_maps == 0);
    /* Past the table's Size, though inside mapped RAM: refused as well. */
    wr32(0x0, 0);
    wr(0x108, V | COLT);                                             /* Size 0: 512 entries */
    wr32(0x0, 1);
    e0 = errs();
    MAPC(600, 0, V);
    TEST_ASSERT(errs() == e0 + 1 && bad_maps == 0);
    /* PROPBASER outside: everything reads as disabled. */
    vits_set_propbaser(&vm[1], 0x7FFFF000ULL | 13);
    int f = refills, rp = reprios;
    vits_lpis_enabled(&vm[1]);
    TEST_ASSERT(!vits_lpi_enabled(&vm[1], 8200) && bad_maps == 0);
    TEST_ASSERT(refills == f + 1 && reprios == rp);                  /* pending only */
    /* PROPBASER IDbits smaller than the LPI: disabled without a read. */
    vits_set_propbaser(&vm[1], PROP | 12);                           /* 13 bits: < 8192 */
    vits_lpis_enabled(&vm[1]);
    TEST_ASSERT(!vits_lpi_enabled(&vm[1], 8201));
    /* The command queue itself outside RAM; CWRITER past its end. */
    wr32(0x0, 0);
    wr(0x80, V | 0x20000000ULL);
    wr(0x88, 0);                                                     /* as Linux, before enabling */
    TEST_ASSERT(rd(0x90) == 0);
    wr32(0x0, 1);
    e0 = errs();
    q = 0;
    wr(0x88, 64);
    TEST_ASSERT(errs() == e0 + 2 && rd(0x90) == 64 && bad_maps == 0);
    wr(0x88, 0x2000);                                                /* one page: 0x1000 */
    TEST_ASSERT(errs() == e0 + 3 && bad_maps == 0);
    TEST_ASSERT(maps > m0);                                          /* the RAM ones still ran */

    /* GITS_TRANSLATER: a CPU write has no DeviceID; ignored. */
    injected = 0;
    wr32(GITS_TRANSLATER, 3);
    TEST_ASSERT(injected == 0);

    /* a static VM given a PCI function has a vITS, one without
     * none; its tables must be in its own RAM, not merely in a Service VM
     * page. */
    struct vm plain = { .config = &cfg_static_nopt };
    TEST_ASSERT(!vits_present(&plain));
    vm[1].config = &cfg_static;
    TEST_ASSERT(vits_present(&vm[1]));
    vm[1].arch.its.lpi_to[0][0] = 1ULL;                              /* the last VM's */
    vits_vm_init(&vm[1]);
    TEST_ASSERT(!vits_lpi_vcpu(&vm[1], 8192, &lv));                  /* a new VM sent none */
    wr(0x80, V | CMDQ);
    wr(0x100, V | DEVT);                                             /* outside its RAM */
    q = 0;
    wr32(0x0, 1);
    set(DEVT + 8 * 8, 0);                                            /* the earlier MAPD's */
    e0 = errs();
    MAPD(8, 5, ITT, V);
    TEST_ASSERT(errs() == e0 + 1 && mem(DEVT + 8 * 8) == 0 && bad_maps == 0);
    wr32(0x0, 0);
    wr(0x100, V | (RAM + 0x50000));                                  /* inside */
    wr32(0x0, 1);
    MAPD(8, 5, ITT, V);
    TEST_ASSERT(errs() == e0 + 1 && mem(RAM + 0x50000 + 8 * 8) == (V | ITT | 4));

    test_fuzz();

    printf("vits %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
