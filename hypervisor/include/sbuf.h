/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_SBUF_H
#define HV_SBUF_H

/*
 * HV-032: the shared buffer (ACRN's acrn_common.h shared_buf, ABI 1.5,
 * ADR-0035). The Service VM allocates and initialises it in its own RAM
 * and registers it per pCPU and per id with HC_SETUP_SBUF; the hypervisor
 * is the only producer (that pCPU, at tail), the Service VM the only
 * consumer (at head). Empty: head == tail; full: tail + ele_size == head
 * (mod size), so a buffer holds ele_num - 1 entries. The header lives in
 * guest memory: the hypervisor trusts none of it after registration.
 */
#include <types.h>

#define SBUF_MAGIC          0x5aa57aa71aa13aa3ULL
#define SBUF_HEAD_SIZE      64U
#define SBUF_OVERRUN_CNT_EN (1U << 0)   /* count overwritten entries */
#define SBUF_OVERWRITE_EN   (1U << 1)   /* full: drop the oldest, not the new */

/* Buffer ids (ACRN_TRACE, ACRN_HVLOG) and the entry size each one takes. */
#define SBUF_TRACE      0U
#define SBUF_LOG        1U
#define SBUF_IDS        2U
#define SBUF_TRACE_ELE  32U     /* struct trace_entry (<trace.h>) */
#define SBUF_LOG_ELE    80U     /* ACRN LOG_ENTRY_SIZE: text, NUL-padded */

struct shared_buf {
    u64 magic;
    u32 ele_num;        /* entries, one of them always free */
    u32 ele_size;
    u32 head;           /* byte offset past the header: next to read */
    u32 tail;           /* byte offset past the header: next to write */
    u32 flags;          /* SBUF_OVERRUN_CNT_EN | SBUF_OVERWRITE_EN */
    u32 reserved;
    u32 overrun_cnt;
    u32 size;           /* ele_num * ele_size */
    u32 padding[6];
};
_Static_assert(sizeof(struct shared_buf) == SBUF_HEAD_SIZE, "ACRN SBUF_HEAD_SIZE");

#ifdef CONFIG_DEBUG_UART
struct vm;

/*
 * HC_SETUP_SBUF's body (debug builds only): point pCPU `pcpu`'s buffer `id`
 * at the shared_buf at guest-physical `gpa` in the Service VM `svm`'s RAM,
 * or drop it (gpa 0). On success *prev is the replaced registration's word
 * (HC_SBUF_*); on failure -1 and nothing changed.
 */
int sbuf_setup(struct vm *svm, u64 pcpu, u64 id, u64 gpa, u64 *prev);

/* ACRN sbuf_put against an untrusted header: put one ele_size entry from
 * data. ele_size and size are the hypervisor's validated copies; head and
 * tail are read once and checked before use. 1 written, 0 full (dropped),
 * -1 head or tail corrupt (nothing written). */
int sbuf_put(struct shared_buf *sb, u32 ele_size, u32 size, const void *data);

/* This pCPU's log buffer is registered: a message should be formatted. */
bool sbuf_log_on(void);
/* Put a len-byte message into this pCPU's log buffer, SBUF_LOG_ELE bytes
 * per entry, the last one NUL-terminated (ACRN do_logmsg). */
void sbuf_log_put(const char *msg, u32 len);
#endif

#endif /* HV_SBUF_H */
