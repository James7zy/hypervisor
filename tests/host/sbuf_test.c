/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: the trace and log buffers (hypervisor/debug/sbuf.c) and
 * the leveled printk that feeds the log (hypervisor/lib/print.c), built as
 * a debug build. Guest RAM is a host array: a GPA is its host address and
 * the arch's mappings hand that address back.
 */
#include <string.h>
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <vm.h>
#include <vm_config.h>
#include <printk.h>
#include <hypercall.h>
#include <uart.h>
#include <sbuf.h>
#include <trace.h>
#include "host_test.h"

#define PAGE 0x1000UL

int tests_run;
int tests_failed;

struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];

static u64 fake_now;
u64 cpu_arch_now(void) { return fake_now; }
u64 cpu_arch_timer_freq(void) { return 1000000U; }  /* a count is a microsecond */

/* The Service VM's RAM: 64 pages. With `scatter`, the pages after the
 * first sit elsewhere in host PA (not contiguous). */
static u8 ram[64 * PAGE] __attribute__((aligned(4096)));
static struct vm_config svm_cfg;
static struct vm svm = { .config = &svm_cfg };
static bool scatter;

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    (void)m;
    *pa = scatter && gpa - svm_cfg.mem_base >= PAGE ? gpa + PAGE : gpa;
    return 0;
}

static bool win_busy;
void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    (void)len;
    return win_busy ? NULL : (void *)pa;
}
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }

static bool slot_used[CPU_RAM_SLOTS];
static u32 last_slot;
static size_t last_len;
void *cpu_arch_map_ram_slot(u32 slot, uintptr_t pa, size_t len)
{
    if (slot >= CPU_RAM_SLOTS || slot_used[slot] || len > CPU_RAM_SLOT_SIZE)
        return NULL;
    slot_used[slot] = true;
    last_slot = slot;
    last_len = len;
    return (void *)pa;
}
void cpu_arch_unmap_ram_slot(u32 slot) { slot_used[slot] = false; }

/* What printk sent to the console. */
static char con[2048];
static size_t con_n;
void uart_putc(char c)
{
    if (con_n < sizeof(con) - 1U)
        con[con_n++] = c;
    con[con_n] = '\0';
}

/* An interrupt in the middle of a put: with `nest` set, the next 32-byte
 * copy (a trace entry going into its slot) traces once more before it
 * returns, as an IRQ handler on the same pCPU would. */
static int nest;
void *memcpy(void *d, const void *s, size_t n)
{
    volatile u8 *dp = d;
    const volatile u8 *sp = s;

    for (size_t i = 0; i < n; i++)
        dp[i] = sp[i];
    if (nest && n == SBUF_TRACE_ELE) {
        nest = 0;
        trace_2l(0x99U, 0, 0);
    }
    return d;
}

static void init(struct shared_buf *b, u32 num, u32 ele)
{
    memset(b, 0, sizeof(*b));
    b->magic = SBUF_MAGIC;
    b->ele_num = num;
    b->ele_size = ele;
    b->size = num * ele;
}

static void on_pcpu(u32 cpu)
{
    percpu[cpu].cpu_id = cpu;
    x86_this_percpu = &percpu[cpu];
}

/* ---- the producer against a header it does not trust ---- */

