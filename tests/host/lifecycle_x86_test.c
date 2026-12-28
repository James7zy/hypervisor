/* SPDX-License-Identifier: BSD-3-Clause */
/* What a vCPU left in the SSE and debug registers must not be in them when
 * its VM has been reset (lifecycle_model_test.c's check 3, on x86, where
 * vcpu_arch_load takes both from memory): the real SVM backend's save and
 * restore, on this CPU's own XMM registers, under the real sched_loop. VMX's
 * put and block are the same two lines; its load is VMWRITEs, not run here.
 *
 * One pCPU, one thread: the loop's idle and its guest entry call the script.
 * DR0-DR6 are the kernel's: the traps of the moves are served from `dbreg`. */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <sched.h>
#include <vm.h>
#include <vm_config.h>
#include <io_req.h>
#include "host_test.h"

int tests_run, tests_failed;

#define SECRET 0x5EC4E75EC4E75EC4ULL
#define A (&vm[1])
#define B (&vm[2])

const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .nr_vcpus = 1, .vcpu_pcpu = { 1 } },     /* the Service VM, elsewhere */
    [1] = { .nr_vcpus = 1, .entry = 0x1000, .arch.vmid = 1, .load_order = VM_LOAD_POST_LAUNCHED },
    [2] = { .nr_vcpus = 1, .entry = 0x2000, .arch.vmid = 2, .load_order = VM_LOAD_POST_LAUNCHED },
};
struct percpu percpu[NR_CPUS];
struct percpu *host_this_percpu = &percpu[0];
static jmp_buf done;
static const char *how;             /* A stops itself: "OFF", "blocked" */
static int idles, a_runs, b_runs;
static u64 dbreg[8];

/* mov %dbN, %reg (0F 21) and mov %reg, %dbN (0F 23), REX.B or not */
static void on_segv(int sig, siginfo_t *si, void *ctx)
{
    static const int gr[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
    greg_t *r = ((ucontext_t *)ctx)->uc_mcontext.gregs;
    const u8 *p = (const u8 *)(uintptr_t)r[REG_RIP];
    u32 hi = 0;

    (void)si;
    if ((p[0] & 0xF0U) == 0x40U)
        hi = (*p++ & 1U) << 3;
    if (p[0] != 0x0FU || (p[1] != 0x21U && p[1] != 0x23U)) {
        signal(sig, SIG_DFL);
        return;
    }
    greg_t *g = &r[gr[hi | (p[2] & 7U)]];
    u64 *d = &dbreg[(p[2] >> 3) & 7U];

    if (p[1] == 0x21U)
        *g = (greg_t)*d;
    else
        *d = (u64)*g;
    r[REG_RIP] = (greg_t)(uintptr_t)(p + 3);
}
static u64 xmm15(void)
{
    u64 v;

    __asm__ volatile("movq %%xmm15, %0" : "=r"(v));
    return v;
}

/* the guest entry: VM1 leaves its secret and stops, VM2 stops, VM1 is
 * back from its reset */
void vcpu_arch_block(struct vcpu *v);
void __wrap_vcpu_arch_run(struct vcpu *v)
{
    if (v->owner == A && a_runs++ != 0) {
        if (xmm15() != 0U || dbreg[0] != 0U)
            printf("lifecycle_x86 (%s): VM1, reset, starts with XMM15 %llx DR0 %llx of its last life\n",
                   how, (unsigned long long)xmm15(), (unsigned long long)dbreg[0]);
        TEST_ASSERT(xmm15() == 0U);
        TEST_ASSERT(dbreg[0] == 0U);
        longjmp(done, 1);
    }
    if (v->owner == A) {
        dbreg[0] = SECRET;
        __asm__ volatile("movq %0, %%xmm15" :: "r"(SECRET));
    } else {
        b_runs++;
        TEST_ASSERT(xmm15() == 0U && dbreg[0] == 0U);
    }
    if (strcmp(how, "OFF") == 0 || v->owner == B) {
        TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_OFF) == 0);
    } else {                        /* x86_exit_hlt */
        TEST_ASSERT(vcpu_state_step(&v->state, VCPU_EV_BLOCK) == 0);
        vcpu_arch_block(v);
    }
}
/* the Service VM's part, while the pCPU idles */
void cpu_arch_idle(void)
{
    bool paused, quiesced;

    if (idles++ == 0) {
        TEST_ASSERT(a_runs == 1 && xmm15() == SECRET);
        TEST_ASSERT(sched_vm_pause(A) == 0);
        return;
    }
    vm_pause_query(A, &paused, &quiesced);
    if (idles == 2 && quiesced) {
        TEST_ASSERT(vm_reset(A) == VM_LC_OK);
        TEST_ASSERT(sched_vm_start(B) == VM_LC_OK && sched_vm_start(A) == VM_LC_OK);
        /* the hypervisor uses no XMM register: this script's C library did not either */
        TEST_ASSERT(xmm15() == SECRET);
        return;
    }
    printf("lifecycle_x86 (%s): idle %d: the script is stuck\n", how, idles);
    TEST_ASSERT(false);
    longjmp(done, 1);
}
void cpu_arch_irq_enable(void) {}
void cpu_arch_irq_disable(void) {}
void cpu_arch_kick(u32 p) { (void)p; }
void cpu_arch_halt(void) { printf("lifecycle_x86: the hypervisor halts\n"); abort(); }
int  printk(const char *f, ...) { (void)f; return 0; }

