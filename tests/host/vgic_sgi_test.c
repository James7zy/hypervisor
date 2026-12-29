/* SPDX-License-Identifier: BSD-3-Clause */
/* The guest's ICC_SGI1R_EL1 relay (vgic_sgi.c) on the host, under ASan
 * and UBSan: which vCPUs a write marks, kicks and wakes, directed and
 * against a decoding of the register written out here, and the pending
 * bitmap's take / putback / clear. The scheduler, the physical GIC and
 * the list-register flush are stubs that record their calls. */
#include <string.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <sched.h>
#include "vgic.h"
#include "vgic_sgi.h"
#include "gic_v3.h"
#include "host_test.h"

int tests_run, tests_failed;

struct vm vm[NR_VMS];
static const struct vm_config cfg[NR_VMS] = {
    [0] = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 2 },
    [1] = { .vcpu_pcpu = { 1, 1 }, .nr_vcpus = 2 },   /* both vCPUs share pCPU1 */
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];

static u32 kicks[NR_CPUS], wakes[NR_VMS][VCPUS_PER_VM], flushes[NR_VMS][VCPUS_PER_VM], bad;
static u64 seed = 0x2545F4914F6CDD1DULL;

static u64 rnd(void)
{
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

static bool find(const struct vcpu *v, u32 *i, u32 *j)
{
    for (*i = 0; *i < (u32)NR_VMS; (*i)++)
        for (*j = 0; *j < (u32)VCPUS_PER_VM; (*j)++)
            if (v == &vm[*i].vcpu[*j])
                return true;
    return false;
}

void gic_kick_pcpu(u32 cpu) { if (cpu < (u32)NR_CPUS) kicks[cpu]++; else bad++; }
void sched_wake(struct vcpu *v) { u32 i, j; if (find(v, &i, &j)) wakes[i][j]++; else bad++; }
u32 vgic_lr_clr_withdraw(struct vcpu *v, u32 base, u32 mask)
{
    u32 i, j;

    if (!find(v, &i, &j) || base != 0U || mask == 0U || (mask & (mask - 1U)) != 0U)
        bad++;
    return 0U;
}
u32 vgic_lr_clr_asked(struct vcpu *v, u32 base, u32 mask)
{
    (void)v; (void)base; (void)mask;
    return 0U;
}
void vgic_flush(struct vcpu *v)
{
    u32 i, j;

    if (v != current_vcpu() || !find(v, &i, &j))
        bad++;
    else
        flushes[i][j]++;
}

static void reset(void)
{
    memset(vm, 0, sizeof(vm));
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i].config = &cfg[i];
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
        }
    }
    memset(kicks, 0, sizeof(kicks));
    memset(wakes, 0, sizeof(wakes));
    memset(flushes, 0, sizeof(flushes));
}

/* vm[i].vcpu[j], running on its own pCPU, writes ICC_SGI1R_EL1 = v (g1),
 * or ICC_SGI0R_EL1 / ICC_ASGI1R_EL1 (!g1) */
static void send_g(u32 i, u32 j, u64 v, bool g1)
{
    for (u32 b = 0; b < cfg[i].nr_vcpus; b++)       /* the targets are current */
        percpu[cfg[i].vcpu_pcpu[b]].cur_vcpu = &vm[i].vcpu[b];
    host_this_percpu = &percpu[cfg[i].vcpu_pcpu[j]];
    host_this_percpu->cur_vcpu = &vm[i].vcpu[j];
    vgic_sgi_trap(v, g1);
}

static void send(u32 i, u32 j, u64 v) { send_g(i, j, v, true); }

#define SGI(intid, list)   (((u64)(intid) << 24) | (u64)(list))
#define AFF1(a)            ((u64)(a) << 16)
#define AFF2(a)            ((u64)(a) << 32)
#define AFF3(a)            ((u64)(a) << 48)
#define RS(r)              ((u64)(r) << 44)
#define IRM                (1ULL << 40)

