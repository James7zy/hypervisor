/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Per-pCPU deadline queues (ADR-0041, after ACRN's hv_timer): a sorted
 * singly linked list and a lock per pCPU. The lock is there for del from
 * another pCPU (VM reset / destroy); add and expire run on the queue's own
 * pCPU. BSS zero is an empty queue and an unlocked SPINLOCK_INIT.
 * ponytail: O(n) insert -- n is one slice plus at most NR_VMS x
 * VCPUS_PER_VM vCPU timers (and x86 pCPU0's console poll); use a heap
 * when that reaches the hundreds.
 */
#include <hv_timer.h>
#include <cpu.h>
#include <percpu.h>      /* NR_CPUS */
#include <spinlock.h>

static struct hv_timer *head[NR_CPUS];
static struct spinlock lock[NR_CPUS];

/* Under lock[p]. */
static void unlink(struct hv_timer *t, u32 p)
{
    struct hv_timer **pp = &head[p];

    while (*pp != NULL && *pp != t)
        pp = &(*pp)->next;
    if (*pp != NULL)
        *pp = t->next;
    t->next = NULL;
    __atomic_store_n(&t->pcpu, HV_TIMER_IDLE, __ATOMIC_RELEASE);
}

void hv_timer_del(struct hv_timer *t)
{
    u32 p = __atomic_load_n(&t->pcpu, __ATOMIC_ACQUIRE);

    if (p >= (u32)NR_CPUS)
        return;
    spin_lock(&lock[p]);
    if (t->pcpu == p)           /* not expired or moved meanwhile */
        unlink(t, p);
    spin_unlock(&lock[p]);
}

void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline)
{
    if (__atomic_load_n(&t->pcpu, __ATOMIC_ACQUIRE) != pcpu)
        hv_timer_del(t);        /* on another queue, or a no-op */
    spin_lock(&lock[pcpu]);

    struct hv_timer *old = head[pcpu], **pp = &head[pcpu];

    if (t->pcpu == pcpu)
        unlink(t, pcpu);

    /* After equal deadlines: first added, first run. */
    while (*pp != NULL && (*pp)->deadline <= deadline)
        pp = &(*pp)->next;
    t->deadline = deadline;
    t->next = *pp;
    *pp = t;
    __atomic_store_n(&t->pcpu, pcpu, __ATOMIC_RELEASE);
    /* A head that moved later (t was it) needs it too: no early interrupt. */
    bool changed = head[pcpu] != old || old == t;
    u64 dl = head[pcpu]->deadline;

    spin_unlock(&lock[pcpu]);
    if (changed)
        cpu_arch_timer_program(dl);
}

/* Timers are never freed (each is embedded in a static structure), so a
 * head read without the lock is safe to follow, if stale. */
u64 hv_timer_next(u32 pcpu)
{
    const struct hv_timer *t = __atomic_load_n(&head[pcpu], __ATOMIC_ACQUIRE);

    return t != NULL ? __atomic_load_n(&t->deadline, __ATOMIC_RELAXED) : ~0ULL;
}

void hv_timer_expire(u32 pcpu)
{
    u64 now = cpu_arch_now();

    for (;;) {
        spin_lock(&lock[pcpu]);
        struct hv_timer *t = head[pcpu];

        if (t == NULL || t->deadline > now) {
            u64 dl = t != NULL ? t->deadline : ~0ULL;

            spin_unlock(&lock[pcpu]);
            cpu_arch_timer_program(dl);
            return;
        }
        unlink(t, pcpu);
        spin_unlock(&lock[pcpu]);
        t->fn(t);               /* may add or del timers, itself included */
    }
}
