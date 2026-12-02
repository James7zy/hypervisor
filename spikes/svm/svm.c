/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-048 spike: is QEMU TCG's AMD SVM + NPT enough to develop the AMD
 * backend on an Intel machine? Probe the features, enable SVM, run a 64-bit
 * guest whose RAM is a non-identity nested mapping, take its VMMCALLs and
 * one nested page fault, and check what landed where. Not hypervisor code:
 * one file, one loop, evidence for the AMD column of the hook contract. */
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;

struct gprs { u64 rbx, rcx, rdx, rsi, rdi, rbp, r8, r9, r10, r11, r12, r13, r14, r15; };
u64 svm_run(u64 vmcb_pa, struct gprs *g);
extern const u8 guest_start[], guest_end[], guest_irq[];

static inline void outb(u16 port, u8 v) { __asm__ volatile("outb %0, %1" :: "a"(v), "Nd"(port)); }
static inline u8 inb(u16 port) { u8 v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
static inline u64 rdmsr(u32 msr)
{
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}
static inline void wrmsr(u32 msr, u64 v)
{
    __asm__ volatile("wrmsr" :: "c"(msr), "a"((u32)v), "d"((u32)(v >> 32)));
}
static inline void cpuid(u32 leaf, u32 *a, u32 *b, u32 *c, u32 *d)
{
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}
static inline u64 read_cr(int n)
{
    u64 v = 0;
    if (n == 0) __asm__ volatile("mov %%cr0, %0" : "=r"(v));
    if (n == 3) __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    if (n == 4) __asm__ volatile("mov %%cr4, %0" : "=r"(v));
    return v;
}

static void putc(char c)
{
    while (!(inb(0x3F8 + 5) & 0x20))
        ;
    outb(0x3F8, (u8)c);
}
static void puts(const char *s) { while (*s) putc(*s++); }
static void puthex(u64 v)
{
    puts("0x");
    for (int i = 60; i >= 0; i -= 4)
        putc("0123456789abcdef"[(v >> i) & 0xF]);
}
static void putdec(u64 v)
{
    char b[21];
    int i = 20;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    puts(b + i);
}
static void kv(const char *k, u64 v) { puts(k); puthex(v); putc('\n'); }

/* isa-debug-exit: QEMU exits with (code << 1) | 1 -- 33 for a pass, which
 * QEMU's own errors (exit 1) cannot imitate; run.sh also wants the line. */
static void finish(int ok)
{
    puts(ok ? "SPIKE: PASS\n" : "SPIKE: FAIL\n");
    outb(0xF4, ok ? 0x10 : 0x01);
    for (;;) __asm__ volatile("hlt");
}
static void check(int cond, const char *what)
{
    puts(cond ? "  ok   " : "  FAIL ");
    puts(what);
    putc('\n');
    if (!cond)
        finish(0);
}

/* Guest memory: GPA 0x200000..0x400000 is backed by HPA 0x600000 (not
 * identity, so a correct result proves NPT translates). GPA 0x400000 is
 * left out of the nested tables: the guest's write there is an NPF. */
#define GPA_WIN   0x200000ULL
#define HPA_WIN   0x600000ULL
#define GPA_HOLE  0x400000ULL
#define G_PML4    0x1000ULL                 /* offsets in the window */
#define G_PDPT    0x2000ULL
#define G_PD      0x3000ULL
#define G_COUNT   0x4000ULL
#define G_GDT     0x5000ULL
#define G_IDT     0x6000ULL
#define G_STACK   0x1FF000ULL
#define IRQ_VEC   0x20
#define PATTERN   0xA5A5A5A5A5A5A5A5ULL

static u8 vmcb[4096] __attribute__((aligned(4096)));
static u8 hsave[4096] __attribute__((aligned(4096)));
static u64 npt_pml4[512] __attribute__((aligned(4096)));
static u64 npt_pdpt[512] __attribute__((aligned(4096)));
static u64 npt_pd[512] __attribute__((aligned(4096)));

#define V8(off)  (*(volatile u8 *)(vmcb + (off)))
#define V16(off) (*(volatile u16 *)(vmcb + (off)))
#define V32(off) (*(volatile u32 *)(vmcb + (off)))
#define V64(off) (*(volatile u64 *)(vmcb + (off)))

static void seg(u32 off, u16 sel, u16 attr, u32 limit, u64 base)
{
    V16(off) = sel;
    V16(off + 2) = attr;
    V32(off + 4) = limit;
    V64(off + 8) = base;
}

static u64 *hpa(u64 gpa_off) { return (u64 *)(HPA_WIN + gpa_off); }

/* vm_arch_gpa2hpa on SVM: a software walk of the nested tables (long-mode
 * 4-level format), 2 MB leaves only, as this spike builds them. */
static int npt_walk(u64 gpa, u64 *pa)
{
    const u64 *t = npt_pml4;
    u64 e;

    for (int shift = 39; shift >= 21; shift -= 9) {
        e = t[(gpa >> shift) & 511];
        if (!(e & 1))
            return 0;
        if (shift == 21) {
            if (!(e & 0x80))
                return 0;
            *pa = (e & 0x000FFFFFFFE00000ULL) | (gpa & 0x1FFFFF);
            return 1;
        }
        t = (const u64 *)(e & 0x000FFFFFFFFFF000ULL);
    }
    return 0;
}

void spike_main(void)
{
    u32 a, b, c, d;

    puts("SPIKE: HV-048 AMD SVM/NPT on this QEMU\n");
    cpuid(0x80000001, &a, &b, &c, &d);
    kv("  cpuid 8000_0001 ecx = ", c);
    check(c & (1U << 2), "SVM present (8000_0001 ECX bit 2)");
    cpuid(0x8000000A, &a, &b, &c, &d);
    kv("  cpuid 8000_000A eax (revision) = ", a);
    kv("  cpuid 8000_000A ebx (ASIDs) = ", b);
    kv("  cpuid 8000_000A edx (features) = ", d);
    puts("  NP "); putdec(d & 1);
    puts(" NRIPS "); putdec((d >> 3) & 1);
    puts(" VMCB-clean "); putdec((d >> 5) & 1);
    puts(" FlushByAsid "); putdec((d >> 6) & 1);
    puts(" DecodeAssists "); putdec((d >> 7) & 1);
    putc('\n');
    check(d & 1, "nested paging present (8000_000A EDX bit 0)");
    check(b >= 2, "at least one guest ASID");
    int nrips = (d >> 3) & 1;
    check(!(rdmsr(0xC0010114) & (1U << 4)), "VM_CR.SVMDIS clear");

    wrmsr(0xC0000080, rdmsr(0xC0000080) | (1ULL << 12));    /* EFER.SVME */
    wrmsr(0xC0010117, (u64)hsave);                          /* VM_HSAVE_PA */
    check(rdmsr(0xC0000080) & (1ULL << 12), "EFER.SVME set, VM_HSAVE_PA written");

    /* Nested tables (NPT = long-mode 4-level format; U=1 everywhere, a
     * nested walk counts as a user access): one 2 MB page, GPA window ->
     * HPA window. */
    npt_pml4[0] = (u64)npt_pdpt | 0x7;
    npt_pdpt[0] = (u64)npt_pd | 0x7;
    npt_pd[GPA_WIN >> 21] = HPA_WIN | 0x87;                 /* P RW U PS */

    /* Guest memory, written through its HPA: the code, its own identity
     * page tables for the first 1 GB (GPAs), a zero counter; and a known
     * pattern at the identity HPA of the counter, which must survive. */
    for (u64 i = 0; i < (u64)(guest_end - guest_start); i++)
        ((u8 *)HPA_WIN)[i] = guest_start[i];
    *hpa(G_PML4) = (GPA_WIN + G_PDPT) | 0x3;
    for (int i = 1; i < 512; i++) hpa(G_PML4)[i] = 0;
    *hpa(G_PDPT) = (GPA_WIN + G_PD) | 0x3;
    for (int i = 1; i < 512; i++) hpa(G_PDPT)[i] = 0;
    for (u64 i = 0; i < 512; i++)
        hpa(G_PD)[i] = (i << 21) | 0x83;
    *hpa(G_COUNT) = 0;
    /* A GDT and an IDT of its own: interrupt delivery and IRETQ both look
     * the 64-bit code selector up. Vector 0x20 -> guest_irq. */
    hpa(G_GDT)[0] = 0;
    hpa(G_GDT)[1] = 0x00AF9A000000FFFFULL;
    hpa(G_GDT)[2] = 0x00CF92000000FFFFULL;
    {
        u64 h = GPA_WIN + (u64)(guest_irq - guest_start);
        u64 *gate = hpa(G_IDT) + 2 * IRQ_VEC;

        gate[0] = (h & 0xFFFF) | (0x08ULL << 16) | (0x8EULL << 40) | ((h >> 16 & 0xFFFF) << 48);
        gate[1] = h >> 32;
    }
    *(volatile u64 *)(GPA_WIN + G_COUNT) = PATTERN;

    /* VMCB control area. */
    V32(0x0C) = (1U << 24) | (1U << 31);                    /* HLT, SHUTDOWN */
    V32(0x10) = (1U << 0) | (1U << 1);                      /* VMRUN (required), VMMCALL */
    V32(0x58) = 1;                                          /* ASID */
    V8(0x5C) = 1;                                           /* TLB_CONTROL: flush all */
    V64(0x90) = 1;                                          /* NP_ENABLE */
    V64(0xB0) = (u64)npt_pml4;                              /* N_CR3 */
    V32(0xC0) = 0;                                          /* VMCB clean: nothing */

    /* VMCB state: 64-bit mode straight away (12-bit compressed attributes). */
    seg(0x400, 0x10, 0x0093, 0xFFFFFFFF, 0);                /* ES */
    seg(0x410, 0x08, 0x029B, 0xFFFFFFFF, 0);                /* CS: L=1, D=0 */
    seg(0x420, 0x10, 0x0093, 0xFFFFFFFF, 0);                /* SS */
    seg(0x430, 0x10, 0x0093, 0xFFFFFFFF, 0);                /* DS */
    /* FS, GS, LDTR, TR (and KernelGsBase, STAR...) are loaded only by
     * VMLOAD, never by VMRUN: inert here (no VMLOAD); a real vcpu_arch_run
     * needs VMLOAD / VMSAVE around it. */
    seg(0x440, 0x00, 0x0000, 0, 0);                         /* FS */
    seg(0x450, 0x00, 0x0000, 0, 0);                         /* GS */
    seg(0x460, 0, 0, 3 * 8 - 1, GPA_WIN + G_GDT);           /* GDTR */
    seg(0x470, 0, 0x0082, 0, 0);                            /* LDTR: present, LDT */
    seg(0x480, 0, 0, 256 * 16 - 1, GPA_WIN + G_IDT);        /* IDTR */
    seg(0x490, 0x18, 0x008B, 0x67, 0);                      /* TR: busy 64-bit TSS */
    V8(0x4CB) = 0;                                          /* CPL */
    V64(0x4D0) = (1ULL << 8) | (1ULL << 10) | (1ULL << 12); /* EFER: LME LMA SVME */
    V64(0x548) = 1ULL << 5;                                 /* CR4.PAE */
    V64(0x550) = GPA_WIN + G_PML4;                          /* guest CR3: a GPA */
    V64(0x558) = 0x80000021ULL;                             /* CR0: PG NE PE */
    V64(0x560) = 0x400;                                     /* DR7 */
    V64(0x568) = 0xFFFF0FF0;                                /* DR6 */
    V64(0x570) = 0x2;                                       /* RFLAGS */
    V64(0x578) = GPA_WIN;                                   /* RIP */
    V64(0x5D8) = GPA_WIN + G_STACK;                         /* RSP */
    V64(0x5F8) = 0;                                         /* RAX */
    V64(0x668) = 0x0007040600070406ULL;                     /* G_PAT */

    /* Every GPR but rbx / rcx (the guest's pointer and loop counter) gets
     * a distinct seed; the guest adds 1 to each per round, five rounds. */
    struct gprs g = { .rdx = 0xD1, .rsi = 0x51, .rdi = 0xD7, .rbp = 0xB9,
                      .r8 = 0x08, .r9 = 0x09, .r10 = 0x10, .r11 = 0x11,
                      .r12 = 0x12, .r13 = 0x13, .r14 = 0x14, .r15 = 0x15 };
    u64 calls = 0, nums = 0, irqs = 0;

    puts("  host CR0/CR3/CR4: ");
    puthex(read_cr(0)); putc(' '); puthex(read_cr(3)); putc(' '); puthex(read_cr(4)); putc('\n');
    for (int round = 0; round < 32; round++) {
        svm_run((u64)vmcb, &g);
        u64 code = V64(0x70);

        if (code == 0x81 && V64(0x5F8) == IRQ_VEC) {        /* from guest_irq */
            irqs++;
            V64(0x578) = V64(0x578) + 3;
            continue;
        }
        if (code == 0x81) {                                 /* VMEXIT_VMMCALL */
            nums += V64(0x5F8);                             /* the guest's RAX */
            calls++;
            /* HV-042's AMD path: inject vector 0x20 with EVENTINJ (valid,
             * type 0 = external interrupt) on the next VMRUN. */
            if (calls == 3)
                V64(0xA8) = (1ULL << 31) | IRQ_VEC;
            /* No NRIPS under TCG: VMMCALL is 0F 01 D9, three bytes. */
            V64(0x578) = nrips ? V64(0xC8) : V64(0x578) + 3;
            continue;
        }
        puts("  exit code "); puthex(code);
        puts(" info1 "); puthex(V64(0x78));
        puts(" info2 "); puthex(V64(0x80));
        puts(" rip "); puthex(V64(0x578));
        putc('\n');
        if (code == 0x400) {                                /* VMEXIT_NPF */
            u64 i1 = V64(0x78);

            check(calls == 5 && nums == 0 + 1 + 2 + 3 + 4,
                  "five VMMCALLs, numbers 0..4 read from VMCB.RAX, guest re-entered each time");
            check(V64(0x80) == GPA_HOLE, "NPF on the GPA left out of the nested tables");
            check(!(i1 & 1) && (i1 & 2) && (i1 & (1ULL << 32)) && !(i1 & (1ULL << 33)),
                  "EXITINFO1: not present, write, final translation (not a table walk)");
            u64 pa = 0;
            check(npt_walk(GPA_WIN + G_COUNT, &pa) && pa == HPA_WIN + G_COUNT &&
                  !npt_walk(GPA_HOLE, &pa), "gpa2hpa: the nested-table walk finds the window, not the hole");
            check(*(volatile u64 *)pa == 5, "the guest's counter is at the HPA its GPA maps to");
            check(*(volatile u64 *)(GPA_WIN + G_COUNT) == PATTERN,
                  "the identity HPA is untouched: NPT translated, not identity");
            check(g.rcx == 5 && g.rbx == GPA_WIN + G_COUNT && g.rdx == 0xD1 + 5 &&
                  g.rsi == 0x51 + 5 && g.rdi == 0xD7 + 5 && g.rbp == 0xB9 + 5 &&
                  g.r8 == 0x08 + 5 && g.r9 == 0x09 + 5 && g.r10 == 0x10 + 5 &&
                  g.r11 == 0x11 + 5 && g.r12 == 0x12 + 5 && g.r13 == 0x13 + 5 &&
                  g.r14 == 0x14 + 5 && g.r15 == 0x15 + 5,
                  "all 14 guest GPRs loaded, changed by the guest, stored back on every exit");
            check(irqs == 1 && !(V64(0xA8) & (1ULL << 31)),
                  "EVENTINJ delivered vector 0x20 once through the guest's IDT, IRETQ came back");
            finish(1);
        }
        check(0, (u32)code == 0xFFFFFFFFU ? "VMRUN refused the VMCB (VMEXIT_INVALID)" : "unexpected exit");
    }
    check(0, "no NPF after 32 exits");
}
