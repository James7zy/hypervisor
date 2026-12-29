/* SPDX-License-Identifier: BSD-3-Clause */
/* The product's ticket lock (include/spinlock.h) with an __atomic ticket
 * and waiters that yield (yield_spinlock.h): one holder at a time, and
 * served in the order of the tickets. */
#include <stdio.h>
#include <threads.h>
#include <unistd.h>
#include <spinlock.h>

#define N      4U
#define ROUNDS 100000U

static struct spinlock lock = SPINLOCK_INIT;
static u32 ready, held, total, overlaps, order[N], served;

static int holder(void *arg)
{
    (void)arg;
    for (u32 i = 0; i < ROUNDS; i++) {
        /* all at the lock at once; yield only on a crowded host */
        __atomic_fetch_add(&ready, 1U, __ATOMIC_RELAXED);
        for (u32 n = 0; __atomic_load_n(&ready, __ATOMIC_RELAXED) < N * (i + 1U); n++)
            if (n > 1000U)
                cpu_arch_relax();
        spin_lock(&lock);
        if (__atomic_exchange_n(&held, 1U, __ATOMIC_RELAXED) != 0U)
            overlaps++;
        total++;
        __atomic_store_n(&held, 0U, __ATOMIC_RELAXED);
        spin_unlock(&lock);
    }
    return 0;
}

static int waiter(void *arg)
{
    spin_lock(&lock);
    order[served++] = (u32)(uintptr_t)arg;
    spin_unlock(&lock);
    return 0;
}

int main(void)
{
    thrd_t t[N];
    u32 bad = 0U;

    alarm(60U);             /* a ticket given out twice hangs the waiters */
    for (u32 i = 0; i < N; i++)
        if (thrd_create(&t[i], holder, NULL) != thrd_success)
            return 2;
    for (u32 i = 0; i < N; i++)
        thrd_join(t[i], NULL);

    /* one more waiter at a time, each with its ticket before the next */
    lock = (struct spinlock){ ~0U - 1U, ~0U - 1U };     /* the tickets wrap */
    spin_lock(&lock);
    for (u32 i = 0; i < N; i++) {
        if (thrd_create(&t[i], waiter, (void *)(uintptr_t)i) != thrd_success)
            return 2;
        while (__atomic_load_n(&lock.next, __ATOMIC_ACQUIRE) != i)
            cpu_arch_relax();
    }
    bad += served != 0U;                                /* none got in */
    spin_unlock(&lock);
    for (u32 i = 0; i < N; i++)
        thrd_join(t[i], NULL);
    for (u32 i = 0; i < N; i++)
        bad += order[i] != i;

    printf("spinlock %s: %u overlaps, %u of %u rounds, %u out of order\n",
           overlaps || bad || total != N * ROUNDS ? "FAIL" : "PASS",
           overlaps, total, N * ROUNDS, bad);
    return overlaps || bad || total != N * ROUNDS;
}
