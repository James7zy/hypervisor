/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_TRACE_H
#define HV_TRACE_H

/*
 * HV-032: trace events into this pCPU's SBUF_TRACE buffer, in ACRN's
 * format (debug/trace.c): ids from ACRN's trace.h, one 32-byte entry per
 * event, timestamped with cpu_arch_now(). Nothing is written while the
 * Service VM has registered no buffer; release builds compile it out.
 */
#include <types.h>

#define TRACE_VM_EXIT                    0x10U     /* e = exit reason, f = guest pc */
#define TRACE_VMEXIT_EXTERNAL_INTERRUPT  0x10001U  /* e = physical interrupt */
#define TRACE_VMEXIT_VMCALL              0x10012U  /* e = vmid, f = call number */
/* HSM-003: sched_loop enters a vCPU it picked (switch-in or self re-pick):
 * e = vmid, f = vCPU index | TRACE_SCHED_PREEMPTED when the vCPU before it
 * was preempted while running (its quantum, or a pause to confirm). ACRN's
 * id; ACRN's payload is the two vCPUs' names (TRACE_16STR), not this. */
#define TRACE_SCHED_NEXT                 0x20U
#define TRACE_SCHED_PREEMPTED            0x100U

struct trace_entry {
    u64 tsc;
    u64 id : 48;
    u64 n_data : 8;     /* payload words in use */
    u64 cpu : 8;
    u64 e, f;
};
_Static_assert(sizeof(struct trace_entry) == 32, "ACRN trace_entry");

#ifdef CONFIG_DEBUG_UART
void trace_2l(u32 evid, u64 e, u64 f);   /* ACRN TRACE_2L */
#else
static inline void trace_2l(u32 evid, u64 e, u64 f)
{
    (void)evid;
    (void)e;
    (void)f;
}
#endif

#endif /* HV_TRACE_H */