/* devices, the boot images and the clock: no part in this */
u64  cpu_arch_now(void) { return 0; }
u64  cpu_arch_timer_freq(void) { return 1000000000ULL; }
void cpu_arch_timer_program(u64 at) { (void)at; }
void *cpu_arch_map_ram(uintptr_t p, size_t n) { (void)n; return (void *)p; }
void cpu_arch_unmap_ram(void *a, size_t n) { (void)a; (void)n; }
void cpu_arch_dcache_clean(const void *a, size_t n) { (void)a; (void)n; }
void board_irq_owners_init(void) {}
void vm_arch_devices_init(void) {}
void vm_arch_dev_quiesce(struct vm *m) { (void)m; }
void vm_arch_reset(struct vm *m) { (void)m; }
void vuart_bus_init(void) {}
void vuart_reset(struct vm *m) { (void)m; }
void vwdt_init(void) {}
void vwdt_reset(struct vm *m) { (void)m; }
void ptdev_reset_vm(struct vm *m) { (void)m; }
void ptdev_release_vm(struct vm *m) { (void)m; }
void iommu_vm_release(struct vm *m) { (void)m; }
int  __wrap_vm_arch_create(struct vm *m) { (void)m; return 0; }     /* nested page tables */
int  __wrap_vm_arch_destroy(struct vm *m) { (void)m; return 0; }
void x86_pi_notify(u32 p) { (void)p; }

static void leak(const char *name)
{
    how = name;
    idles = a_runs = b_runs = 0;
    for (u32 i = 1; i < 3U; i++)
        TEST_ASSERT(vm_create(&vm[i], &vm_configs[i]) == VM_LC_OK);
    TEST_ASSERT(sched_vm_start(A) == VM_LC_OK);
    if (setjmp(done) == 0)
        sched_loop(0);
    TEST_ASSERT(a_runs == 2 && b_runs == 1);
    for (u32 i = 1; i < 3U; i++) {
        vm[i].lc = VM_LC_CREATED;                   /* nothing runs any more */
        TEST_ASSERT(vm_destroy(&vm[i]) == VM_LC_OK);
    }
}

int main(void)
{
    struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO };

    sigaction(SIGSEGV, &sa, NULL);
    percpu[0].online = 1;
    vm_init();
    leak("OFF");
    leak("blocked");
    printf("lifecycle_x86 %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
