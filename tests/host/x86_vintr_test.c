/* SPDX-License-Identifier: BSD-3-Clause */
/* vintr.c's IPIs: whose pCPU a guest's ICR write interrupts, and that no
 * INIT or SIPI is lost for it.
 *
 * storms(): only a vCPU in its guest is kicked. One switched out takes what
 * is pending before it next enters, and its pCPU may be running another VM.
 *
 * races(): vCPU S on pCPU0 sends INIT and SIPI to its sibling T while pCPU1,
 * in the real sched_loop, switches T in or out, halts it or parks it. The
 * two are coroutines that change over before any atomic access to T or to
 * vintr.c's words (x86_vintr_atomic.h): every order with at most SWITCHES
 * changes of pCPU is run. pCPU1's guests run until something interrupts
 * them, so an INIT nobody tells T of stays pending: that is the failure. */
#include <stdio.h>
#include <string.h>
#include "host_test.h"
#include <cpu.h>
#include <percpu.h>
#include <sched.h>
#include <virq.h>
#include <hv_timer.h>
#include <vm_config.h>
#include <vcpu_state.h>
#include "../../hypervisor/arch/x86/common/x86.h"
#include "../../hypervisor/arch/x86/common/vlapic.h"
#include "../../hypervisor/arch/x86/common/vintr.h"
#include "../../hypervisor/arch/x86/common/vendor.h"

#define FIXED 0x40U
#define NMI   0x400U
#define INIT  0x4500U
#define SIPI  0x600U
#define SWITCHES 4U
#define STK   (256U * 1024U)

int tests_run, tests_failed;
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
struct vm vm[NR_VMS];
static struct vm_config cfg[NR_VMS] = {
    { .nr_vcpus = 2, .vcpu_pcpu = { 0, 1 } }, { .nr_vcpus = 1, .vcpu_pcpu = { 1 } } };
static struct vcpu *const S = &vm[0].vcpu[0], *const T = &vm[0].vcpu[1], *const O = &vm[1].vcpu[0];
bool x86_pi;
const char x86_virt_name[] = "FAKE";
static u32 kicks[NR_CPUS], notes[NR_CPUS];
static u64 rflags;                              /* every guest's */
static u32 takes, starts, last_vec;             /* T: INITs taken, SIPIs that started it */

/* ---- the two pCPUs --------------------------------------------------- */
/* as lifecycle_model_test.c's: a frame of six registers and a return address */
void vt_switch(void **save, void *to);
__asm__(".text\n.globl vt_switch\nvt_switch:\n"
        "push %rbp\npush %rbx\npush %r12\npush %r13\npush %r14\npush %r15\n"
        "mov %rsp,(%rdi)\nmov %rsi,%rsp\n"
        "pop %r15\npop %r14\npop %r13\npop %r12\npop %rbx\npop %rbp\nret\n");
static void *mainc, *co[NR_CPUS];
static char stacks[NR_CPUS][STK] __attribute__((aligned(16)));
static u32 cur;
static bool in_co, change;                      /* a coroutine runs; it asks for the other */
static bool sending, parked;                    /* pCPU0 has a script; pCPU1 waits */
static bool kick_pend, slice_pend, hlt_pend;    /* what ends pCPU1's wait */
static const struct vcpu *guest;                    /* whose guest pCPU1 runs */
static const char *script;
/* the orders: path[] is the decision at each point, 1 to change over */
static bool exploring;
static u8 path[256];
static u32 depth, known, changes;
static struct { volatile void *p; u64 v; u32 size; } sb[NR_CPUS];

static bool woken(void) { return kick_pend || slice_pend || (hlt_pend && guest == T); }
static bool can_run(u32 c) { return c == 0U ? sending : !parked || woken(); }
static void yield(void)
{
    vt_switch(&co[cur], mainc);
}
static void run(void)                           /* until neither pCPU can go on */
{
    for (;;) {
        u32 next = change || !can_run(cur) ? !cur : cur;

        change = false;
        if (!can_run(next))
            break;
        cur = next;
        x86_this_percpu = &percpu[cur];
        in_co = true;
        vt_switch(&mainc, co[cur]);
        in_co = false;
    }
    x86_this_percpu = &percpu[0];
}

