/* SPDX-License-Identifier: TBD */
#include <io_req.h>

/*
 * The published fields are written before the release-store of PENDING and
 * read only after an acquire-load observes it, so the Service VM handler sees
 * a complete request. The reverse holds for COMPLETE/value.
 */
void io_req_page_init(struct io_req_page *page)
{
    for (u32 i = 0; i < ACRN_IO_REQUEST_MAX; i++)
        __atomic_store_n(&page->slot[i].processed, ACRN_IOREQ_STATE_FREE,
                         __ATOMIC_RELEASE);
}

struct acrn_io_request *io_req_publish(struct io_req_page *page, u32 vcpu_idx,
                                       const struct acrn_mmio_request *req,
                                       u32 completion_polling)
{
    struct acrn_io_request *slot;

    if (page == NULL || req == NULL || vcpu_idx >= ACRN_IO_REQUEST_MAX)
        return NULL;

    slot = &page->slot[vcpu_idx];
    if (__atomic_load_n(&slot->processed, __ATOMIC_ACQUIRE) !=
        ACRN_IOREQ_STATE_FREE)
        return NULL;

    slot->type = ACRN_IOREQ_TYPE_MMIO;
    slot->completion_polling = completion_polling;
    slot->reqs.mmio = *req;
    slot->kernel_handled = 0;
    __atomic_store_n(&slot->processed, ACRN_IOREQ_STATE_PENDING,
                     __ATOMIC_RELEASE);
    return slot;
}

u32 io_req_state(const struct acrn_io_request *slot)
{
    return __atomic_load_n(&slot->processed, __ATOMIC_ACQUIRE);
}

u64 io_req_value(const struct acrn_io_request *slot)
{
    return slot->reqs.mmio.value;
}

bool io_req_kernel_handled(const struct acrn_io_request *slot)
{
    return slot->kernel_handled != 0;
}

void io_req_release(struct acrn_io_request *slot)
{
    __atomic_store_n(&slot->processed, ACRN_IOREQ_STATE_FREE,
                     __ATOMIC_RELEASE);
}
