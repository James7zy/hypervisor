/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "smmu": VM1 drives QEMU's edu device,
 * whose DMA goes through the SMMUv3 with VM1's domain (IPA 0x40200000 +
 * 2 MB -> PA 0xC0200000). VM1 is given the function: its configuration
 * space answers through the hypervisor's trapped ECAM, and its BAR, which
 * the hypervisor placed, is mapped GPA = HPA.
 *
 *   0. configuration space: edu's ID, BAR0 where the hypervisor put it,
 *      its size mask; a write moving it onto VM0's BAR is dropped; the
 *      host bridge, VM0's function, the extended space read all ones.
 *   1. inside the domain: RAM -> edu buffer -> RAM; the copy must arrive.
 *   2. outside: aim the copy at PA_OF(dst), dst's own backing address.
 *      Untranslated (SMMU bypass, or no SMMU) it would land in dst; through
 *      the domain that IOVA is unmapped, so dst stays untouched and the
 *      hypervisor reports the fault (the gate expects its line).
 *   3. VM0's function through VM1's window: its BAR moved onto VM1's and
 *      its decoding turned off -- both writes must be dropped.
 *   VM1, a static VM given a PCI function, has a vITS (its
 *   MSIs' translator): the ITS frame answers as one.
 *   4. the vITS end to end: VM1 builds its LPI tables and ITS tables,
 *      maps edu's event 0 to LPI 8192 and points edu's MSI at the
 *      translator; an edu interrupt arrives as that LPI. Then at 0xA0
 *      under PMR 0x90 it is held, still held after the configuration
 *      table says 0x80, and taken -- before the mask opens -- once INV
 *      makes the ITS read it again. The table back at 0xA0, INVALL must
 *      reread it (held again under 0x90). After DISCARD edu's MSI must
 *      be dropped; mapped again with MAPTI, it must arrive. Then VM1's
 *      vCPU1 comes up (PSCI CPU_ON) with LPIs on; MOVI to its collection
 *      must deliver edu's next interrupt there, MOVI back to vCPU0.
 *      Moved to vCPU1 again and held there by its PMR (in its list
 *      registers), the LPI must survive vCPU1's CPU_OFF and arrive once
 *      vCPU1 is back on. INT must make it pending there with no MSI;
 *      moved back to vCPU0, INT then CLEAR in one CWRITER move must
 *      leave nothing to take. Last, as Linux takes a CPU down: listed on
 *      vCPU1, moved to vCPU0 by MOVI, the LPI must reach vCPU0 when
 *      vCPU1 goes off, vCPU1 staying off.
 * SMMU_BRIDGE: the same with VM1's edu behind a PCIe root port.
 * VM0 runs smmu_unassigned: a second edu at 00:03.0 whose StreamID nobody
 * was given, driven raw (its ECAM page and BAR are device windows). VM0's
 * RAM is identity-mapped, so an untranslated copy would arrive in its own
 * RAM; the aborting default STE must stop it. A second later it checks
 * that step 3 left its function alone.
 */
#include "../svm_lib.h"

#define ECAM_BASE 0x3f000000UL
#define OTHER     (ECAM_BASE + (0x18UL << 12))      /* 00:03.0, VM0's */
/* 00:02.0 -- behind the root port too, VM1 sees its edu
 * there, at the port's slot (host 01:00.0, StreamID 0x100). */
#define VM1_ECAM  (ECAM_BASE + (0x10UL << 12))
#ifdef SMMU_BRIDGE
/* its BAR in the port's window, after bus 0's BARs. */
#define VM1_BAR   0x10200000UL
#define VM0_BAR   0x10000000UL
#else
#define VM1_BAR   0x10000000UL                      /* the hypervisor placed it */
#define VM0_BAR   0x10100000UL
#endif
#ifdef SMMU_UNASSIGNED
#define ECAM      OTHER
#define BAR       VM0_BAR
#else
#define ECAM      VM1_ECAM
#define BAR       VM1_BAR
#endif
#define PA_OF(a)  ((a) - 0x40200000UL + 0xC0200000UL)
#define EDU_BUF   0x40000UL                         /* the device's own buffer */
#define SRC       0x40300000UL                      /* inside VM1's 2 MB */
#define DST       0x40301000UL
#define DST_OUT   0x40302000UL
#define ITS       0x08080000UL                      /* the vITS frame */

static unsigned int r32(unsigned long a) { return *(volatile unsigned int *)a; }
static void w32(unsigned long a, unsigned int v) { *(volatile unsigned int *)a = v; }
static unsigned long r64(unsigned long a) { return *(volatile unsigned long *)a; }
static void w64(unsigned long a, unsigned long v) { *(volatile unsigned long *)a = v; }

static void wait_ms(unsigned long ms)
{
    unsigned long start, now, freq;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(start) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    do
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
    while (now - start < freq / 1000UL * ms);
}

/* One edu DMA (cmd bit 1: buffer -> RAM); it runs from a 100 ms timer. */
static int dma(unsigned long src, unsigned long dst, unsigned long cmd)
{
    w64(BAR + 0x80, src);
    w64(BAR + 0x88, dst);
    w64(BAR + 0x90, 8);
    w64(BAR + 0x98, cmd | 1UL);
    for (unsigned long n = 0; n < 2000000000UL; n++)
        if ((r64(BAR + 0x98) & 1UL) == 0UL)
            return 0;
    return -1;
}

#ifndef SMMU_UNASSIGNED
/* Step 4's memory, in VM1's 2 MB past the DMA buffers. */
#define GICR      0x080A0000UL                      /* vCPU0's RD frame */
#define LPI_CFG   0x40340000UL                      /* PROPBASER, 2 pages */
#define LPI_PEND  0x40350000UL                      /* PENDBASER, 64 KB aligned */
#define ITS_DEV   0x40360000UL                      /* BASER0, one page */
#define ITS_COLL  0x40361000UL                      /* BASER1, one page */
#define ITS_ITT   0x40362000UL
#define ITS_CMDQ  0x40363000UL                      /* CBASER, one page */
#define LPI_PEND1 0x40370000UL                      /* vCPU1's PENDBASER */
#define GICR1     (GICR + 0x20000UL)                /* vCPU1's RD frame */
#define LPI       8192U
#define DEVID     0x10U                             /* 00:02.0, edu as VM1 sees it */
#define VALID     (1UL << 63)

static volatile unsigned int g_lpi;
static volatile unsigned int g_lpi1;                /* of them, taken by vCPU1 */
static volatile unsigned int g_sec;                 /* vCPU1 is up */
static volatile unsigned int g_hold;                /* vCPU1's step, vCPU0 sets it */
static unsigned long g_cmd;                         /* CWRITER, bytes */

void svm_irq_handler(void)
{
    unsigned long iar;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    if ((iar & 0xFFFFFFUL) == LPI) {
        unsigned long mpidr;

        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        if ((mpidr & 0xFFUL) == 1UL)
            g_lpi1++;
        __asm__ volatile("dmb ish" ::: "memory");   /* g_lpi1 seen before g_lpi */
        g_lpi++;
    }
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(iar));
}

