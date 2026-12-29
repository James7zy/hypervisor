/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * the order in which the generic scheduling path calls the arch
 * hooks, checked on the real sched_loop and hypercall_dispatch against the
 * shared fake's call log (fake_arch.c, which also asserts per call: put only
 * the resident and only RUNNABLE/BLOCKED_IO, run only the RUNNING resident,
 * load only before the first entry, resume only after it, io_complete only
 * on a waiting vCPU). Every backend (ARM, AMD, Intel) relies on these:
 *
 *   1. the first entry since CPU_ON is a load, every later switch-in a
 *      resume; a self re-pick (and the RUNNING fast path) calls neither;
 *   2. put on switch-away (and pause exclusion), never on a self re-pick;
 *   3. a vCPU that blocked (the arch's block saved it) is never put;
 *   4. io_complete lands before the wake that makes the vCPU runnable;
 *   5. the quantum's hv_timer is re-armed before every entry that follows a
 *      pick. The slice is the only timer here, so each re-arm moves the queue
 *      head and shows as one cpu_arch_timer_program; with other hv_timers the
 *      hook runs only when the head changes.
 *
 * "run only the RUNNING resident" is the fake's single-threaded check, not a
 * backend guarantee: a remote CPU_OFF may land between the pick and the run.
 */
#include <setjmp.h>
#include <sched.h>
#include <cpu.h>
#include <hypercall.h>
#include <io_req.h>
#include <vm_config.h>
#include "fake_arch.h"
#include "host_test.h"

int tests_run;
int tests_failed;
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
static const struct vm_config config = { .vcpu_pcpu = {0, 0}, .nr_vcpus = 2 };
static jmp_buf finished;
static unsigned runs;
static enum { YIELD, BLOCK } on_first_run;

#define A (&vm[0].vcpu[0])
#define B (&vm[1].vcpu[0])

/* Not scheduling hooks: lifecycle, console, logging (inert here). */
const struct vm_config vm_configs[NR_VMS];
int printk(const char *fmt, ...) { (void)fmt; return 0; }
int vm_arch_create(struct vm *m) { (void)m; return 0; }
int vm_arch_destroy(struct vm *m) { (void)m; return VM_LC_ENOSYS; }
void vcpu_arch_destroy(struct vcpu *v) { (void)v; }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *c) { (void)v; (void)c; }
void iommu_vm_release(struct vm *m) { (void)m; }
bool iommu_vm_owns(const struct vm *m) { (void)m; return false; }
void iommu_vm_ram_ro(const struct vm *m) { (void)m; }
void iommu_vm_map(struct vm *m, u64 gpa, u64 len) { (void)m; (void)gpa; (void)len; }
void iommu_vm_unmap(struct vm *m, u64 gpa, u64 len) { (void)m; (void)gpa; (void)len; }
void vuart_reset(struct vm *m) { (void)m; }
void vwdt_reset(struct vm *m) { (void)m; }
void board_irq_owners_init(void) {}

/* Each vCPU's first run gives the pCPU up (a WFI yield, or a block the
 * arch already saved); the third run overall ends the case. */
static void run(struct vcpu *v)
{
    if (++runs == 3)
        longjmp(finished, 1);
    if (on_first_run == BLOCK && v == A) {
        TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_BLOCK) == 0);
        return;                     /* vcpu_arch_block saved it: no put owed */
    }
    TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_YIELD) == 0);
    sched_yield_cur();
}

static void idle(void) { longjmp(finished, 1); }

static void setup(bool with_b)
{
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i] = (struct vm){ .id = i, .config = &config, .lc = VM_LC_STARTED };
        for (u32 j = 0; j < VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
        }
    }
    A->state = VCPU_RUNNABLE;
    if (with_b)
        B->state = VCPU_RUNNABLE;
    percpu[0] = (struct percpu){ .cpu_id = 0 };
    runs = 0;
    fake_reset();
    sched_init();
}

static void loop(void)
{
    if (!setjmp(finished))
        sched_loop(0);
}

/* The vCPU hooks in order, kicks and timer programs left out. */
static unsigned vcpu_calls(struct fake_call *out, unsigned max)
{
    unsigned n = 0;

    for (unsigned i = 0; i < fake_n && i < FAKE_LOG_MAX && n < max; i++)
        if (fake_log[i].v != NULL)
            out[n++] = fake_log[i];
    return n;
}