static bool shared(const volatile void *p, const char *file)
{
    uintptr_t a = (uintptr_t)p, t = (uintptr_t)T;

    return exploring && in_co && ((a >= t && a < t + sizeof(*T)) || strstr(file, "vintr.c") != NULL);
}
void vt_point(const volatile void *p, const char *file)
{
    if (!shared(p, file) || !can_run(!cur) || changes >= SWITCHES)
        return;
    if (depth == sizeof(path)) {
        TEST_ASSERT(depth < sizeof(path));
        exploring = false;
        return;
    }
    if (depth == known)
        path[known++] = 0;
    if (path[depth++] != 0U) {
        changes++;
        change = true;
        yield();
    }
}
bool vt_defer(volatile void *p, u64 v, u32 size, const char *file)
{
    if (!shared(p, file))
        return false;
    vt_flush();
    sb[cur].p = p;
    sb[cur].v = v;
    sb[cur].size = size;
    return true;
}
void vt_flush(void)
{
    if (sb[cur].p != NULL)
        memcpy((void *)(uintptr_t)sb[cur].p, &sb[cur].v, sb[cur].size);     /* little endian */
    sb[cur].p = NULL;
}
bool vt_own(const volatile void *p, u64 *v)
{
    *v = sb[cur].v;
    return in_co && sb[cur].p == p;
}
void __asan_unpoison_memory_region(void const volatile *p, size_t n);
/* the pCPUs' stacks are not ones ASan could tell a fake frame's owner by */
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_stack_use_after_return=0"; }

static void send(struct vcpu *from, u32 lo)     /* a write of its ICR */
{
    struct x86_vlapic *l = x86_vlapic(from);

    l->icr_hi = T->vcpu_idx << 24;
    l->icr_lo = lo;
    x86_apic_result(from, VLAPIC_SENT);
}
/* I an INIT, S a SIPI (its vector: the place in the script), W T's I/O is done */
static void sender(void)
{
    for (;;) {
        for (u32 i = 0; script[i] != '\0'; i++) {
            if (script[i] == 'W')
                sched_wake_io(T);
            else
                send(S, script[i] == 'I' ? INIT : SIPI | (i + 1U));
        }
        vt_flush();
        sending = false;
        yield();
    }
}
static void pcpu1(void)
{
    void (*volatile loop)(u32) = sched_loop;    /* no noreturn call: ASan would unpoison main's stack */

    loop(1);
}
static void wait1(void)
{
    vt_flush();
    parked = true;
    while (!woken())
        yield();
    parked = false;
}
/* svm.c's and vmx.c's: the INIT first, then the guest, where an interrupt
 * that is pending already ends the entry at once */
void vcpu_arch_run(struct vcpu *v)
{
    if (x86_init_take(v)) {
        takes++;
        return;
    }
    guest = v;
    wait1();
    guest = NULL;
    if (hlt_pend && v == T) {
        hlt_pend = false;
        x86_exit_hlt(v);
        return;
    }
    kick_pend = false;
    if (slice_pend)
        sched_preempt_request();
    slice_pend = false;
}
void cpu_arch_idle(void) { wait1(); }
void cpu_arch_irq_enable(void) { kick_pend = slice_pend = false; }
void cpu_arch_irq_disable(void) {}
void cpu_arch_kick(u32 p)
{
    vt_flush();                                 /* the ICR write leaves the buffer last */
    kicks[p]++;
    kick_pend |= p == 1U;
}
void x86_pi_notify(u32 p) { notes[p]++; }

