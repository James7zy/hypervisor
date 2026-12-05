/* SPDX-License-Identifier: BSD-3-Clause */
#include <mmio.h>
#include <vm.h>
#include "host_test.h"

/* XL-012: each VM has its own bus; two buses here, independent of vm[]. */
static struct vm va, vb;

struct capture {
    struct mmio_access acc;
    int calls;
    int ret;
};

static int capture_handler(struct mmio_access *acc, void *ctx)
{
    struct capture *c = ctx;
    c->acc = *acc;
    c->calls++;
    return c->ret;
}

void test_mmio(void)
{
    struct capture cap = { .ret = 0 };
    struct mmio_access a;

    /* 空总线：任何地址都无人接 */
    a.addr = 0x1000; a.size = 4; a.is_write = false; a.data = 0;
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == -1);

    /* 注册 [0x1000, 0x1100) */
    TEST_ASSERT(mmio_bus_register(&va, 0x1000, 0x100, capture_handler, &cap) == 0);

    /* 命中：offset/data 原样到达 handler */
    a.addr = 0x1080; a.size = 4; a.is_write = true; a.data = 0xDEADBEEF;
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == 0);
    TEST_ASSERT(cap.calls == 1);
    TEST_ASSERT(cap.acc.offset == 0x80);
    TEST_ASSERT(cap.acc.size == 4 && cap.acc.is_write && cap.acc.data == 0xDEADBEEF);

    /* 边界：[base, base+len) 半开区间 */
    a.addr = 0x1000;
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == 0 && cap.acc.offset == 0);
    a.addr = 0x10FF; a.size = 1;        /* the last byte (4 would run past it) */
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == 0 && cap.acc.offset == 0xFF);
    a.size = 4;
    a.addr = 0x1100;                    /* base+len：不属区间 */
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == -1);
    a.addr = 0x0FFF;                    /* base-1 */
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == -1);

    /* handler 失败必须传播为 -1 */
    cap.ret = 1;
    a.addr = 0x1000;
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == -1);

    /* 上限：8 槽已用 1，再注册 7 个成功、第 9 个 -1（不静默覆盖） */
    for (int i = 0; i < 7; i++)
        TEST_ASSERT(mmio_bus_register(&va, 0x2000 + 0x100 * i, 0x100, capture_handler, &cap) == 0);
    TEST_ASSERT(mmio_bus_register(&va, 0x8000, 0x100, capture_handler, &cap) == -1);

    /* XL-012: the other VM's bus is untouched by all of the above -- empty,
     * with its own eight slots -- and the same address registered on both
     * reaches each VM's own device. */
    struct capture cb = { .ret = 0 };
    a.addr = 0x1080; a.size = 4; a.is_write = false; a.data = 0;
    TEST_ASSERT(mmio_bus_dispatch(&vb, &a) == -1 && !mmio_bus_has(&vb, 0x1080));
    TEST_ASSERT(mmio_bus_register(&vb, 0x1000, 0x100, capture_handler, &cb) == 0);
    cap.ret = 0;
    cap.calls = cb.calls = 0;
    a.is_write = true; a.data = 0xB;
    TEST_ASSERT(mmio_bus_dispatch(&vb, &a) == 0);
    TEST_ASSERT(cb.calls == 1 && cap.calls == 0 && cb.acc.data == 0xB);
    a.data = 0xA;
    TEST_ASSERT(mmio_bus_dispatch(&va, &a) == 0);
    TEST_ASSERT(cap.calls == 1 && cb.calls == 1 && cap.acc.data == 0xA);
    for (int i = 1; i < 8; i++)
        TEST_ASSERT(mmio_bus_register(&vb, 0x2000 + 0x100 * i, 0x100, capture_handler, &cb) == 0);
    TEST_ASSERT(mmio_bus_register(&vb, 0x9000, 0x100, capture_handler, &cb) == -1);
    /* HV-037/ARM: a region goes by its base; the rest still answer and
     * its slot takes a new one. */
    TEST_ASSERT(mmio_bus_unregister(&vb, 0x1080) == -1 && mmio_bus_unregister(&vb, 0x1000) == 0);
    TEST_ASSERT(!mmio_bus_has(&vb, 0x1080) && mmio_bus_unregister(&vb, 0x1000) == -1);
    TEST_ASSERT(mmio_bus_has(&vb, 0x2100) && mmio_bus_has(&vb, 0x2700));
    TEST_ASSERT(mmio_bus_register(&vb, 0x9000, 0x100, capture_handler, &cb) == 0 &&
                mmio_bus_has(&vb, 0x9000));

    /* HV-053: the port I/O bus is the same table, apart from the MMIO
     * one: a port reaches only its PIO region, an address only MMIO. */
    struct vm vc = { 0 };
    struct capture cp = { .ret = 0 }, cm = { .ret = 0 };

    TEST_ASSERT(pio_bus_register(&vc, 0x3F8, 8, capture_handler, &cp) == 0);
    TEST_ASSERT(mmio_bus_register(&vc, 0x3F8, 8, capture_handler, &cm) == 0);
    a.addr = 0x3FD; a.size = 1; a.is_write = false; a.data = 0;
    TEST_ASSERT(pio_bus_dispatch(&vc, &a) == 0);
    TEST_ASSERT(cp.calls == 1 && cm.calls == 0 && cp.acc.offset == 5 && cp.acc.size == 1);
    TEST_ASSERT(mmio_bus_dispatch(&vc, &a) == 0 && cm.calls == 1 && cp.calls == 1);
    a.addr = 0x400;
    TEST_ASSERT(pio_bus_dispatch(&vc, &a) == -1);
    a.addr = 0x2F8;
    TEST_ASSERT(pio_bus_dispatch(&vb, &a) == -1);    /* vb's PIO bus is empty */
    cp.ret = 1;
    a.addr = 0x3F8;
    TEST_ASSERT(pio_bus_dispatch(&vc, &a) == -1);    /* handler failure */

    /* HV-053: an access running past the end of its region (x86 allows
     * unaligned ones) reaches no handler; one ending at the end does. */
    cp.ret = 0;
    cp.calls = 0;
    a.addr = 0x3FC; a.size = 4;
    TEST_ASSERT(pio_bus_dispatch(&vc, &a) == 0 && cp.calls == 1);
    a.addr = 0x3FD;
    TEST_ASSERT(pio_bus_dispatch(&vc, &a) == -1 && cp.calls == 1);
    a.addr = 0x3FF; a.size = 2;
    TEST_ASSERT(pio_bus_dispatch(&vc, &a) == -1 && cp.calls == 1);
    a.addr = 0x3FF; a.size = 1;
    TEST_ASSERT(pio_bus_dispatch(&vc, &a) == 0 && cp.calls == 2);
    a.addr = 0x3FF; a.size = 8;
    TEST_ASSERT(mmio_bus_dispatch(&vc, &a) == -1);
}