static void test_put(void)
{
    static struct {
        struct shared_buf h;
        u8 data[4 * 32];
        u8 guard[64];
    } b;
    u8 e[32], snap[sizeof(b)];

    init(&b.h, 4, 32);
    memset(b.guard, 0xA5, sizeof(b.guard));
    for (u32 i = 0; i < 3U; i++) {
        memset(e, (int)(i + 1U), sizeof(e));
        TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == 1);
    }
    TEST_ASSERT(b.h.tail == 96U && b.h.head == 0U);
    TEST_ASSERT(b.data[0] == 1U && b.data[32] == 2U && b.data[64] == 3U);

    /* Full: one slot stays free; nothing written, nothing moved. */
    memcpy(snap, &b, sizeof(b));
    TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == 0);
    TEST_ASSERT(memcmp(snap, &b, sizeof(b)) == 0);

    /* Wrap: the consumer took one; the next entry ends the ring, tail 0. */
    b.h.head = 32;
    memset(e, 4, sizeof(e));
    TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == 1);
    TEST_ASSERT(b.h.tail == 0U && b.data[96] == 4U);
    TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == 0);   /* full again */

    /* Overwrite: the oldest goes, counted only with OVERRUN_CNT_EN. */
    b.h.flags = SBUF_OVERWRITE_EN;
    memset(e, 5, sizeof(e));
    TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == 1);
    TEST_ASSERT(b.h.tail == 32U && b.h.head == 64U && b.h.overrun_cnt == 0U);
    TEST_ASSERT(b.data[0] == 5U);
    b.h.flags = SBUF_OVERWRITE_EN | SBUF_OVERRUN_CNT_EN;
    TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == 1);
    TEST_ASSERT(b.h.tail == 64U && b.h.head == 96U && b.h.overrun_cnt == 1U);
    TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == 1);   /* head wraps to 0 */
    TEST_ASSERT(b.h.tail == 96U && b.h.head == 0U && b.h.overrun_cnt == 2U);
    TEST_ASSERT(memcmp(b.guard, snap + __builtin_offsetof(__typeof__(b), guard),
                       sizeof(b.guard)) == 0);

    /* Corrupt head or tail: refused before anything is written. The
     * hypervisor's own size, not the header's, is the bound. */
    static const u32 bad[][2] = {    /* head, tail */
        { 0, 128 }, { 0, 130 }, { 0, 0xFFFFFFE0U }, { 0, 16 },
        { 128, 0 }, { 200, 32 }, { 16, 32 }, { 0xFFFFFFE0U, 0 },
    };
    b.h.flags = SBUF_OVERWRITE_EN;
    b.h.size = 0xFFFFFFE0U;             /* the consumer's size is ignored */
    for (u32 i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        b.h.head = bad[i][0];
        b.h.tail = bad[i][1];
        memcpy(snap, &b, sizeof(b));
        TEST_ASSERT(sbuf_put(&b.h, 32, 128, e) == -1);
        TEST_ASSERT(memcmp(snap, &b, sizeof(b)) == 0);
    }
}

/* ---- registration (HC_SETUP_SBUF's body) ---- */

#define SENT 0x5e5e5e5eULL

static struct shared_buf *hdr(u64 off) { return (struct shared_buf *)(ram + off); }

static int reg(u64 pcpu, u64 id, u64 gpa, u64 *prev)
{
    *prev = SENT;
    return sbuf_setup(&svm, pcpu, id, gpa, prev);
}