/* One ITS command, queued; the vITS runs it when CWRITER moves. */
static void its_queue(unsigned long d0, unsigned long d1, unsigned long d2)
{
    w64(ITS_CMDQ + g_cmd, d0);
    w64(ITS_CMDQ + g_cmd + 8, d1);
    w64(ITS_CMDQ + g_cmd + 16, d2);
    w64(ITS_CMDQ + g_cmd + 24, 0);
    g_cmd += 32;
}

static void its_cmd(unsigned long d0, unsigned long d1, unsigned long d2)
{
    its_queue(d0, d1, d2);
    __asm__ volatile("dsb sy" ::: "memory");
    w64(ITS + 0x88, g_cmd);                         /* GITS_CWRITER */
}

static void set_pmr(unsigned long pmr)
{
    __asm__ volatile("msr ICC_PMR_EL1, %0\n\tisb" :: "r"(pmr));
}

/* Wait up to `ms` for the LPI count to pass `n`. */
static int lpi_after(unsigned int n, unsigned long ms)
{
    for (unsigned long i = 0; i < ms && g_lpi == n; i++)
        wait_ms(1);
    return g_lpi != n;
}

/* vCPU1: its own LPIs on (the configuration table is the VM's), then idle. */
static void sec_main(void) __attribute__((used));
static void sec_main(void)
{
    for (unsigned long a = LPI_PEND1; a < LPI_PEND1 + 0x800UL; a += 8)
        w64(a, 0);
    svm_gic_el1_init();
    w64(GICR1 + 0x78, LPI_PEND1);                   /* PENDBASER */
    w32(GICR1, r32(GICR1) | 1U);                    /* EnableLPIs */
    __asm__ volatile("msr daifclr, #2\n\tisb");
    g_sec = 1U;
    for (;;) {
        if (g_hold == 1U) {
            set_pmr(0x90UL);
            g_hold = 2U;
        } else if (g_hold == 3U) {
            svm_hvc(0x84000002UL, 0);               /* PSCI CPU_OFF */
        }
    }
}

