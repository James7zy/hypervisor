/* SPDX-License-Identifier: BSD-3-Clause */
/* Work a device leaves for the loop's next pass (dm.h, dm_later). Apart
 * from dm.c: the host tests that stub dm.c's sources link it. */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include "dm.h"

static struct dm_later *head, **tail = &head;
static int later_fd = -1;

static void run_later(void *arg)
{
    struct dm_later *l = head;
    uint64_t v;

    (void)arg;
    (void)!read(later_fd, &v, sizeof(v));
    head = NULL;                /* one run each: one queued meanwhile runs next pass */
    tail = &head;
    while (l != NULL) {
        struct dm_later *next = l->next;

        l->queued = 0;
        l->cb(l->arg);
        l = next;
    }
}

int dm_later_init(void)
{
    int fd, rc;

    if (later_fd >= 0)
        return 0;
    fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (fd < 0)
        return -errno;
    rc = dm_add_fd(fd, run_later, NULL);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    dm_enable_fd(fd, 1);
    later_fd = fd;
    return 0;
}

int dm_later(struct dm_later *l)
{
    static const uint64_t one = 1;

    if (later_fd < 0)
        return -ENODEV;
    if (l->queued)
        return 0;
    l->queued = 1;
    l->next = NULL;
    *tail = l;
    tail = &l->next;
    if (write(later_fd, &one, sizeof(one)) != (ssize_t)sizeof(one))
        fprintf(stderr, "dm: later eventfd: %s\n", strerror(errno));
    return 0;
}