static bool is(const struct fake_call *c, enum fake_hook h, const struct vcpu *v)
{
    return c->hook == h && c->v == v;
}

/* Contract 5: between each load/resume and the run that follows it (and
 * between consecutive runs of a self re-pick) a quantum was programmed.
 * Only for cases without a RUNNING fast-path entry, which keeps its deadline. */
static void check_quantum_before_run(void)
{
    bool armed = false;

    for (unsigned i = 0; i < fake_n && i < FAKE_LOG_MAX; i++) {
        switch (fake_log[i].hook) {
        case F_LOAD: case F_RESUME: armed = false; break;
        case F_TIMER_PROGRAM: armed = true; break;
        case F_RUN: TEST_ASSERT(armed); armed = false; break;
        default: break;
        }
    }
}

/* Contracts 1, 2, 5: A and B take turns. */
static void switch_case(void)
{
    struct fake_call c[9];
    unsigned n;

    on_first_run = YIELD;
    setup(true);
    loop();
    n = vcpu_calls(c, 9);
    TEST_ASSERT(n == 8);
    if (n != 8)
        return;
    TEST_ASSERT(is(&c[0], F_LOAD, A) && is(&c[1], F_RUN, A));
    TEST_ASSERT(is(&c[2], F_PUT, A) && is(&c[3], F_LOAD, B) && is(&c[4], F_RUN, B));
    TEST_ASSERT(is(&c[5], F_PUT, B) && is(&c[6], F_RESUME, A) && is(&c[7], F_RUN, A));
    check_quantum_before_run();
}

/* Contract 2: alone, A's yield re-picks A: no put, no load or resume. */
static void self_repick_case(void)
{
    on_first_run = YIELD;
    setup(false);
    loop();
    TEST_ASSERT(fake_count(F_LOAD, A) == 1);
    TEST_ASSERT(fake_count(F_PUT, NULL) == 0 && fake_count(F_RESUME, NULL) == 0);
    TEST_ASSERT(fake_count(F_RUN, A) == 3);
    check_quantum_before_run();
}

/* Contract 3: A blocks, B takes the pCPU: A is not put. */
static void block_case(void)
{
    on_first_run = BLOCK;
    setup(true);
    loop();
    TEST_ASSERT(fake_count(F_PUT, A) == 0);
    TEST_ASSERT(fake_count(F_LOAD, B) == 1 && fake_count(F_RUN, B) >= 1);
    TEST_ASSERT(__atomic_load_n(&A->state, __ATOMIC_ACQUIRE) == VCPU_BLOCKED);
}

/* Contract 4: the Service VM completes B's MMIO read. */
static void io_case(void)
{
    struct io_req_page *page;
    struct acrn_mmio_request req = { .direction = ACRN_IOREQ_DIR_READ,
                                     .address = 0x09010000, .size = 4 };
    struct acrn_io_request *slot;
    u64 ret = 0;
    unsigned done = FAKE_LOG_MAX, kick = FAKE_LOG_MAX;

    setup(false);
    io_req_pages_init(NR_VMS);
    page = io_req_page_get(1);
    TEST_ASSERT(page != NULL);
    if (page == NULL)
        return;
    io_req_page_init(page);
    B->state = VCPU_BLOCKED_IO;
    B->io_wait.active = true;
    slot = io_req_publish(page, 0, &req, 0);
    TEST_ASSERT(slot != NULL);
    if (slot == NULL)
        return;
    __atomic_store_n(&slot->processed, ACRN_IOREQ_STATE_COMPLETE, __ATOMIC_RELEASE);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_IO_REQ_DONE,
                                   (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    for (unsigned i = 0; i < fake_n && i < FAKE_LOG_MAX; i++) {
        if (is(&fake_log[i], F_IO_COMPLETE, B) && done == FAKE_LOG_MAX)
            done = i;
        if (fake_log[i].hook == F_KICK && kick == FAKE_LOG_MAX)
            kick = i;
    }
    TEST_ASSERT(done < kick && kick < FAKE_LOG_MAX);  /* complete, then wake */
    TEST_ASSERT(__atomic_load_n(&B->state, __ATOMIC_ACQUIRE) == VCPU_RUNNABLE);
    TEST_ASSERT(!B->io_wait.active);
}

int main(void)
{
    fake_ops = (struct fake_arch_ops){ .run = run, .idle = idle };
    switch_case();
    self_repick_case();
    block_case();
    io_case();
    printf("hook contract %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