static unsigned char sec_stack[0x2000] __attribute__((aligned(16), used));

extern char smmu_sec_entry[];
__asm__(
    ".global smmu_sec_entry\n"
    "smmu_sec_entry:\n"
    "   msr daifset, #0xf\n"
    "   ldr x0, =sec_stack + 0x2000\n"
    "   mov sp, x0\n"
    "   b sec_main\n"
);

/* Step 4; 0 if all holds, else the number of the first check that did not. */
static int vits_lpi(void)
{
    unsigned int cap = r32(ECAM + 0x34) & 0xFCU, n;

    while (cap != 0U && (r32(ECAM + cap) & 0xFFU) != 0x05U)     /* MSI */
        cap = (r32(ECAM + cap) >> 8) & 0xFCU;
    if (cap == 0U)
        return 1;
    for (unsigned long a = LPI_CFG; a < LPI_CFG + 0x2000UL; a += 8)
        w64(a, 0);
    for (unsigned long a = LPI_PEND; a < LPI_PEND + 0x800UL; a += 8)
        w64(a, 0);
    *(volatile unsigned char *)LPI_CFG = 0xA1U;     /* priority 0xA0, enabled */
    __asm__ volatile("dsb sy" ::: "memory");
    svm_gic_el1_init();
    w64(GICR + 0x70, LPI_CFG | 13UL);               /* PROPBASER: 14 ID bits */
    w64(GICR + 0x78, LPI_PEND);                     /* PENDBASER */
    w32(GICR, r32(GICR) | 1U);                      /* GICR_CTLR.EnableLPIs */
    w64(ITS + 0x100, VALID | ITS_DEV);              /* BASER0: Device table */
    w64(ITS + 0x108, VALID | ITS_COLL);             /* BASER1: Collection table */
    w64(ITS + 0x80, VALID | ITS_CMDQ);              /* CBASER */
    w32(ITS, 1U);                                   /* GITS_CTLR.Enabled */
    its_cmd(0x08UL | ((unsigned long)DEVID << 32), 0, VALID | ITS_ITT);   /* MAPD, 1 bit */
    its_cmd(0x09UL, 0, VALID);                                          /* MAPC 0 -> vCPU0 */
    its_cmd(0x0AUL | ((unsigned long)DEVID << 32), (unsigned long)LPI << 32, 0); /* MAPTI */
    its_cmd(0x05UL, 0, 0);                                              /* SYNC vCPU0 */
    if (r64(ITS + 0x90) != g_cmd)                   /* GITS_CREADR: all consumed */
        return 2;
    w32(ECAM + cap + 4, (unsigned int)(ITS + 0x10040UL));   /* GITS_TRANSLATER */
    w32(ECAM + cap + 8, 0);
    w32(ECAM + cap + ((r32(ECAM + cap) & (0x80U << 16)) != 0U ? 0xC : 8), 0);  /* data: event 0 */
    w32(ECAM + cap, r32(ECAM + cap) | (1U << 16));  /* MSI Enable */
    __asm__ volatile("msr daifclr, #2\n\tisb");

    n = g_lpi;
    w32(BAR + 0x60, 1U);                            /* edu: raise its interrupt */
    if (!lpi_after(n, 200))
        return 3;
    w32(BAR + 0x64, 1U);                            /* and acknowledge it */

    set_pmr(0x90UL);
    n = g_lpi;
    w32(BAR + 0x60, 1U);
    if (lpi_after(n, 100))
        return 4;                                   /* 0xA0 came in under 0x90 */
    *(volatile unsigned char *)LPI_CFG = 0x81U;     /* priority 0x80, no INV yet */
    __asm__ volatile("dsb sy" ::: "memory");
    if (lpi_after(n, 100))
        return 5;                                   /* the ITS did not cache it */
    its_cmd(0x0CUL | ((unsigned long)DEVID << 32), 0, 0);   /* INV event 0 */
    if (!lpi_after(n, 200))
        return 6;                                   /* still held after INV */
    set_pmr(0xFFUL);
    wait_ms(10);
    w32(BAR + 0x64, 1U);
    if (g_lpi != n + 1U)
        return 7;

    *(volatile unsigned char *)LPI_CFG = 0xA1U;     /* back to 0xA0 */
    __asm__ volatile("dsb sy" ::: "memory");
    its_cmd(0x0DUL, 0, 0);                          /* INVALL collection 0 */
    set_pmr(0x90UL);
    n = g_lpi;
    w32(BAR + 0x60, 1U);
    if (lpi_after(n, 100))
        return 8;                                   /* INVALL left it at 0x80 */
    set_pmr(0xFFUL);
    if (!lpi_after(n, 200))
        return 9;
    w32(BAR + 0x64, 1U);

    its_cmd(0x0FUL | ((unsigned long)DEVID << 32), 0, 0);   /* DISCARD event 0 */
    n = g_lpi;
    w32(BAR + 0x60, 1U);
    if (lpi_after(n, 100))
        return 10;                                  /* still translated */
    w32(BAR + 0x64, 1U);
    its_cmd(0x0AUL | ((unsigned long)DEVID << 32), (unsigned long)LPI << 32, 0); /* MAPTI */
    w32(BAR + 0x60, 1U);
    if (!lpi_after(n, 200))
        return 11;                                  /* not back after MAPTI */
    w32(BAR + 0x64, 1U);
    wait_ms(10);
    if (g_lpi != n + 1U)
        return 12;

    if (svm_hvc4(0xC4000003UL, 1UL, (unsigned long)smmu_sec_entry, 0UL) != 0UL)
        return 13;                                  /* PSCI CPU_ON vCPU1 */
    for (unsigned long i = 0; i < 1000UL && g_sec == 0U; i++)
        wait_ms(1);
    if (g_sec == 0U)
        return 13;
    its_cmd(0x09UL, 0, VALID | (1UL << 16) | 1UL);  /* MAPC 1 -> vCPU1 */
    its_cmd(0x01UL | ((unsigned long)DEVID << 32), 0, 1UL);   /* MOVI event 0 -> 1 */
    its_cmd(0x05UL, 0, 1UL << 16);                  /* SYNC vCPU1 */
    n = g_lpi;
    w32(BAR + 0x60, 1U);
    if (!lpi_after(n, 200) || g_lpi1 != 1U)
        return 14;                                  /* not taken by vCPU1 */
    w32(BAR + 0x64, 1U);
    its_cmd(0x01UL | ((unsigned long)DEVID << 32), 0, 0);     /* MOVI back -> 0 */
    its_cmd(0x05UL, 0, 0);                          /* SYNC vCPU0 */
    n = g_lpi;
    w32(BAR + 0x60, 1U);
    if (!lpi_after(n, 200) || g_lpi1 != 1U)
        return 15;                                  /* not back on vCPU0 */
    w32(BAR + 0x64, 1U);
    wait_ms(10);
    if (g_lpi != n + 1U)
        return 15;

    its_cmd(0x01UL | ((unsigned long)DEVID << 32), 0, 1UL);   /* MOVI -> vCPU1 */
    g_hold = 1U;
    for (unsigned long i = 0; i < 1000UL && g_hold != 2U; i++)
        wait_ms(1);
    n = g_lpi;
    w32(BAR + 0x60, 1U);
    wait_ms(50);
    /* Held, which does not show it is listed rather than waiting in the
     * pending set: the mutation (the CPU_OFF path dropping LPIs) does. */
    if (g_hold != 2U || g_lpi != n)
        return 16;                                  /* not held by vCPU1's PMR */
    g_hold = 3U;
    for (unsigned long i = 0; i < 1000UL && svm_hvc4(0xC4000004UL, 1UL, 0, 0) != 1UL; i++)
        wait_ms(1);
    if (svm_hvc4(0xC4000004UL, 1UL, 0, 0) != 1UL)   /* AFFINITY_INFO: OFF */
        return 17;
    g_hold = 0U;
    if (svm_hvc4(0xC4000003UL, 1UL, (unsigned long)smmu_sec_entry, 0UL) != 0UL)
        return 17;
    if (!lpi_after(n, 1000) || g_lpi1 != 2U)
        return 18;                                  /* lost at CPU_OFF */
    w32(BAR + 0x64, 1U);
    wait_ms(10);
    if (g_lpi != n + 1U)
        return 18;

    /* INT makes event 0 pending with no MSI: taken on vCPU1, where it is
     * mapped. Moved back to vCPU0, INT then CLEAR in one CWRITER move
     * leaves nothing to take: vCPU0 is the one trapped in that write, so
     * nothing lists the LPI between the two (on vCPU1 its time slice
     * could). */
    n = g_lpi;
    its_cmd(0x03UL | ((unsigned long)DEVID << 32), 0, 0);   /* INT */
    if (!lpi_after(n, 200) || g_lpi1 != 3U)
        return 20;
    its_cmd(0x01UL | ((unsigned long)DEVID << 32), 0, 0);   /* MOVI -> vCPU0 */
    its_cmd(0x05UL, 0, 0);                                  /* SYNC vCPU0 */
    n = g_lpi;
    its_queue(0x03UL | ((unsigned long)DEVID << 32), 0, 0);
    its_cmd(0x04UL | ((unsigned long)DEVID << 32), 0, 0);   /* CLEAR */
    wait_ms(50);
    if (g_lpi != n || r64(ITS + 0x90) != g_cmd)
        return 21;
    its_cmd(0x03UL | ((unsigned long)DEVID << 32), 0, 0);
    if (!lpi_after(n, 200) || g_lpi1 != 3U)
        return 22;
    wait_ms(10);
    if (g_lpi != n + 1U)
        return 22;

    /* As Linux takes a CPU down: its LPI is moved away (MOVI), then the
     * CPU goes off. Listed on vCPU1 and held by its PMR, the LPI stays in
     * vCPU1's list registers across the MOVI; at the CPU_OFF it must go
     * where it was moved, vCPU0, with vCPU1 left off. */
    its_cmd(0x01UL | ((unsigned long)DEVID << 32), 0, 1UL);   /* MOVI -> vCPU1 */
    its_cmd(0x05UL, 0, 1UL << 16);                  /* SYNC vCPU1 */
    g_hold = 1U;
    for (unsigned long i = 0; i < 1000UL && g_hold != 2U; i++)
        wait_ms(1);
    n = g_lpi;
    w32(BAR + 0x60, 1U);
    wait_ms(50);
    if (g_hold != 2U || g_lpi != n)
        return 23;                                  /* not held by vCPU1's PMR */
    its_cmd(0x01UL | ((unsigned long)DEVID << 32), 0, 0);     /* MOVI -> vCPU0 */
    its_cmd(0x05UL, 0, 0);                          /* SYNC vCPU0 */
    wait_ms(50);
    if (g_lpi != n)
        return 23;                                  /* the listed copy moved */
    g_hold = 3U;
    for (unsigned long i = 0; i < 1000UL && svm_hvc4(0xC4000004UL, 1UL, 0, 0) != 1UL; i++)
        wait_ms(1);
    if (svm_hvc4(0xC4000004UL, 1UL, 0, 0) != 1UL)   /* AFFINITY_INFO: OFF */
        return 24;
    if (!lpi_after(n, 200) || g_lpi1 != 3U)
        return 25;                                  /* left waiting for vCPU1's CPU_ON */
    w32(BAR + 0x64, 1U);
    wait_ms(10);
    if (g_lpi != n + 1U)
        return 25;
    g_hold = 0U;                                    /* vCPU1 back on for the fuzz */
    g_sec = 0U;
    if (svm_hvc4(0xC4000003UL, 1UL, (unsigned long)smmu_sec_entry, 0UL) != 0UL)
        return 25;
    for (unsigned long i = 0; i < 1000UL && g_sec == 0U; i++)
        wait_ms(1);
    return g_sec != 0U ? 0 : 25;
}

