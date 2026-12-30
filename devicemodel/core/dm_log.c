/* SPDX-License-Identifier: BSD-3-Clause */
/* The DM's own messages (stdout, stderr). The guest can cause them, so once
 * it runs they must not hold the loop that serves it: a line nobody takes
 * is dropped and counted. */
#define _GNU_SOURCE             /* fopencookie */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include "dm.h"
#include "launch.h"

static struct log {
    int fd;
    int nonblock;               /* a write to fd never waits */
    atomic_int stuck;           /* waited for in vain: not waited for again */
} logs[2];
static atomic_uint lost;        /* lines dropped on either, not reported yet */
static atomic_int log_ms = -1;  /* how long a line may wait; -1: until taken */

/* All of it out, or false: nobody reads, a signal, or an error (a full
 * disk). */
static int put(struct log *l, const char *s, size_t n)
{
    double start = launch_now();                /* one second for the whole line */

    while (n > 0) {
        int ms = log_ms > 0 && l->stuck ? 0 : log_ms;   /* may change: a signal, the loop's start */
        double left = start * 1000 + ms - launch_now() * 1000;
        struct pollfd p = { l->fd, POLLOUT, 0 };
        /* Only a write that would wait asks poll first: poll never has room
         * on /dev/kmsg, and none on a serial line with 256 bytes to send. */
        int r = l->nonblock || ms < 0 ? 1 : poll(&p, 1, left > 0 ? (int)left + 1 : 0);
        ssize_t w = r > 0 ? write(l->fd, s, n) : -1;

        if (w >= 0) {
            s += w;
            n -= (size_t)w;
        } else if (r <= 0 || errno != EAGAIN || (ms >= 0 && left <= 0) || usleep(1000) != 0) {
            if (ms > 0 && launch_now() * 1000 >= start * 1000 + ms)
                l->stuck = 1;
            return 0;
        }                       /* else no room yet: again */
    }
    return 1;
}

static ssize_t log_write(void *cookie, const char *s, size_t n)
{
    struct log *l = cookie;
    unsigned int gone = atomic_exchange(&lost, 0);
    char note[64];

    (void)snprintf(note, sizeof(note), "\ndm: %u lines lost here, nobody took them\n", gone);
    if (gone != 0 && !put(l, note, strlen(note)))
        atomic_fetch_add(&lost, gone);
    if (!put(l, s, n))
        atomic_fetch_add(&lost, 1);
    return (ssize_t)n;          /* dealt with: stdio must not try again */
}

void dm_log_init(void)
{
    static const cookie_io_functions_t io = { .write = log_write };
    FILE **std[2] = { &stdout, &stderr };
    int null;

    (void)signal(SIGPIPE, SIG_IGN);     /* a reader gone is a line lost, not our end */
    (void)signal(SIGTTOU, SIG_IGN);     /* nor does `stty tostop` stop us */
    /* a closed 0, 1 or 2 is not left for the next file opened (a disk) */
    while ((null = open("/dev/null", O_RDWR)) >= 0 && null <= 2)
        ;
    if (null > 2)
        (void)close(null);
    for (int i = 0; i < 2; i++) {
        char path[] = "/proc/self/fd/1";
        struct stat st;
        FILE *f = fopencookie(&logs[i], "w", io);

        logs[i].fd = i + 1;
        logs[i].nonblock = (fcntl(i + 1, F_GETFL) & O_NONBLOCK) != 0;
        /* Poll says there is room, not that a line fits: a pipe or terminal
         * is opened again, as O_NONBLOCK on the one we were given would
         * reach the shell and whoever else writes there. */
        if (fstat(i + 1, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISCHR(st.st_mode))) {
            path[sizeof(path) - 2] += (char)i;
            int fd = open(path, O_WRONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);

            if (fd >= 0) {
                logs[i].fd = fd;
                logs[i].nonblock = 1;
            }
        }
        if (f != NULL) {
            (void)setvbuf(f, NULL, _IOLBF, 0);
            *std[i] = f;
        }
    }
}

void dm_log_wait(int ms)
{
    if (atomic_exchange(&log_ms, ms) != ms)
        logs[0].stuck = logs[1].stuck = 0;
}
