/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_IO_REQ_H
#define HV_IO_REQ_H

#include <types.h>

/*
 * HV-025a: the guest-visible io_req shared-page layout, mirroring ACRN's
 * acrn_io_request contract (ADR-0024) minus PIO/PCI. The offsets are ABI:
 * once a Service VM consumer exists they cannot move, so they are pinned by
 * static assertions here and in the host test.
 *
 * State ownership: the owning vCPU publishes FREE -> PENDING; the Service VM
 * handler moves PENDING -> PROCESSING -> COMPLETE; the vCPU consumes
 * COMPLETE -> FREE. Fields are written before the release-store that
 * publishes the state, and read only after an acquire-load observes it.
 */
#define ACRN_IO_REQUEST_MAX 16U

/* HV-025b: the fixed registry of guest-visible pages. NR_VMS <= this bound;
 * the pages live in hypervisor BSS and the Service VM's second-stage
 * mapping maps them. */
#define IO_REQ_MAX_PAGES 8U
#define IO_REQ_PAGE_SIZE 0x1000ULL

#define ACRN_IOREQ_STATE_PENDING    0U
#define ACRN_IOREQ_STATE_COMPLETE   1U
#define ACRN_IOREQ_STATE_PROCESSING 2U
#define ACRN_IOREQ_STATE_FREE       3U

/* XL-012: ACRN's numbering. MMIO is produced; port I/O since DM-012/AMD
 * (ABI 1.3: a DM-launched x86 VM's unclaimed ports). PCI configuration
 * requests are reserved, not implemented. */
#define ACRN_IOREQ_TYPE_PORTIO      0U
#define ACRN_IOREQ_TYPE_MMIO        1U
#define ACRN_IOREQ_TYPE_PCICFG      2U
#define ACRN_IOREQ_DIR_READ         0U
#define ACRN_IOREQ_DIR_WRITE        1U

struct acrn_mmio_request {
    u32 direction;      /* ACRN_IOREQ_DIR_READ / WRITE */
    u32 reserved;
    u64 address;        /* faulting guest-physical address */
    u64 size;           /* access width in bytes */
    u64 value;          /* read result, or write source */
};

/* DM-012/AMD: ACRN's acrn_pio_request -- the MMIO layout with a port and
 * a 32-bit value at the same offsets. */
struct acrn_pio_request {
    u32 direction;      /* ACRN_IOREQ_DIR_READ / WRITE */
    u32 reserved;
    u64 address;        /* port */
    u64 size;           /* 1, 2 or 4 */
    u32 value;          /* IN result, or OUT source */
    u32 reserved1;      /* 0: the upper half of the MMIO value word */
};
_Static_assert(sizeof(struct acrn_pio_request) == 32, "pio request: 32 bytes");

struct acrn_io_request {
    u32 type;               /* ACRN_IOREQ_TYPE_MMIO / _PORTIO */
    u32 completion_polling; /* hypervisor should poll for COMPLETE */
    u32 reserved0[14];
    union {
        struct acrn_mmio_request mmio;
        struct acrn_pio_request pio;
        u64 data[8];
    } reqs;                 /* offset 64 */
    u32 reserved1;          /* offset 128 */
    s32 kernel_handled;     /* offset 132: Service VM fast-path hint */
    u32 processed;          /* offset 136: ACRN_IOREQ_STATE_* */
} __attribute__((aligned(256)));

struct io_req_page {
    struct acrn_io_request slot[ACRN_IO_REQUEST_MAX];
} __attribute__((aligned(4096)));

_Static_assert(__builtin_offsetof(struct acrn_io_request, completion_polling) == 4,
               "io_req ABI: completion_polling at 4");
_Static_assert(__builtin_offsetof(struct acrn_io_request, reqs) == 64,
               "io_req ABI: reqs at 64");
_Static_assert(__builtin_offsetof(struct acrn_io_request, kernel_handled) == 132,
               "io_req ABI: kernel_handled at 132");
_Static_assert(__builtin_offsetof(struct acrn_io_request, processed) == 136,
               "io_req ABI: processed at 136");
/* ABI v1 (ADR-0035): the mmio request fields as the DM reads them. */
_Static_assert(__builtin_offsetof(struct acrn_io_request, reqs.mmio.direction) == 64,
               "mmio.direction offset");
_Static_assert(__builtin_offsetof(struct acrn_io_request, reqs.mmio.address) == 72,
               "mmio.address offset");
_Static_assert(__builtin_offsetof(struct acrn_io_request, reqs.mmio.size) == 80,
               "mmio.size offset");
_Static_assert(__builtin_offsetof(struct acrn_io_request, reqs.mmio.value) == 88,
               "mmio.value offset");
_Static_assert(__builtin_offsetof(struct acrn_io_request, reqs.pio.address) == 72 &&
               __builtin_offsetof(struct acrn_io_request, reqs.pio.size) == 80 &&
               __builtin_offsetof(struct acrn_io_request, reqs.pio.value) == 88,
               "pio request: the mmio offsets");
_Static_assert(sizeof(struct acrn_io_request) == 256,
               "io_req ABI: one slot is 256 bytes");
_Static_assert(sizeof(struct io_req_page) == 4096,
               "io_req ABI: one page holds 16 slots");

void io_req_page_init(struct io_req_page *page);

/* Initialize the first `count` registry pages to all-FREE. */
void io_req_pages_init(u32 count);

/* The page registered for VM index `idx`, or NULL when it was never
 * initialized (idx >= the initialized count). */
struct io_req_page *io_req_page_get(u32 idx);

/*
 * Claim slot[vCPU] (must be FREE), fill it with an MMIO request and publish
 * PENDING. Returns NULL for an out-of-range index or a slot that is not FREE;
 * an outstanding request is never overwritten.
 */
struct acrn_io_request *io_req_publish(struct io_req_page *page, u32 vcpu_idx,
                                       const struct acrn_mmio_request *req,
                                       u32 completion_polling);

/* DM-012/AMD: the same for a port I/O request (type PORTIO). */
struct acrn_io_request *io_req_publish_pio(struct io_req_page *page, u32 vcpu_idx,
                                           const struct acrn_pio_request *req);

u32 io_req_state(const struct acrn_io_request *slot);
u64 io_req_value(const struct acrn_io_request *slot);
bool io_req_kernel_handled(const struct acrn_io_request *slot);

/* Consume a COMPLETE request and return the slot to FREE. */
void io_req_release(struct acrn_io_request *slot);

#endif /* HV_IO_REQ_H */