/*
 * The vITS under random use: 3000 seeded steps (xorshift, so a failure
 * replays), IRQs masked. One step in eight each writes CTLR, CBASER or a
 * BASER; one in eight moves CWRITER anywhere in 4 pages (one in 256 writes
 * a word anywhere in the frame instead, but never CBASER or a BASER). The
 * other half queue one random command -- an opcode the vITS decodes, or
 * one in eight any byte -- and move CWRITER past it. The vITS writes only
 * into tables it was given, so every table address handed over points
 * into SCRATCH, which starts zeroed, and every size is small: the guest
 * must not overwrite itself. CBASER keeps ITS_CMDQ (its size is random, up
 * to 4 pages): the queue holds step 4's commands, those queued here and
 * zeros. IDs are drawn from small ranges, half the DeviceIDs edu's, so
 * mappings meet and MAPTI, MOVI, INV, INT, CLEAR and DISCARD find
 * what they act on. MAPI never succeeds: its EventID is its LPI, past
 * any ITT kept this small. Then the vITS is rebuilt as at step 4 and edu's MSI must arrive
 * on vCPU0 as LPI 8192 again: 0, or 19 if anything of that fails.
 */
#define SCRATCH   0x40380000UL                      /* to 0x403A0000 used */
#define FZ_DEV    SCRATCH                           /* BASER0, up to 4 pages */
#define FZ_COLL   (SCRATCH + 0x4000UL)              /* BASER1, up to 4 pages */
#define FZ_ITT    (SCRATCH + 0x10000UL)             /* ITTs, 64 KB */
#define FZ_STEPS  3000U

