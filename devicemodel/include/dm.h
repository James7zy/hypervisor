/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_DM_H
#define DM_DM_H

#include <signal.h>
#include "vmmapi.h"

struct dm_stats {
    unsigned long long handled;     /* requests returned to the HSM */
    unsigned long long unhandled;   /* of those, no device at the address */
    unsigned long long hsm_handled; /* the HSM's own count, at stop */
};

/* dm_run: the consumer was stopped by someone else (nothing left to stop). */
#define DM_STOPPED_ELSEWHERE 1
/* dm_run: the VM posted a lifeline event (the consumer is stopped). */
#define DM_VM_EVENT 2

/* Emulate one request in place through the range table: an MMIO one
 * through mem.h's, a port one (ABI 1.3) through inout.h's; -1 when no
 * device claims it or the device fails: a read then sees an empty bus (all
 * ones). Only the first DM_MISS_LOG_MAX misses are logged. */
#define DM_MISS_LOG_MAX 16U
int dm_emulate_mmio(struct vmctx *ctx, struct hv_hsm_io_req *req);

/* the test devices (--test-dev): the HSM test address and a
 * virtio-mmio device for VM1. */
int testdev_init(struct vmctx *ctx);

/* Serve requests until *stop is set or eventfd evfd (-1: none) is
 * signalled, then stop the consumer: 0 (or DM_VM_EVENT) once it is
 * stopped with nothing owed. A request that arrives while stopping is
 * still served, so no vCPU is left blocked on this DM. Returns
 * DM_STOPPED_ELSEWHERE if the consumer was stopped from outside, or a
 * negative errno on any other failure. SIGTERM and SIGINT are only let in
 * while it waits (ppoll), so a signal that sets *stop is never missed. */
int dm_run(struct vmctx *ctx, struct dm_stats *st, volatile sig_atomic_t *stop, int evfd);

/* another fd dm_run waits on (DM_FD_SOURCES at most, dm.c): when it is
 * readable, cb(arg) runs on the loop's thread. It starts disabled. -ENOSPC when full.
 * dm_add_fd_ev: the same for poll `events` (POLLOUT: usbfs's completions). */
int dm_add_fd(int fd, void (*cb)(void *arg), void *arg);
int dm_add_fd_ev(int fd, short events, void (*cb)(void *arg), void *arg);
void dm_enable_fd(int fd, int on);

/* Work left for the loop's next pass, so a device that must not do it
 * all in one (a ring's worth, one blocking call) lets the other sources,
 * the next io_req and SIGTERM in between: cb(arg) runs once on that
 * pass, on the loop's thread, from one DM source. dm_later_init adds the
 * source (once; 0 or a negative errno) -- before any device's, so its
 * callback comes first in a pass. dm_later queues l if it is not queued
 * already: 0, or -ENODEV without the source. A queued l is never taken
 * back: it must live as long as the DM. Loop thread only. */
struct dm_later {
    void (*cb)(void *arg);
    void *arg;
    int queued;
    struct dm_later *next;
};
int dm_later_init(void);
int dm_later(struct dm_later *l);

/* The DM's messages, dm_log.c. dm_log_init: before the first one and any
 * thread. dm_log_wait: how long a line may wait for its reader from now on,
 * in ms -- for ever at first; 0 on the loop that serves a guest;
 * DM_LOG_END_MS around it, once if in vain: a 115200 baud line takes 0.36 s
 * to make a pipe's 4 KB room. A signal handler may call it. */
#define DM_LOG_END_MS 1000
void dm_log_init(void);
void dm_log_wait(int ms);

/* Read a non-blocking eventfd empty. */
void dm_drain_event(int evfd);

/* The same wait with nothing to serve: until *stop (0) or evfd fires
 * (DM_VM_EVENT, the eventfd read empty). */
int dm_wait_event(volatile sig_atomic_t *stop, int evfd);

#endif /* DM_DM_H */