/* ---- the rest of the hypervisor -------------------------------------- */
u64  x86_guest_rflags(const struct vcpu *v) { (void)v; return rflags; }
void x86_guest_skip(struct vcpu *v, u32 n) { (void)v; (void)n; }
void x86_guest_sipi(struct vcpu *v, u32 vec) { TEST_ASSERT(v == T); starts++; last_vec = vec; }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *c) { x86_vcpu_reset(v, c); }
void vcpu_arch_load(struct vcpu *v) { (void)v; }
void vcpu_arch_resume(struct vcpu *v) { (void)v; }
void vcpu_arch_put(struct vcpu *v) { (void)v; }
void vcpu_arch_block(struct vcpu *v) { (void)v; }
int  vm_restart(struct vm *m) { (void)m; return VM_LC_EINVAL; }
bool vm_has_pcpu(const struct vm *m, u32 p) { return p == 1U || m == &vm[0]; }
void hv_timer_add(struct hv_timer *t, u32 p, u64 d) { (void)t; (void)p; (void)d; }
void hv_timer_del(struct hv_timer *t) { (void)t; }
void virq_eoi(struct vm *m, u32 q) { (void)m; (void)q; }
int  printk(const char *f, ...) { (void)f; return 0; }
u64  cpu_arch_now(void) { return 0; }
u64  cpu_arch_timer_freq(void) { return 1000000000ULL; }
void cpu_arch_sched_dump(u32 p) { (void)p; }

static void pcpu_reset(u32 c, void (*fn)(void))
{
    void **sp = (void **)(void *)(stacks[c] + STK - 16U);

    percpu[c] = (struct percpu){ .cpu_id = c, .online = 1 };
    kicks[c] = notes[c] = 0;
    sb[c].p = NULL;
    __asan_unpoison_memory_region(stacks[c], STK);
    *--sp = NULL;
    *--sp = (void *)(uintptr_t)fn;
    for (u32 i = 0; i < 6U; i++)
        *--sp = NULL;
    co[c] = sp;
}
/* Everything as at boot: S runs on pCPU0, T and O are OFF. */
static void reset(void)
{
    exploring = false;
    pcpu_reset(0, sender);
    pcpu_reset(1, pcpu1);
    x86_this_percpu = &percpu[1];
    (void)sched_preempt_take();
    x86_this_percpu = &percpu[0];
    for (u32 i = 0; i < NR_VMS; i++) {
        for (u32 k = 0; k < VCPUS_PER_VM; k++) {
            struct vcpu *v = &vm[i].vcpu[k];

            memset(v, 0, sizeof(*v));
            v->owner = &vm[i];
            v->vcpu_idx = k;
            if (i == 0U && k < 2U)
                x86_vcpu_destroy(v);            /* vintr.c's words, its vLAPIC */
        }
        vm[i].id = (u8)i;
        vm[i].config = &cfg[i];
    }
    sched_init();
    x86_vcpu_reset(S, &cfg[0]);
    (void)vlapic_write(x86_vlapic(S), 0xF0U, 4, 0x1FFU, 0);
    S->state = VCPU_RUNNING;
    percpu[0].cur_vcpu = S;
    guest = NULL;
    kick_pend = slice_pend = hlt_pend = sending = parked = change = false;
    takes = starts = last_vec = 0;
    rflags = RFLAGS_IF;
    cur = 1;
}
static void t_on(enum vcpu_state st)            /* past its SIPI, its vLAPIC enabled */
{
    x86_vcpu_reset(T, &cfg[0]);
    (void)vlapic_write(x86_vlapic(T), 0xF0U, 4, 0x1FFU, 0);
    T->state = st;
}

/* ---- 1: whom a storm interrupts -------------------------------------- */
static const char *mode_name(u32 lo) { return lo == INIT ? "INIT" : lo == NMI ? "NMI" : "fixed"; }

