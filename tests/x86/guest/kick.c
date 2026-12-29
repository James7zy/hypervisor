/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * x86 test guest "kick": a VM whose vCPUs interrupt each other without end
 * does not take the time of the VM that shares its pCPUs (arm64's is
 * tests/svm/cases/kick.c). Profile svm_kick: VM0's four vCPUs on pCPU0-3,
 * VM1's two on pCPU0 and 1. One image for both VMs (HC_VM_QUERY tells them
 * apart).
 *
 * Nobody here ever yields, so VM1 gets half of each pCPU. Both VMs see the
 * same TSC and keep to one timetable, from their own first instruction (some
 * 10 ms apart, which the gaps cover). A set of seven windows:
 *   QUIET1, QUIET2: no storm;
 *   FIXED3: vCPU 1-3 of VM0 send a fixed vector to vCPU 0 (pCPU0);
 *   FIXED2, NMI2: vCPU 2-3 send one, or NMIs, to vCPU 0 and 1;
 *   PARKED: vCPU 2-3 send INIT to vCPU 1 and nothing else. The first parks
 *     it, so VM1 has pCPU1 alone, and the rest are dropped: the same exits on
 *     pCPU2 and 3 as in the next window, and no reason to interrupt pCPU1;
 *   INITS: the same, and after each 16 INITs a SIPI, so that vCPU 1 always
 *     waits for its turn on pCPU1, an INIT pending. Each one must leave
 *     pCPU1 alone: VM1 is running there.
 * VM1 reads the TSC all the time and adds up, for each window, the steps
 * under 1 ms (the time it ran) and those under 0.5 us (the time nobody
 * disturbed it: an interrupt of its pCPU costs more).
 *
 * The verdict is on pCPU1 alone: undisturbed in INITS for 60 % of what it was
 * in PARKED, or more. A hypervisor that kicks for each INIT leaves 7-30 %, one
 * that does not, 75 % and more. The other windows are printed only.
 *
 * A set tells nothing if VM1 did not have about half of each pCPU in the
 * quiet windows (more: vCPU 1 did not come back, the pCPU is not shared; less:
 * a busy host), or was disturbed in PARKED already. A first good set passes,
 * two bad ones fail; one of each, and the last of the three decides.
 *
 * Both VMs power off at the end, which ends QEMU.
 * Run: make test-x86 [X86=vmx]
 */
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

#define MS          3000000UL       /* TSC cycles, at a nominal 3 GHz */
#define SETS        3UL
#define FIRST_MS    300UL           /* after a VM's first instruction: all vCPUs are up by then */
#define WINDOW_MS   450UL
#define SET_MS      3900UL
#define FINE        (MS / 2000UL)   /* 0.5 us */
#define SENT_MIN    1000UL
#define SHARE       60U             /* per cent */
#define AP_PAGE     0x8000UL        /* below 1 MB, for the SIPI's vector */
#define ICR_FIXED   0x40U
#define ICR_NMI     0x400U
#define ICR_INIT    0x4500U
#define ICR_SIPI    (0x4600U | (u32)(AP_PAGE >> 12))
#define HC_VM_QUERY 0x100UL
#define STR_(x)     #x
#define STR(x)      STR_(x)
#define HYPERCALL   STR(vmmcall)    /* VMX: built with -Dvmmcall=vmcall */
enum { QUIET1, FIXED3, FIXED2, NMI2, PARKED, INITS, QUIET2, WINDOWS };
static const u32 at_ms[WINDOWS] = { 0, 500, 1000, 1500, 2000, 2500, 3100 };     /* in a set */

extern const u8 ap16[], ap16_end[];
static volatile u64 first;                      /* TSC at this VM's first instruction */
static volatile u32 service_vm;                 /* 1 in VM0 */
static volatile u64 over[4];                    /* sets a vCPU is done with */
static volatile u64 sent[SETS][WINDOWS][4];     /* VM0: by vCPU */
static volatile u32 ups, lost;                  /* VM0: vCPU 1's starts, and storms without one after */
static volatile u32 vm1_off;
static volatile u32 ran[SETS][WINDOWS][2];      /* VM1: per mille of the window, by vCPU */
static volatile u32 fine[SETS][WINDOWS][2];     /* ... undisturbed */
static volatile u32 longest[SETS][WINDOWS][2];  /* ... the longest step, in 0.1 ms */