static void test_setup(void)
{
    u64 base = (u64)(uintptr_t)ram, w;
    struct shared_buf *h = hdr(0);

    init(h, 64, SBUF_TRACE_ELE);

    /* Out of range: pCPU, id (also past 32 bits), alignment, RAM bounds. */
    TEST_ASSERT(reg(NR_CPUS, SBUF_TRACE, base, &w) == -1);
    TEST_ASSERT(reg(1ULL << 32, SBUF_TRACE, base, &w) == -1);
    TEST_ASSERT(reg(0, SBUF_IDS, base, &w) == -1);
    TEST_ASSERT(reg(0, (1ULL << 32) | SBUF_TRACE, base, &w) == -1);
    init(hdr(PAGE + 64U), 8, SBUF_TRACE_ELE);  /* valid, but not page-aligned */
    TEST_ASSERT(reg(0, SBUF_TRACE, base + PAGE + 64U, &w) == -1);
    TEST_ASSERT(reg(0, SBUF_TRACE, base - PAGE, &w) == -1);
    TEST_ASSERT(reg(0, SBUF_TRACE, base + sizeof(ram), &w) == -1);
    TEST_ASSERT(w == SENT);

    /* The whole buffer, not only its header page, must be the caller's. */
    init(hdr(sizeof(ram) - PAGE), 200, SBUF_TRACE_ELE);   /* 6464 bytes */
    TEST_ASSERT(reg(0, SBUF_TRACE, base + sizeof(ram) - PAGE, &w) == -1);
    init(hdr(sizeof(ram) - PAGE), 120, SBUF_TRACE_ELE);   /* fits its page */
    TEST_ASSERT(reg(0, SBUF_TRACE, base + sizeof(ram) - PAGE, &w) == 0 && w == 0U);  /* none before */
    TEST_ASSERT(reg(0, SBUF_TRACE, 0, &w) == 0 && w == HC_SBUF_REGISTERED);   /* nothing dropped */
    init(h, 200, SBUF_TRACE_ELE);
    scatter = true;                     /* page 1 is not after page 0 */
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    scatter = false;
    win_busy = true;                    /* the header cannot be read now */
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    win_busy = false;

    /* Header checks, each on an otherwise valid header. */
    init(h, 64, SBUF_TRACE_ELE);
    h->magic ^= 1U;
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    init(h, 64, SBUF_LOG_ELE);          /* a log layout as trace */
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    init(h, 64, SBUF_TRACE_ELE);        /* a trace layout as log */
    TEST_ASSERT(reg(0, SBUF_LOG, base, &w) == -1);
    init(h, 1, SBUF_TRACE_ELE);         /* no room for an entry */
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    init(h, 64, SBUF_TRACE_ELE);
    h->size += SBUF_TRACE_ELE;          /* size != ele_num * ele_size */
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    init(h, 4095, SBUF_TRACE_ELE);      /* 64 + 131040 > 128 KB */
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    init(h, 0x80000001U, SBUF_TRACE_ELE);   /* ele_num * ele_size wraps u32 */
    h->size = 32;
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    init(h, 64, SBUF_TRACE_ELE);
    h->head = h->size;
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    init(h, 64, SBUF_TRACE_ELE);
    h->tail = 8;
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == -1);
    TEST_ASSERT(w == SENT);
    for (u32 i = 0; i < CPU_RAM_SLOTS; i++)
        TEST_ASSERT(!slot_used[i]);

    /* Largest accepted: 64 + 4094 * 32 = 128 KB exactly. */
    init(h, 4094, SBUF_TRACE_ELE);
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == 0 && w == 0U);   /* after an unregister: none */
    TEST_ASSERT(last_len == CPU_RAM_SLOT_SIZE);

    /* Registered: pCPU0's trace is slot 0; replacing reports the old word,
     * registered even with nothing dropped. */
    init(h, 64, SBUF_TRACE_ELE);
    con_n = 0;
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == 0 && w == HC_SBUF_REGISTERED);
    TEST_ASSERT(slot_used[0] && last_slot == 0U && last_len == 64U + 64U * 32U);
    TEST_ASSERT(strstr(con, "[hv] sbuf: pCPU0 trace buffer at 0x") != NULL);

    /* A refused registration leaves the old one in place. */
    init(hdr(PAGE), 64, SBUF_TRACE_ELE);
    hdr(PAGE)->magic = 0;
    TEST_ASSERT(reg(0, SBUF_TRACE, base + PAGE, &w) == -1 && w == SENT);
    init(hdr(PAGE), 4095, SBUF_TRACE_ELE);        /* over 128 KB */
    TEST_ASSERT(reg(0, SBUF_TRACE, base + PAGE, &w) == -1 && w == SENT);
    trace_2l(TRACE_VM_EXIT, 1, 2);
    TEST_ASSERT(h->tail == SBUF_TRACE_ELE);

    /* pCPU1's log is slot 1 * 2 + 1. */
    init(hdr(2 * PAGE), 8, SBUF_LOG_ELE);
    TEST_ASSERT(reg(1, SBUF_LOG, base + 2 * PAGE, &w) == 0 && last_slot == 3U);
    TEST_ASSERT(reg(1, SBUF_LOG, 0, &w) == 0 && w == HC_SBUF_REGISTERED && !slot_used[3]);
    TEST_ASSERT(reg(1, SBUF_LOG, 0, &w) == 0 && w == 0U);   /* none: 0 */
}

/* ---- trace events ---- */