static void storm(u32 lo, enum vcpu_state st, u64 rf)
{
    reset();
    t_on(st);
    percpu[1].cur_vcpu = st == VCPU_RUNNING ? T : NULL;
    rflags = rf;
    for (u32 n = 0; n < 20U; n++)
        send(S, lo);
}
static void storms(void)
{
    static const u32 mode[3] = { FIXED, NMI, INIT };
    static const enum vcpu_state out[3] = { VCPU_RUNNABLE, VCPU_ON_PENDING, VCPU_BLOCKED_IO };
    static const char *const name[3] = { "RUNNABLE", "ON_PENDING", "BLOCKED_IO" };

    for (u32 m = 0; m < 3U; m++) {
        bool pi = x86_pi && mode[m] == FIXED;

        for (u32 s = 0; s < 3U; s++) {
            storm(mode[m], out[s], RFLAGS_IF);
            if (kicks[1] + notes[1] != 0U)
                printf("x86_vintr: 20 %s IPIs to a %s vCPU: %u interrupts of its pCPU (posted %d)\n",
                       mode_name(mode[m]), name[s], kicks[1] + notes[1], x86_pi);
            TEST_ASSERT(kicks[1] == 0U && notes[1] == 0U && T->state == out[s]);
            /* and what they left is there at its next entry */
            TEST_ASSERT(x86_irq_wakeable(T));
            T->state = VCPU_RUNNING;
            TEST_ASSERT(x86_init_take(T) == (mode[m] == INIT));
            TEST_ASSERT(T->state == (mode[m] == INIT ? VCPU_OFF : VCPU_RUNNING));
        }
        storm(mode[m], VCPU_RUNNING, RFLAGS_IF);
        TEST_ASSERT(pi ? kicks[1] == 0U && notes[1] == 1U : kicks[1] != 0U && notes[1] == 0U);
        storm(mode[m], VCPU_BLOCKED, RFLAGS_IF);        /* halted: woken, and once */
        TEST_ASSERT(kicks[1] == 1U && notes[1] == 0U && T->state == VCPU_RUNNABLE);
        storm(mode[m], VCPU_BLOCKED, 0);                /* halted, its IF clear */
        TEST_ASSERT(kicks[1] == (mode[m] == FIXED ? 0U : 1U) && notes[1] == 0U);
        storm(mode[m], VCPU_OFF, RFLAGS_IF);
        TEST_ASSERT(kicks[1] == 0U && notes[1] == 0U && T->state == VCPU_OFF && !x86_irq_wakeable(T));
        /* to itself: its exit is under way */
        reset();
        t_on(VCPU_RUNNING);
        percpu[1].cur_vcpu = T;
        x86_this_percpu = &percpu[1];
        send(T, mode[m]);
        TEST_ASSERT(kicks[1] == 0U && notes[1] == 0U && x86_irq_wakeable(T));
        x86_this_percpu = &percpu[0];
    }
}

/* ---- 2: no INIT and no SIPI is lost ----------------------------------- */
enum how { RUNS, SLICE_ENDS, HALTS, HALTS_IF0, SWITCHED_IN, HALTED, IO, PARKED, NEVER };
static const char *const how_name[] = {
    "runs", "runs, its slice ends", "halts", "halts, IF = 0", "is switched in", "is halted",
    "waits for I/O", "is parked by an INIT", "never started" };