static inline u64 now(void)
{
    u32 a, d;

    __asm__ volatile("lfence; rdtsc" : "=a"(a), "=d"(d));
    return (u64)d << 32 | a;
}
static inline void wrmsr(u32 m, u64 v)
{
    __asm__ volatile("wrmsr" :: "c"(m), "a"((u32)v), "d"((u32)(v >> 32)) : "memory");
}
static inline u64 rdmsr(u32 m)
{
    u32 a, d;

    __asm__ volatile("rdmsr" : "=a"(a), "=d"(d) : "c"(m));
    return (u64)d << 32 | a;
}
static inline void outb(unsigned short port, u8 v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(port)); }
static u64 query(u64 id, u64 *val)              /* HC_VM_QUERY */
{
    u64 rc;

    __asm__ volatile(HYPERCALL : "=a"(rc), "+D"(id) : "a"(HC_VM_QUERY), "S"(0UL) : "rcx", "rdx", "memory");
    *val = id;
    return rc;
}
static void power_off(void) { outb(0x600, (5U << 2) | (1U << 5)); }     /* sysoff.S */

static void icr(u32 dst, u32 lo) { wrmsr(0x830U, (u64)dst << 32 | lo); }
static void x2apic_on(void)
{
    wrmsr(0x1BU, rdmsr(0x1BU) | 0x400U);
    wrmsr(0x80FU, 0x1FFU);
}
static void wait_until(u64 t)
{
    while (now() < t)
        __asm__ volatile("pause");
}
static u64 start_of(u64 set, u32 w) { return first + (FIRST_MS + set * SET_MS + at_ms[w]) * MS; }

static void puts_(const char *s)
{
    while (*s != '\0')
        outb(0x3F8, (u8)*s++);
}
static void put(const char *s, u64 v)
{
    char b[21];
    u32 i = sizeof(b) - 1U;

    b[i] = '\0';
    do {
        b[--i] = (char)('0' + v % 10U);
        v /= 10U;
    } while (v != 0U);
    puts_(s);
    puts_(&b[i]);
}
static void start_aps(u32 n)
{
    volatile u8 *d = (volatile u8 *)AP_PAGE;

    for (const u8 *p = ap16; p < ap16_end; )
        *d++ = *p++;
    for (u32 i = 1; i < n; i++) {
        icr(i, ICR_INIT);
        icr(i, ICR_SIPI);
    }
}

/* ---- VM0 -------------------------------------------------------------- */
static void send(u32 w, u32 k)
{
    if (w == FIXED3)
        icr(0, ICR_FIXED);
    else if (w == FIXED2)
        icr(k & 1U, ICR_FIXED);
    else if (w == NMI2)
        icr(k & 1U, ICR_NMI);
    else
        icr(1, ICR_INIT);
}
/* vCPU 1 runs again: an INIT, whatever it is doing, then SIPIs until it has
 * counted a start. That takes two turns on pCPU1, 20 ms; 2 s is never. */
static void bring_back(void)
{
    u64 give_up = now() + 2000U * MS;
    u32 was, n;

    do {
        icr(1, ICR_INIT);
        wait_until(now() + MS);                 /* its guest is left by now */
        was = ups;
        for (n = 0; n < 100U && ups == was; n++) {
            icr(1, ICR_SIPI);
            wait_until(now() + MS);
        }
    } while (ups == was && now() < give_up);
    if (ups == was)
        lost++;
}
static void storms(u32 cpu)
{
    for (u64 s = over[cpu]; s < SETS && vm1_off == 0U; s++) {
        for (u32 w = FIXED3; w <= INITS; w++) {
            u64 t = start_of(s, w), n = 0;

            if (cpu == 1U && w != FIXED3)
                continue;                       /* a target */
            wait_until(t);
            for (; now() < t + WINDOW_MS * MS; n += 16U) {
                for (u32 k = 0; k < 16U; k++)
                    send(w, k);
                if (w == INITS)
                    icr(1, ICR_SIPI);
            }
            sent[s][w][cpu] = n;
            if (cpu == 1U)
                over[1] = s + 1U;               /* it never gets past the next storm */
        }
        if (cpu == 2U) {
            u64 q;

            wait_until(start_of(s, INITS) + (WINDOW_MS + 5U) * MS);     /* vCPU 3 has stopped too */
            bring_back();
            wait_until(start_of(s + 1U, QUIET1) - 100U * MS);
            if (query(1, &q) == 0U && ((q >> 36) & 0xFU) == 1U)         /* the event: it powered off */
                vm1_off = 1;
        }
        over[cpu] = s + 1U;
    }
}
static void vm0_verdict(u64 sets)
{
    u64 low = ~0UL;

    for (u64 s = 0; s < sets; s++) {
        for (u32 w = FIXED3; w <= INITS; w++) {
            put("KICK0: set ", s);
            put(" window ", w);
            puts_(" sent");
            for (u32 i = w == FIXED3 ? 1U : 2U; i < 4U; i++) {          /* its senders */
                put(" ", sent[s][w][i]);
                low = sent[s][w][i] < low ? sent[s][w][i] : low;
            }
            puts_("\n");
        }
    }
    puts_(low >= SENT_MIN ? "KICK0: every sender sent 1000 or more in each storm\n" :
                            "KICK0: CHECK FAILED environment: a sender sent fewer than 1000\n");
    puts_(lost == 0U ? "KICK0: vCPU 1 started again after each storm\n" :
                       "KICK0: CHECK FAILED vCPU 1 did not start again after a storm\n");
}