static unsigned long g_seed = 0x2545F4914F6CDD1DUL;

static unsigned long rnd(void)
{
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 7;
    g_seed ^= g_seed << 17;
    return g_seed;
}

/* v with its table address PA[51:12] replaced by `base`, 4 KB pages (bits
 * 9:8 zero), 1..4 of them (Size, bits 7:0) */
static unsigned long fz_table(unsigned long v, unsigned long base)
{
    return (v & ~0x000FFFFFFFFFF3FFUL) | base | (v & 3UL);
}

static int its_fuzz(void)
{
    static const unsigned char ops[] = {
        0x01, 0x03, 0x04, 0x05, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0F,
    };
    unsigned int n, n1;

    __asm__ volatile("msr daifset, #2\n\tisb");
    for (unsigned long a = SCRATCH; a < FZ_ITT + 0x10000UL; a += 8)
        w64(a, 0);
    for (unsigned long a = ITS_CMDQ + 0x1000UL; a < ITS_CMDQ + 0x4000UL; a += 8)
        w64(a, 0);
    for (unsigned int i = 0; i < FZ_STEPS; i++) {
        unsigned long r = rnd(), v = rnd();

        switch (r & 7UL) {
        case 0:
            w32(ITS, (unsigned int)v & 1U);                         /* CTLR */
            break;
        case 1:
            w64(ITS + 0x80, fz_table(v, ITS_CMDQ));                 /* CBASER */
            break;
        case 2:
            w64(ITS + 0x100 + ((r >> 3) & 8UL), fz_table(v, ((r & 64UL) != 0UL) ? FZ_COLL : FZ_DEV));
            break;
        case 3:
            if ((r & 0x1F0UL) == 0UL) {                             /* anywhere */
                unsigned long off = ((r >> 9) % 0x20000UL) & ~3UL;

                if (off >= 0x80UL && off < 0x110UL)
                    off += 0x90UL;                                  /* not CBASER..BASER1 */
                w32(ITS + off, (unsigned int)v);
            } else {
                w64(ITS + 0x88, v & 0x3FE0UL);                      /* CWRITER, 4 pages */
            }
            break;
        default: {
            unsigned long op = ((r & 0x700UL) == 0UL) ? (v & 0xFFUL) : ops[(r >> 11) % sizeof(ops)];
            unsigned long dev = ((r & 0x800000UL) != 0UL) ? DEVID : ((r >> 24) & 0xFFFUL);
            unsigned long ev = (v >> 8) & 0xFUL;
            unsigned long lpi = 8192UL + ((v >> 20) & 0x7FUL);     /* half past the 64 */
            unsigned long icid = (v >> 28) & 1UL, rd = (v >> 29) & 3UL;
            unsigned long valid = ((v >> 40) & 7UL) != 0UL ? VALID : 0UL;
            /* MAPD: EventID bits 1..10 (an ITT of at most 8 KB), the ITT
             * 1 KB-aligned at most 55 KB in, so it ends inside FZ_ITT */
            unsigned long d1 = (op == 0x08UL) ? (((v >> 32) & 15UL) % 10UL)
                                              : (ev | (lpi << 32));
            unsigned long d2 = (op == 0x08UL) ? (FZ_ITT + ((v >> 44) & 0x37UL) * 0x400UL)
                                              : (icid | (rd << 16));

            its_cmd(op | (dev << 32), d1, d2 | valid);
            g_cmd %= 0x1000UL;                                      /* one page of commands */
            break;
        }
        }
    }

    w32(ITS, 0);                                    /* rebuilt as at step 4 */
    for (unsigned long a = ITS_DEV; a < ITS_CMDQ + 0x1000UL; a += 8)
        w64(a, 0);
    w64(ITS + 0x100, VALID | ITS_DEV);
    w64(ITS + 0x108, VALID | ITS_COLL);
    w64(ITS + 0x80, VALID | ITS_CMDQ);              /* CREADR back to 0 */
    g_cmd = 0;
    w64(ITS + 0x88, 0);
    w32(ITS, 1U);
    its_cmd(0x08UL | ((unsigned long)DEVID << 32), 0, VALID | ITS_ITT);
    its_cmd(0x09UL, 0, VALID);
    its_cmd(0x0AUL | ((unsigned long)DEVID << 32), (unsigned long)LPI << 32, 0);
    its_cmd(0x05UL, 0, 0);
    if (r64(ITS + 0x90) != g_cmd)                   /* GITS_CREADR: all consumed */
        return 19;
    set_pmr(0xFFUL);
    __asm__ volatile("msr daifclr, #2\n\tisb");
    wait_ms(10);                                    /* whatever the steps left */
    n = g_lpi;
    n1 = g_lpi1;
    w32(BAR + 0x60, 1U);
    if (!lpi_after(n, 200) || g_lpi1 != n1)
        return 19;                                  /* lost, or not on vCPU0 */
    w32(BAR + 0x64, 1U);
    return 0;
}

