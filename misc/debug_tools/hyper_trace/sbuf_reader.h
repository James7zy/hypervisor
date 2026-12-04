/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HYPER_TRACE_SBUF_READER_H
#define HYPER_TRACE_SBUF_READER_H

/*
 * HSM-011: the reader's side of the hypervisor's shared buffer (ACRN
 * misc/debug_tools/acrn_trace/sbuf.c), against a buffer it does not trust:
 * the geometry is checked once and kept, head and tail on every take. The
 * reader owns head, the hypervisor tail.
 */
#include "hsm_uapi.h"

struct sbuf_reader {
    struct hv_hsm_sbuf *sb;
    unsigned int ele_size, size;    /* from the header, checked at sbuf_open */
    unsigned long long taken;
    unsigned long long full;        /* takes that found it full: new entries were dropped */
};

/* Check the header of a len-byte mapping and keep its geometry: magic, a
 * known entry size, size = ele_num * ele_size within len, and no overwrite
 * mode (the hypervisor would move head under the reader, and a copied entry
 * could be torn without any sign). 0, or -1: nothing this reader takes. */
int sbuf_open(struct sbuf_reader *r, struct hv_hsm_sbuf *sb, unsigned long len);

/* Copy the entry at head to out (ele_size bytes) and move head past it.
 * 1 taken, 0 empty, -1 head or tail out of range or misaligned: nothing is
 * read or written. */
int sbuf_take(struct sbuf_reader *r, void *out);

#endif /* HYPER_TRACE_SBUF_READER_H */