/* ---- VM1 -------------------------------------------------------------- */
static void measure(u64 s, u32 cpu)
{
    for (u32 w = 0; w < WINDOWS; w++) {
        u64 last = start_of(s, w), end = last + WINDOW_MS * MS, run = 0, calm = 0, gap = 0, t, d;

        while (now() < last)
            ;
        do {                                    /* a window it never ran in: one long step */
            t = now();
            d = (t < end ? t : end) - last;
            if (d < MS)
                run += d;
            if (d < FINE)
                calm += d;
            if (d > gap)
                gap = d;
            last = t;
        } while (t < end);
        ran[s][w][cpu] = (u32)(run / (WINDOW_MS * MS / 1000U));
        fine[s][w][cpu] = (u32)(calm / (WINDOW_MS * MS / 1000U));
        longest[s][w][cpu] = (u32)(gap / (MS / 10U));
    }
    over[cpu] = s + 1U;
}
static void row(const char *name, u64 s, u32 c, volatile u32 v[SETS][WINDOWS][2])
{
    put("KICK1: set ", s);
    put(" pCPU", c);
    puts_(name);
    for (u32 w = 0; w < WINDOWS; w++)
        put(" ", v[s][w][c]);
    puts_("\n");
}
/* The set tells something, and what: 0 nothing, 1 VM1 was left alone, 2 not. */
static u32 verdict(u64 s)
{
    u32 told = ran[s][PARKED][1] >= 800U && fine[s][PARKED][1] >= 500U;

    for (u32 c = 0; c < 2U; c++) {
        row(" ran, per mille:", s, c, ran);
        row(" undisturbed:", s, c, fine);
        row(" longest step, 0.1 ms:", s, c, longest);
        for (u32 w = QUIET1; w <= QUIET2; w += QUIET2 - QUIET1)
            told &= ran[s][w][c] >= 400U && ran[s][w][c] <= 600U;
    }
    return told == 0U ? 0U : fine[s][INITS][1] * 100U >= fine[s][PARKED][1] * SHARE ? 1U : 2U;
}
static void vm1(void)
{
    u32 n[3] = { 0, 0, 0 };                     /* sets, by verdict */

    for (u64 s = 0; s < SETS && n[1] <= n[2] && n[2] < 2U; s++) {
        measure(s, 0);
        while (over[1] <= s)
            ;
        n[verdict(s)]++;
    }
    puts_(n[1] > n[2] ? "KICK1: INITs to a vCPU switched out leave its pCPU alone\n" :
          n[2] > 1U ? "KICK1: CHECK FAILED INITs to a vCPU switched out interrupt its pCPU\n" :
                      "KICK1: CHECK FAILED environment: the host is too busy to tell\n");
    power_off();
}

/* ---- both ------------------------------------------------------------- */
void ap_main(u32 id);
void ap_main(u32 id)
{
    x2apic_on();
    if (service_vm == 0U) {
        for (u64 s = 0; s < SETS; s++)
            measure(s, 1);
        return;
    }
    if (id == 1U)
        ups++;
    storms(id);
    if (id != 2U)
        return;
    while (over[3] < over[2])
        ;
    vm0_verdict(over[2]);
    power_off();
}
void kick_main(void);
void kick_main(void)
{
    u64 q;

    first = now();
    service_vm = query(0, &q) == 0U;            /* the Service VM's call */
    x2apic_on();
    start_aps(service_vm != 0U ? 4U : 2U);
    put(service_vm != 0U ? "KICK0: began at ms " : "KICK1: began at ms ", first / MS);
    puts_("\n");
    if (service_vm == 0U)
        vm1();                                  /* VM0's vCPU 0 is a target */
}
