/* SPDX-License-Identifier: TBD */
#include <io_req.h>

/* HV-025a RED stub: the API exists, but no state is tracked yet. */
void io_req_page_init(struct io_req_page *page)
{
    (void)page;
}

struct acrn_io_request *io_req_publish(struct io_req_page *page, u32 vcpu_idx,
                                       const struct acrn_mmio_request *req,
                                       u32 completion_polling)
{
    (void)page;
    (void)vcpu_idx;
    (void)req;
    (void)completion_polling;
    return NULL;
}

u32 io_req_state(const struct acrn_io_request *slot)
{
    (void)slot;
    return ACRN_IOREQ_STATE_FREE;
}

u64 io_req_value(const struct acrn_io_request *slot)
{
    (void)slot;
    return 0;
}

bool io_req_kernel_handled(const struct acrn_io_request *slot)
{
    (void)slot;
    return false;
}

void io_req_release(struct acrn_io_request *slot)
{
    (void)slot;
}