/* Step 0; 0 if all holds, else the number of the first check that did not. */
static int config_space(void)
{
    if (r32(ECAM + 0x10) != BAR)
        return 1;
    w32(ECAM + 0x10, 0xffffffffU);
    if (r32(ECAM + 0x10) != 0xfff00000U)
        return 2;
    w32(ECAM + 0x10, (unsigned int)(BAR + 0x100000UL));
    if (r32(ECAM + 0x10) != BAR)
        return 3;
    if (r32(ECAM_BASE) != 0xffffffffU || r32(OTHER) != 0xffffffffU)
        return 4;
    if (r32(ECAM + 0x100) != 0xffffffffU || r64(ECAM) != ~0UL)
        return 5;
    if (r32(ECAM_BASE + (0x100UL << 12)) != 0xffffffffU)
        return 6;                                   /* host 01:00.0: not its view */
    return 0;
}
#endif

void SVM_ENTRY _start(void)
{
    if (r32(ECAM) != 0x11e81234U) {
        svm_puts("[svm] smmu: no edu device\n");
        svm_done(1);
    }
#ifdef SMMU_UNASSIGNED
    w32(ECAM + 0x10, (unsigned int)BAR);            /* BAR0, raw */
#else
    int c = config_space();

    if (c != 0) {
        char msg[] = "[svm] smmu: config space WRONG at check 0\n";

        msg[sizeof(msg) - 3U] = (char)('0' + c);
        svm_puts(msg);
        svm_done(1);
    }
    svm_puts("[svm] smmu: config space through the hypervisor: edu, BAR0 placed and sized, "
             "not moved; others all ones\n");
    if ((r32(ITS + 0xFFE8) & 0xF0U) == 0x30U && (r32(ITS + 0x8) & 1U) != 0U)  /* PIDR2, TYPER */
        svm_puts("[svm] smmu: vITS present\n");
    else
        svm_puts("[svm] smmu: vITS MISSING\n");
#endif
    w32(ECAM + 0x04, 0x6U);                         /* memory space, bus master */
    w32(BAR + 0x04, 0x12345678U);                   /* edu's liveness register: ~x */
    if (r32(BAR) != 0x010000edU || r32(BAR + 0x04) != 0xedcba987U) {
        svm_puts("[svm] smmu: edu BAR not reachable\n");
        svm_done(1);
    }
    w64(SRC, 0x5a5a1234c0ffee11UL);
    w64(DST, 0);
    w64(DST_OUT, 0);
    __asm__ volatile("dsb sy" ::: "memory");

#ifdef SMMU_UNASSIGNED
    int rc = dma(SRC, EDU_BUF, 0) | dma(EDU_BUF, DST, 2);

    wait_ms(2000);          /* print after VM1 (done at ~1 s): one console */
    if (rc != 0)
        svm_puts("[svm] smmu: DMA never completed\n");
    else if (r64(DST) == 0UL)
        svm_puts("[svm] smmu: VM0's unassigned device: DMA aborted\n");
    else
        svm_puts("[svm] smmu: VM0's unassigned device: DMA ARRIVED\n");
    if (r32(ECAM + 0x10) == BAR && (r32(ECAM + 0x04) & 0x6U) == 0x6U)
        svm_puts("[svm] smmu: VM0's function untouched by VM1's writes\n");
    else
        svm_puts("[svm] smmu: VM0's function CHANGED by VM1's writes\n");
    svm_done(0);
#endif
    if (dma(SRC, EDU_BUF, 0) != 0 || dma(EDU_BUF, DST, 2) != 0)
        svm_puts("[svm] smmu: DMA never completed\n");
    else if (r64(DST) == 0x5a5a1234c0ffee11UL)
        svm_puts("[svm] smmu: DMA inside the domain arrived\n");
    else
        svm_puts("[svm] smmu: DMA inside the domain lost\n");

    if (dma(EDU_BUF, PA_OF(DST_OUT), 2) != 0)
        svm_puts("[svm] smmu: DMA never completed\n");
    else if (r64(DST_OUT) == 0UL)
        svm_puts("[svm] smmu: DMA to its own backing PA blocked\n");
    else
        svm_puts("[svm] smmu: DMA to its own backing PA LANDED\n");
    w32(OTHER + 0x10, (unsigned int)BAR);           /* step 3: dropped */
    w32(OTHER + 0x04, 0);
#ifndef SMMU_UNASSIGNED
    c = vits_lpi();
    if (c != 0) {
        char msg[] = "[svm] smmu: vITS LPI WRONG at check 0\n";

        msg[sizeof(msg) - 3U] = (char)(c < 10 ? '0' + c : 'A' + c - 10);   /* 10 = A */
        svm_puts(msg);
    } else {
        svm_puts("[svm] smmu: edu MSI through the vITS as LPI 8192\n");
        svm_puts("[svm] smmu: LPI 8192 at 0xA0 held by PMR 0x90, its table at 0x80 "
                 "unread until INV, then taken\n");
        svm_puts("[svm] smmu: INVALL rereads the table, DISCARD drops edu's MSI, "
                 "MAPTI brings it back\n");
        svm_puts("[svm] smmu: MOVI moves edu's LPI to vCPU1 and back\n");
        svm_puts("[svm] smmu: an LPI listed on vCPU1 survives its CPU_OFF, "
                 "taken after CPU_ON\n");
        svm_puts("[svm] smmu: INT pends edu's LPI on vCPU1 with no MSI; "
                 "INT then CLEAR on vCPU0 leaves none\n");
        svm_puts("[svm] smmu: an LPI listed on vCPU1, moved by MOVI before its CPU_OFF, "
                 "arrives on vCPU0\n");
        if (its_fuzz() == 0)
            svm_puts("[svm] smmu: vITS takes 3000 random register writes and commands; "
                     "rebuilt, edu's MSI arrives again\n");
        else
            svm_puts("[svm] smmu: vITS fuzz WRONG at check J\n");
    }
#endif
    wait_ms(100);           /* the hypervisor polls the event queue at 100 Hz */
    svm_done(0);
}
