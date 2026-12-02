/* SPDX-License-Identifier: BSD-3-Clause */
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

/*
 * HV-025b: the fixed page registry. 4 KB aligned because Stage-2 maps it at
 * page granularity; the linker raises .bss alignment for the symbol.
 */
static struct io_req_page io_req_pages[IO_REQ_MAX_PAGES]
    __attribute__((aligned(4096)));
static u32 io_req_page_count;

void io_req_pages_init(u32 count)
{
    if (count > IO_REQ_MAX_PAGES)
        count = IO_REQ_MAX_PAGES;
    io_req_page_count = count;
    for (u32 i = 0; i < count; i++)
        io_req_page_init(&io_req_pages[i]);
}

struct io_req_page *io_req_page_get(u32 idx)
{
    if (idx >= io_req_page_count)
        return NULL;
    return &io_req_pages[idx];
}

/* slot[vcpu_idx] if it is FREE, else NULL. */
static struct acrn_io_request *free_slot(struct io_req_page *page, u32 vcpu_idx)
{
    struct acrn_io_request *slot;

    if (page == NULL || vcpu_idx >= ACRN_IO_REQUEST_MAX)
        return NULL;
    slot = &page->slot[vcpu_idx];
    if (__atomic_load_n(&slot->processed, __ATOMIC_ACQUIRE) !=
        ACRN_IOREQ_STATE_FREE)
        return NULL;
    return slot;
}

static void publish(struct acrn_io_request *slot, u32 type, u32 completion_polling)
{
    slot->type = type;
    slot->completion_polling = completion_polling;
    slot->kernel_handled = 0;
    __atomic_store_n(&slot->processed, ACRN_IOREQ_STATE_PENDING,
                     __ATOMIC_RELEASE);
}

struct acrn_io_request *io_req_publish(struct io_req_page *page, u32 vcpu_idx,
                                       const struct acrn_mmio_request *req,
                                       u32 completion_polling)
{
    struct acrn_io_request *slot = free_slot(page, vcpu_idx);

    if (slot == NULL || req == NULL)
        return NULL;
    slot->reqs.mmio = *req;
    publish(slot, ACRN_IOREQ_TYPE_MMIO, completion_polling);
    return slot;
}

struct acrn_io_request *io_req_publish_pio(struct io_req_page *page, u32 vcpu_idx,
                                           const struct acrn_pio_request *req)
{
    struct acrn_io_request *slot = free_slot(page, vcpu_idx);

    if (slot == NULL || req == NULL)
        return NULL;
    slot->reqs.pio = *req;
    slot->reqs.pio.reserved1 = 0;       /* whatever the caller left there */
    publish(slot, ACRN_IOREQ_TYPE_PORTIO, 0);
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