static void directed(void)
{
    struct vcpu *v0 = &vm[0].vcpu[0], *v1 = &vm[0].vcpu[1];

    reset();
    send(0, 0, SGI(3, 0x2));                      /* vCPU0 -> vCPU1 */
    TEST_ASSERT(v1->arch.sgi_pending == 1U << 3 && v0->arch.sgi_pending == 0U);
    TEST_ASSERT(kicks[1] == 1U && wakes[0][1] == 1U && flushes[0][0] == 0U);

    send(0, 0, SGI(5, 0x1));                      /* self: flushed, no kick, no wake */
    TEST_ASSERT(v0->arch.sgi_pending == 1U << 5 && flushes[0][0] == 1U);
    TEST_ASSERT(kicks[0] == 0U && kicks[1] == 1U && wakes[0][0] == 0U);

    send(0, 1, SGI(7, 0) | IRM | AFF1(9) | RS(3));   /* IRM: all but self, fields ignored */
    TEST_ASSERT(v0->arch.sgi_pending == ((1U << 5) | (1U << 7)) && v1->arch.sgi_pending == 1U << 3);
    TEST_ASSERT(kicks[0] == 1U && wakes[0][0] == 1U && flushes[0][1] == 0U);

    /* a list at another affinity or range names no vCPU of ours */
    reset();
    send(0, 0, SGI(1, 0x3) | AFF1(1));
    send(0, 0, SGI(1, 0x3) | AFF2(1));
    send(0, 0, SGI(1, 0x3) | AFF3(0x80));
    send(0, 0, SGI(1, 0x3) | RS(1));
    send(0, 0, SGI(1, 0x3) | RS(8));
    TEST_ASSERT(v0->arch.sgi_pending == 0U && v1->arch.sgi_pending == 0U);
    TEST_ASSERT(kicks[0] + kicks[1] == 0U && wakes[0][1] == 0U && flushes[0][0] == 0U);

    /* list bits past the VM's vCPUs are nobody; the other VM is never touched */
    send(0, 0, SGI(2, 0xFFFC));
    TEST_ASSERT(v0->arch.sgi_pending == 0U && v1->arch.sgi_pending == 0U);
    send(0, 0, SGI(15, 0xFFFF));
    TEST_ASSERT(v1->arch.sgi_pending == 1U << 15 && vm[1].vcpu[0].arch.sgi_pending == 0U &&
                vm[1].vcpu[1].arch.sgi_pending == 0U);

    /* a sibling on the same pCPU: woken, not kicked */
    reset();
    send(1, 0, SGI(4, 0x2));
    TEST_ASSERT(vm[1].vcpu[1].arch.sgi_pending == 1U << 4 && kicks[1] == 0U && wakes[1][1] == 1U);

    /* take hands out only the enabled bits; putback and clear */
    v0->arch.sgi_pending = 0x00F1U;
    TEST_ASSERT(vgic_sgi_take(v0, 0x0030U) == 0x0030U && v0->arch.sgi_pending == 0x00C1U);
    vgic_sgi_putback(v0, 0x0010U);
    TEST_ASSERT(v0->arch.sgi_pending == 0x00D1U);
    vgic_sgi_clear_pending(v0, 0x0081U);
    TEST_ASSERT(v0->arch.sgi_pending == 0x0050U);

    /* SGI0R / ASGI1R raise only what the target has in Group 0 */
    reset();
    vm[0].arch.vgicr[1].igroupr0 = 0xFFFFU & ~(1U << 6);   /* SGI 6: Group 0 */
    send_g(0, 0, SGI(5, 0x2), false);
    TEST_ASSERT(vm[0].vcpu[1].arch.sgi_pending == 0U && kicks[1] == 0U && wakes[0][1] == 0U);
    send_g(0, 0, SGI(6, 0x2), false);
    TEST_ASSERT(vm[0].vcpu[1].arch.sgi_pending == 1U << 6 && kicks[1] == 1U);
    send(0, 0, SGI(5, 0x2));                       /* SGI1R: either group */
    TEST_ASSERT(vm[0].vcpu[1].arch.sgi_pending == ((1U << 5) | (1U << 6)));
    vm[0].arch.vgicr[1].igroupr0 = 0U;
}

/* Random writes from random vCPUs, checked against the register decoded
 * here: the bits each vCPU gains, its kicks, wakes and flushes. */
