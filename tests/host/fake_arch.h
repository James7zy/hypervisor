/* SPDX-License-Identifier: BSD-3-Clause */
/* the shared fake for the hooks the generic scheduling path calls
 * (vcpu_arch_load/resume/put/run/io_complete, cpu_arch_timer_program/now/
 * kick/idle/irq_*). Every call is logged in order, and the per-call contract
 * is asserted on every call (fake_arch.c); a test adds its own behaviour
 * through fake_ops. It also carries inert, fail-closed versions of the
 * hypercall side's arch hooks (mem_region, gpa2hpa, virq, ptdev) for the
 * scheduling tests that link hypercall.c. */
#ifndef HV_FAKE_ARCH_H
#define HV_FAKE_ARCH_H

#include <vm.h>

enum fake_hook {
    F_LOAD, F_RESUME, F_PUT, F_RUN, F_IO_COMPLETE, F_TIMER_PROGRAM,
    F_KICK, F_IDLE,
};

struct fake_call {
    enum fake_hook hook;
    const struct vcpu *v;   /* the vCPU argument, NULL for cpu_arch_* */
};

#define FAKE_LOG_MAX 512
extern struct fake_call fake_log[FAKE_LOG_MAX];
extern unsigned fake_n;             /* calls logged (the log keeps the first FAKE_LOG_MAX) */
extern u64 fake_now;                /* cpu_arch_now(); timer_freq is 1000 */
extern u64 fake_map_ticks;          /* each cpu_arch_map_ram advances fake_now */
extern struct vcpu *fake_resident;  /* whose state the "hardware" holds */

/* Per-test behaviour, run after the call is logged and checked. NULL: none.
 * resume falls back to load when only load is set. */
struct fake_arch_ops {
    void (*load)(struct vcpu *v);
    void (*resume)(struct vcpu *v);
    void (*put)(struct vcpu *v);
    void (*run)(struct vcpu *v);
    void (*io_complete)(struct vcpu *v, u64 value);
    void (*kick)(u32 pcpu);
    void (*idle)(void);
    void (*irq_enable)(void);
    void (*irq_disable)(void);
};
extern struct fake_arch_ops fake_ops;

/* Start a case: clear the log, the resident and the clock (the ops stay). */
void fake_reset(void);
/* Clear only the log, to count what one step calls. */
void fake_clear_log(void);
/* Calls of `hook` on `v` (NULL: on any vCPU). */
unsigned fake_count(enum fake_hook hook, const struct vcpu *v);

#endif /* HV_FAKE_ARCH_H */