static void test_trace(void)
{
    u64 base = (u64)(uintptr_t)ram, w;
    struct shared_buf *h = hdr(0);
    struct trace_entry *t = (struct trace_entry *)(ram + SBUF_HEAD_SIZE);

    init(h, 8, SBUF_TRACE_ELE);
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == 0 && w == HC_SBUF_REGISTERED);   /* replaces test_setup's */
    fake_now = 1234;
    trace_2l(TRACE_VMEXIT_VMCALL, 5, 6);
    TEST_ASSERT(h->tail == 32U);
    TEST_ASSERT(t[0].tsc == 1234U && t[0].id == TRACE_VMEXIT_VMCALL &&
                t[0].n_data == 2U && t[0].cpu == 0U && t[0].e == 5U && t[0].f == 6U);
    TEST_ASSERT(memcmp(&t[0], "\xd2\x04", 2) == 0);   /* ACRN layout: tsc first */
    TEST_ASSERT(((const u8 *)&t[0])[14] == 2U);       /* n_data at byte 14 */

    /* Another pCPU writes only its own buffer (none registered here). */
    on_pcpu(1);
    trace_2l(TRACE_VM_EXIT, 7, 8);
    on_pcpu(0);
    TEST_ASSERT(h->tail == 32U);

    /* An interrupt that traces in the middle of a put: dropped, counted,
     * no deadlock; the interrupted entry is still written whole. */
    nest = 1;
    trace_2l(TRACE_VM_EXIT, 9, 10);
    TEST_ASSERT(nest == 0 && h->tail == 64U && t[1].e == 9U && t[1].f == 10U);

    /* Full: 7 entries fit; the eighth and ninth are dropped. */
    for (u32 i = 0; i < 7U; i++)
        trace_2l(TRACE_VM_EXIT, i, 0);
    TEST_ASSERT(h->tail == 7U * 32U);
    TEST_ASSERT(reg(0, SBUF_TRACE, 0, &w) == 0 && w == (HC_SBUF_REGISTERED | (1U + 2U)));

    /* A corrupt tail stops the producer for good: even repaired, nothing is
     * written until the Service VM registers again. */
    init(h, 8, SBUF_TRACE_ELE);
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == 0 && w == 0U);
    h->tail = 8U * 32U;
    trace_2l(TRACE_VM_EXIT, 1, 1);
    TEST_ASSERT(h->tail == 8U * 32U);
    h->tail = 0;
    trace_2l(TRACE_VM_EXIT, 1, 1);
    TEST_ASSERT(h->tail == 0U);
    TEST_ASSERT(reg(0, SBUF_TRACE, base, &w) == 0 && w == (HC_SBUF_REGISTERED | HC_SBUF_STOPPED | 2U));
    trace_2l(TRACE_VM_EXIT, 1, 1);
    TEST_ASSERT(h->tail == 32U);
    TEST_ASSERT(reg(0, SBUF_TRACE, 0, &w) == 0 && w == HC_SBUF_REGISTERED);
}

/* ---- the log: leveled printk in ACRN's hvlog format ---- */

static const char *entry(const struct shared_buf *h, u32 i)
{
    return (const char *)h + SBUF_HEAD_SIZE + i * SBUF_LOG_ELE;
}

static void test_log(void)
{
    u64 base = (u64)(uintptr_t)ram + 4 * PAGE, w;
    struct shared_buf *h = hdr(4 * PAGE);
    char want[400], msg[400];

    /* Nothing registered: the console only. */
    con_n = 0;
    printk("plain %lu\n", 12345678901UL);
    TEST_ASSERT(strcmp(con, "plain 12345678901\n") == 0);

    /* The registration's own message is the first entry. */
    init(h, 16, SBUF_LOG_ELE);
    fake_now = 2500000;
    TEST_ASSERT(reg(0, SBUF_LOG, base, &w) == 0 && w == 0U);
    snprintf(want, sizeof(want),
             "[2500000us][cpu=0][sev=5][seq=1]:[hv] sbuf: pCPU0 log buffer at 0x%lx, 16 entries",
             (unsigned long)base);
    TEST_ASSERT(strcmp(entry(h, 0), want) == 0);   /* across entries: no newline, NUL-ended */
    TEST_ASSERT(h->tail == 2U * SBUF_LOG_ELE);
    h->head = h->tail;

    /* Console unchanged by the log: no prefix there. */
    con_n = 0;
    fake_now = 7;
    printk("hello %u\n", 42U);
    TEST_ASSERT(strcmp(con, "hello 42\n") == 0);
    TEST_ASSERT(strcmp(entry(h, 2), "[7us][cpu=0][sev=5][seq=2]:hello 42") == 0);
    h->head = h->tail;

    /* Below LOG_MEM_LEVEL: console only. Above: logged with its level. */
    con_n = 0;
    printk_level(LOG_DEBUG, "dbg\n");
    TEST_ASSERT(strcmp(con, "dbg\n") == 0 && h->tail == h->head);
    printk_level(LOG_ERROR, "err\n");
    TEST_ASSERT(strcmp(entry(h, 3), "[7us][cpu=0][sev=3][seq=3]:err") == 0);
    h->head = h->tail;

    /* Exactly two entries of text: a third, empty one ends it. */
    fake_now = 0;
    const char *pfx = "[0us][cpu=0][sev=5][seq=4]:";
    memset(msg, 'x', sizeof(msg));
    msg[160 - strlen(pfx)] = '\0';
    printk("%s", msg);
    TEST_ASSERT(h->tail == 7U * SBUF_LOG_ELE);
    TEST_ASSERT(strncmp(entry(h, 4), pfx, strlen(pfx)) == 0);
    TEST_ASSERT(entry(h, 5)[79] == 'x' && entry(h, 6)[0] == '\0');
    h->head = h->tail;

    /* Longer than 4 entries: cut at 320 bytes, then the empty end. */
    memset(msg, 'y', sizeof(msg));
    msg[sizeof(msg) - 1U] = '\0';
    printk("%s", msg);
    TEST_ASSERT(h->tail == 12U * SBUF_LOG_ELE);
    TEST_ASSERT(entry(h, 10)[79] == 'y' && entry(h, 11)[0] == '\0');
    h->head = h->tail;

    /* The ring fills mid-message: the rest is dropped. */
    h->head = h->tail = 0;
    for (u32 i = 0; i < 8U; i++)
        printk("%s", msg);
    TEST_ASSERT(h->tail == 15U * SBUF_LOG_ELE);
    TEST_ASSERT(reg(0, SBUF_LOG, 0, &w) == 0 && (u32)w > 0U &&
                (w & ~0xFFFFFFFFULL) == HC_SBUF_REGISTERED);

    /* Unregistered again: console only. */
    u32 tail = h->tail;
    printk("after\n");
    TEST_ASSERT(h->tail == tail);
}