static void fuzz(void)
{
    u32 delivered = 0, refused = 0;

    reset();
    for (u32 n = 0; n < 200000U; n++) {
        u64 r = rnd();
        u32 i = (u32)(r & 1U), j = (u32)((r >> 1) & 1U);
        u64 v = rnd();
        u32 want = 0;
        const bool g1 = (r & 0x100U) == 0U;

        if ((r & 0x30U) != 0U)               /* mostly the fields Linux uses */
            v &= (r & 0x40U) ? (0xFULL << 24 | 0xFFFFULL | IRM) : (0xFULL << 24 | 0x3ULL);
        else if ((r & 0x80U) != 0U)          /* one stray bit: every field bit, RES0 too */
            v = (v & (0xFULL << 24 | 0xFFFFULL)) | (1ULL << (rnd() % 64U));
        if (v & IRM)
            want = 3U & ~(1U << j);
        else if ((v & (AFF1(0xFF) | AFF2(0xFF) | AFF3(0xFF) | RS(0xF))) == 0ULL)
            want = (u32)v & 3U;

        u32 intid = (u32)(v >> 24) & 0xFU;
        u32 pend[NR_VMS][VCPUS_PER_VM], w[NR_VMS][VCPUS_PER_VM], f[NR_VMS][VCPUS_PER_VM];
        u32 k[NR_CPUS];

        for (u32 a = 0; a < (u32)NR_VMS; a++)
            for (u32 b = 0; b < (u32)VCPUS_PER_VM; b++)
                vm[a].vcpu[b].arch.sgi_pending = (rnd() & 1U) ? 0U : (u32)rnd() & 0xFFFFU;
        for (u32 a = 0; a < (u32)NR_VMS; a++)
            for (u32 b = 0; b < (u32)VCPUS_PER_VM; b++) {
                pend[a][b] = vm[a].vcpu[b].arch.sgi_pending;
                vm[a].arch.vgicr[b].igroupr0 = (u32)rnd();
            }
        memcpy(w, wakes, sizeof(w));
        memcpy(f, flushes, sizeof(f));
        memcpy(k, kicks, sizeof(k));

        send_g(i, j, v, g1);

        u32 kicked = 0;

        for (u32 a = 0; a < (u32)NR_VMS; a++)
            for (u32 b = 0; b < (u32)VCPUS_PER_VM; b++) {
                bool t = a == i && (want & (1U << b)) != 0U &&
                         (g1 || (vm[a].arch.vgicr[b].igroupr0 & (1U << intid)) == 0U);
                u32 exp = pend[a][b] | (t ? 1U << intid : 0U);

                if (vm[a].vcpu[b].arch.sgi_pending != exp)
                    bad++;
                if (wakes[a][b] - w[a][b] != ((t && b != j) ? 1U : 0U))
                    bad++;
                if (flushes[a][b] - f[a][b] != ((t && b == j) ? 1U : 0U))
                    bad++;
                if (t && b != j && cfg[i].vcpu_pcpu[b] != cfg[i].vcpu_pcpu[j])
                    kicked++;
            }
        for (u32 c = 0; c < (u32)NR_CPUS; c++)
            kicked -= kicks[c] - k[c];
        if (kicked != 0U)
            bad++;
        if (want != 0U)
            delivered++;
        else
            refused++;
    }
    TEST_ASSERT(bad == 0U && delivered > 50000U && refused > 50000U);
    printf("vgic_sgi fuzz: %u writes delivered, %u named nobody\n", delivered, refused);
}

/* a 1-vCPU VM: neither a list nor IRM reaches the empty slot 1 */
static void one_vcpu(void)
{
    static const struct vm_config one = { .vcpu_pcpu = { 0, 1 }, .nr_vcpus = 1 };

    reset();
    vm[0].config = &one;
    send(0, 0, SGI(3, 0x2));
    send(0, 0, SGI(4, 0) | IRM);
    TEST_ASSERT(vm[0].vcpu[1].arch.sgi_pending == 0U && kicks[1] == 0U &&
                wakes[0][1] == 0U && flushes[0][1] == 0U);
    send(0, 0, SGI(5, 0x3));                      /* self still reached */
    TEST_ASSERT(vm[0].vcpu[0].arch.sgi_pending == 1U << 5);
}

int main(void)
{
    one_vcpu();
    directed();
    TEST_ASSERT(bad == 0U);
    fuzz();
    printf("vgic_sgi_test: %d run, %d failed\n", tests_run, tests_failed);
    return tests_failed != 0;
}