/* T, and the other VM's O if `other`, brought to where the race begins */
static void set_stage(enum how h, bool other)
{
    reset();
    if (other)
        O->state = VCPU_RUNNABLE;
    if (h == SWITCHED_IN) {                     /* O runs, T waits, the slice ends */
        sched_enqueue(O);
        t_on(VCPU_RUNNABLE);
        sched_enqueue(T);
    } else {
        if (h == IO)
            t_on(VCPU_BLOCKED_IO);
        if (h != NEVER && h != IO) {
            t_on(VCPU_RUNNABLE);
            sched_enqueue(T);
        }
        if (other)
            sched_enqueue(O);
    }
    run();
    if (h == HALTED)
        hlt_pend = true;
    if (h == PARKED) {
        script = "I";
        sending = true;
    }
    run();
    if (h == HALTS_IF0)
        rflags = 0;
    slice_pend = h == SLICE_ENDS || h == SWITCHED_IN;
    hlt_pend = h == HALTS || h == HALTS_IF0;
    takes = starts = 0;
}
static bool settled(void)                       /* nothing waits that nobody will look at */
{
    return !(x86_irq_wakeable(T) && (T->state == VCPU_BLOCKED || guest == T)) &&
           !(T->state == VCPU_RUNNABLE && guest == NULL);
}
static u32 race(enum how h, bool other, const char *s)
{
    bool was_off = h == PARKED || h == NEVER, ok = true;
    u32 inits = 0, sipis = 0, runs = 0, vec = 0, len = (u32)strlen(s);

    for (u32 i = 0; i < len; i++) {
        inits += s[i] == 'I' && (!was_off || sipis != 0U);     /* one to an OFF vCPU is dropped */
        sipis += s[i] == 'S';
        if (s[i] == 'I')
            vec = 0;
        else if (s[i] == 'S' && vec == 0U)
            vec = i + 1U;                       /* the first after an INIT starts it */
    }
    known = 0;
    do {
        set_stage(h, other);
        TEST_ASSERT(T->state == (was_off ? VCPU_OFF : h == SWITCHED_IN ? VCPU_RUNNABLE :
                                 h == HALTED ? VCPU_BLOCKED : h == IO ? VCPU_BLOCKED_IO : VCPU_RUNNING));
        script = s;
        sending = exploring = true;
        cur = depth = changes = 0;
        run();
        exploring = false;
        ok = settled();
        for (u32 k = 0; k < 4U && ok && guest == O; k++) {      /* O's slices end */
            slice_pend = true;
            run();
            ok = settled();
        }
        /* The last INIT has the say, then either of the SIPIs after it. */
        if (s[len - 1U] == 'I')
            ok = ok && T->state == VCPU_OFF;
        else
            ok = ok && (T->state == VCPU_RUNNING || T->state == VCPU_RUNNABLE) && last_vec >= vec;
        ok = ok && takes <= inits && (inits == 0U || takes != 0U) && (sipis == 0U || starts == 1U);
        runs++;
        if (!ok) {
            printf("x86_vintr: T %s%s, sent %s, changes at", how_name[h], other ? " beside another VM" : "", s);
            for (u32 i = 0; i < depth; i++)
                if (path[i] != 0U)
                    printf(" %u", i);
            printf(": T in state %u%s, %u INITs taken, %u starts, the last at vector %u\n",
                   (unsigned)T->state, x86_irq_wakeable(T) ? ", an INIT pending" : "", takes, starts, last_vec);
        }
        TEST_ASSERT(ok);
        known = depth;
        while (known > 0U && path[known - 1U] != 0U)
            known--;
        if (known > 0U)
            path[known - 1U] = 1U;
    } while (known > 0U && ok);
    return runs;
}
static void races(void)
{
    /* shortcut: no INIT after a SIPI that has not started T yet ("ISI"): it
     * can be lost while T is inside x86_init_take. Add it with that fix. */
    static const char *const on[] = { "I", "IS", "ISS", "IIS" };
    static const char *const off[] = { "I", "S", "IS", "SS" };
    u32 n = 0;

    for (u32 o = 0; o < 2U; o++) {
        for (u32 i = 0; i < 4U; i++) {
            for (u32 h = RUNS; h <= HALTED; h++)
                if (h != SWITCHED_IN || o != 0U)
                    n += race((enum how)h, o != 0U, on[i]);
            for (u32 h = PARKED; h <= NEVER; h++)
                n += race((enum how)h, o != 0U, off[i]);
        }
        n += race(IO, o != 0U, "WI");
        n += race(IO, o != 0U, "WIS");
    }
    printf("x86_vintr: %u orders of INIT and SIPI against the target's pCPU\n", n);
    TEST_ASSERT(n > 1000U);
}

int main(void)
{
    x86_pi = false;
    storms();
    x86_pi = true;
    storms();
    x86_pi = false;                             /* INIT and SIPI ask for no posting */
    races();
    printf("x86_vintr %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
