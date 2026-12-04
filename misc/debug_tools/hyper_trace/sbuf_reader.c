/* SPDX-License-Identifier: BSD-3-Clause */
#include <string.h>
#include "sbuf_reader.h"

_Static_assert(sizeof(struct hv_hsm_sbuf) == HV_HSM_SBUF_HEAD, "ACRN SBUF_HEAD_SIZE");
_Static_assert(sizeof(struct hv_hsm_trace_entry) == HV_HSM_SBUF_TRACE_ELE, "trace entry");

int sbuf_open(struct sbuf_reader *r, struct hv_hsm_sbuf *sb, unsigned long len)
{
    struct hv_hsm_sbuf h;

    memcpy(&h, sb, sizeof(h));          /* one snapshot */
    if (h.magic != HV_HSM_SBUF_MAGIC ||
        (h.ele_size != HV_HSM_SBUF_TRACE_ELE && h.ele_size != HV_HSM_SBUF_LOG_ELE) ||
        h.ele_num < 2U || (unsigned long long)h.ele_num * h.ele_size != h.size ||
        HV_HSM_SBUF_HEAD + (unsigned long long)h.size > len ||
        (h.flags & HV_HSM_SBUF_OVERWRITE_EN) != 0U)
        return -1;
    *r = (struct sbuf_reader){ .sb = sb, .ele_size = h.ele_size, .size = h.size };
    return 0;
}

static unsigned int next(const struct sbuf_reader *r, unsigned int pos)
{
    return pos + r->ele_size == r->size ? 0U : pos + r->ele_size;
}

int sbuf_take(struct sbuf_reader *r, void *out)
{
    unsigned int head = __atomic_load_n(&r->sb->head, __ATOMIC_RELAXED);
    /* Acquire: the hypervisor writes the entry, then tail. */
    unsigned int tail = __atomic_load_n(&r->sb->tail, __ATOMIC_ACQUIRE);

    if (head >= r->size || tail >= r->size || head % r->ele_size != 0U ||
        tail % r->ele_size != 0U)
        return -1;
    if (head == tail)
        return 0;
    if (next(r, tail) == head)
        r->full++;
    memcpy(out, (const char *)r->sb + HV_HSM_SBUF_HEAD + head, r->ele_size);
    /* Release: the copy is done before the slot goes back to the writer. */
    __atomic_store_n(&r->sb->head, next(r, head), __ATOMIC_RELEASE);
    r->taken++;
    return 1;
}
