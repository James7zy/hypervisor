/* SPDX-License-Identifier: BSD-3-Clause */
/* the device model's main loop (ACRN vm_loop, one thread); device I/O
 * threads (virtio-blk's worker) hand results back through fd sources. */
#define _GNU_SOURCE             /* ppoll */
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include "dm.h"
#include "mem.h"
#include "inout.h"

int dm_emulate_mmio(struct vmctx *ctx, struct hv_hsm_io_req *req)
{
    static unsigned int logged;     /* a guest can miss as often as it likes */
    int rd = req->dir == HV_HSM_IO_DIR_READ;
    int pio = req->type == HV_HSM_IO_TYPE_PORTIO;
    int rc = pio ? emulate_inout(ctx, req)
                 : req->type == HV_HSM_IO_TYPE_MMIO ? emulate_mem(ctx, req) : -1;

    if (rc == 0)
        return 0;
    if (rd)
        req->value = req->size >= 8 ? ~0ULL : (1ULL << (8 * req->size)) - 1;
    if (logged < DM_MISS_LOG_MAX)
        printf("dm: vm%u unhandled %s %s0x%llx size %llu%s\n", ctx->vmid,
               rd ? "read" : "write", pio ? "port " : "", req->addr, req->size,
               ++logged == DM_MISS_LOG_MAX ? " (further misses not logged)" : "");
    return -1;
}

/* other things the loop waits on -- a device's host-side fd (a
 * tap), with the callback that drains it (ACRN mevent, minus its thread).
 * A source starts disabled; its device turns it on and off. A VM with
 * every device takes twenty-three: the tap (1), the blk, net and rng
 * queues' ioeventfds (4), the blk and i2c workers' completion eventfds
 * (2), the evdev (1), the GPIO chip's events (1), the socket device's
 * three queue ioeventfds and its two vhost rings' completion eventfds
 * (5), the USB tablet's evdev (1), the lent USB devices' usbfs files (up
 * to 3) and the kernel's uevent socket (1, once a lent device is gone,
 * or one is lent by its port path): 19. A NIC on vhost-net trades its
 * tap for its two rings' completion eventfds: one more, 20. Work left
 * for the next pass (dm_later.c: virtio's queues served again, usb_pt's
 * usbfs calls): 21. A second disk's ioeventfd and completion eventfd: 23.
 * A device past them fails its init: the DM says so
 * and ends before the VM starts. The uevent socket and a lend absent at
 * start take their source later in the run, counted in above. */
#define DM_FD_SOURCES 23
static struct {
    int fd;
    short events;
    void (*cb)(void *arg);
    void *arg;
    int enabled;
} srcs[DM_FD_SOURCES];
static int nsrcs;

int dm_add_fd_ev(int fd, short events, void (*cb)(void *arg), void *arg)
{
    if (nsrcs == DM_FD_SOURCES)
        return -ENOSPC;
    srcs[nsrcs].fd = fd;
    srcs[nsrcs].events = events;
    srcs[nsrcs].cb = cb;
    srcs[nsrcs].arg = arg;
    srcs[nsrcs].enabled = 0;
    nsrcs++;
    return 0;
}

int dm_add_fd(int fd, void (*cb)(void *arg), void *arg)
{
    return dm_add_fd_ev(fd, POLLIN, cb, arg);
}

void dm_enable_fd(int fd, int on)
{
    for (int i = 0; i < nsrcs; i++)
        if (srcs[i].fd == fd)
            srcs[i].enabled = on;
}

/* SIGTERM / SIGINT blocked except inside ppoll (ADR-0040): a signal that
 * lands between the stop check and the wait stays pending until ppoll. */
static void block_stop_signals(sigset_t *old)
{
    sigset_t s;

    sigemptyset(&s);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGINT);
    sigprocmask(SIG_BLOCK, &s, old);
}

void dm_drain_event(int evfd)
{
    uint64_t v;

    while (read(evfd, &v, sizeof(v)) == (ssize_t)sizeof(v))
        ;           /* non-blocking: a counter, read until EAGAIN */
}

static int serve(struct vmctx *ctx, struct dm_stats *st, volatile sig_atomic_t *stop,
                 int evfd, const sigset_t *open)
{
    struct hv_hsm_io_req req;
    int event = 0, rc;

    for (;;) {
        if (*stop || event) {
            unsigned long long h = 0;

            rc = vm_destroy_ioreq_client(ctx, &h);
            if (rc == 0)
                st->hsm_handled += h;   /* per attach: add up (ADR-0040) */
            if (rc != -EBUSY)
                return rc == 0 && event ? DM_VM_EVENT : rc;
            /* Still owed a request (one arrived meanwhile): serve it. */
        }
        /* Rebuilt each pass: callbacks and requests switch sources. */
        struct pollfd p[2 + DM_FD_SOURCES] = { { ctx->fd, POLLIN, 0 }, { evfd, POLLIN, 0 } };
        int which[DM_FD_SOURCES], n = 2;

        for (int i = 0; i < nsrcs; i++) {
            if (!srcs[i].enabled)
                continue;
            which[n - 2] = i;
            p[n++] = (struct pollfd){ srcs[i].fd, srcs[i].events, 0 };
        }
        if (ppoll(p, (nfds_t)n, NULL, open) < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (evfd >= 0 && (p[1].revents & POLLIN)) {
            dm_drain_event(evfd);
            event = 1;
        }
        for (int k = 2; k < n; k++)
            if (p[k].revents & (p[k].events | POLLERR | POLLHUP))
                srcs[which[k - 2]].cb(srcs[which[k - 2]].arg);
        if (!(p[0].revents & POLLIN))
            continue;
        rc = vm_wait_ioreq(ctx, &req);  /* readable: does not block */
        if (rc == -EINTR)
            continue;
        if (rc == -ENODEV)
            return DM_STOPPED_ELSEWHERE;
        if (rc != 0)
            return rc;
        int miss = dm_emulate_mmio(ctx, &req) != 0;
        /* EINTR comes before the HSM takes the request: nothing was done. */
        while ((rc = vm_notify_request_done(ctx, &req)) == -EINTR)
            ;
        if (rc != 0)
            return rc;
        st->handled++;
        st->unhandled += (unsigned long long)miss;
    }
}

int dm_run(struct vmctx *ctx, struct dm_stats *st, volatile sig_atomic_t *stop, int evfd)
{
    sigset_t open;

    block_stop_signals(&open);
    int rc = serve(ctx, st, stop, evfd, &open);
    sigprocmask(SIG_SETMASK, &open, NULL);
    return rc;
}

int dm_wait_event(volatile sig_atomic_t *stop, int evfd)
{
    sigset_t open;
    int rc = 0;

    block_stop_signals(&open);
    while (!*stop) {
        struct pollfd p = { evfd, POLLIN, 0 };

        /* evfd -1: ppoll on nothing, just waits for a signal */
        if (ppoll(&p, evfd >= 0 ? 1 : 0, NULL, &open) < 0) {
            if (errno == EINTR)
                continue;
            rc = -errno;
            break;
        }
        if (p.revents & POLLIN) {
            dm_drain_event(evfd);
            rc = DM_VM_EVENT;
            break;
        }
    }
    sigprocmask(SIG_SETMASK, &open, NULL);
    return rc;
}