/* Before any registration nothing reads per-CPU state: early boot prints
 * before percpu is bound (x86's GS base still 0). */
static void test_early(void)
{
    x86_this_percpu = NULL;
    con_n = 0;
    printk("early %u\n", 1U);
    trace_2l(TRACE_VM_EXIT, 1, 2);
    TEST_ASSERT(strcmp(con, "early 1\n") == 0);
    on_pcpu(0);
}

/* A printk of one whole line never lands inside the line another source
 * left open (the focused VM's raw bytes, the shell's echo): it gets a line
 * of its own, and the open line is written out again as it goes on. */
static void puts_raw(const char *s)
{
    while (*s != '\0')
        console_putc(*s++);
}

static void test_lines(void)
{
    char want[400];

    con_n = 0;
    puts_raw("GATE_44_EN");
    printk("VMX: launching VMID=%u\n", 3U);
    printk("[vm2] %s\n", "up");                      /* already at column 0 */
    TEST_ASSERT(strcmp(con, "GATE_44_EN\nVMX: launching VMID=3\n[vm2] up\n") == 0);
    puts_raw("D:0\r\n");
    TEST_ASSERT(strcmp(con, "GATE_44_EN\nVMX: launching VMID=3\n[vm2] up\n"
                            "GATE_44_END:0\r\n") == 0);

    /* At column 0 a line just goes out. The shell's "\b \b", Enter and
     * prompt continue the open line; its echo comes back after a cut. */
    con_n = 0;
    printk("[hv] x\n");
    puts_raw("a");
    printk("\b \b");
    printk("\nhv> ");
    printk("[vm1] y\n");
    puts_raw("l\n");
    TEST_ASSERT(strcmp(con, "[hv] x\na\b \b\nhv> \n[vm1] y\nhv> l\n") == 0);

    /* The focused VM is reset while its prompt is cut: the new guest's
     * first bytes do not bring the old prompt back. */
    con_n = 0;
    puts_raw("~ # ");
    printk("[hv] vwdt: VM1 timed out twice - reset\n");
    console_line_drop();
    puts_raw("early\n");
    TEST_ASSERT(strcmp(con, "~ # \n[hv] vwdt: VM1 timed out twice - reset\nearly\n") == 0);

    /* Longer than the kept line: cut, and its tail goes on alone. */
    con_n = 0;
    memset(want, 'x', 300);
    want[300] = '\0';
    puts_raw(want);
    printk("[hv] z\n");
    puts_raw("t\n");
    strcpy(want + 300, "\n[hv] z\nt\n");
    TEST_ASSERT(strcmp(con, want) == 0);
}

int main(void)
{
    svm_cfg.mem_base = (u64)(uintptr_t)ram;
    svm_cfg.mem_size = sizeof(ram);
    test_early();
    test_lines();
    test_put();
    test_setup();
    test_trace();
    test_log();
    test_early();       /* every registration dropped: back to none */

    printf("sbuf %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
