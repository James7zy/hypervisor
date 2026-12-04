/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hyper-trace -- HSM-011: collect the hypervisor's trace and log buffers
 * (ACRN acrntrace + acrnlog). Usage: hyper-trace SECONDS DIR DEVICE...
 *
 * One reader process per device (/dev/acrn_trace_<pCPU>,
 * /dev/acrn_hvlog_<pCPU>). Each maps its buffer, takes entries as they come
 * and writes them to DIR/<device name>: trace entries as ACRN's 32-byte
 * binary records (trace_format.py prints and checks them), log entries as
 * text, one line per message. After SECONDS (0: at SIGTERM or SIGINT) it
 * drains the buffer once more and reports on stderr. A reader that finds
 * the ring corrupt stops at once with status 2; the exit status is the
 * worst reader's.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "sbuf_reader.h"

static volatile sig_atomic_t stop;

static void on_signal(int sig)
{
    (void)sig;
    stop = 1;
}

static int reader(const char *dev, const char *dir, long seconds)
{
    const char *name = strrchr(dev, '/') != NULL ? strrchr(dev, '/') + 1 : dev;
    time_t end = time(NULL) + seconds;
    char path[4096], e[HV_HSM_SBUF_LOG_ELE];
    struct sbuf_reader r;
    int fd, rc;
    FILE *out;
    void *m;

    fd = open(dev, O_RDWR);
    if (fd < 0) {
        fprintf(stderr, "hyper-trace: %s: %s\n", dev, strerror(errno));
        return 1;
    }
    m = mmap(NULL, HV_HSM_SBUF_MAX, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED || sbuf_open(&r, m, HV_HSM_SBUF_MAX) != 0) {
        fprintf(stderr, "hyper-trace: %s: not a trace or log buffer\n", dev);
        return 1;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    out = fopen(path, "w");
    if (out == NULL) {
        fprintf(stderr, "hyper-trace: %s: %s\n", path, strerror(errno));
        return 1;
    }
    for (;;) {
        bool last = stop || (seconds > 0 && time(NULL) >= end);

        while ((rc = sbuf_take(&r, e)) == 1) {
            size_t n = r.ele_size == HV_HSM_SBUF_LOG_ELE ? strnlen(e, sizeof(e)) : r.ele_size;

            fwrite(e, 1, n, out);
            if (n < r.ele_size)         /* the NUL ends a log message */
                fputc('\n', out);
        }
        if (rc < 0) {
            fprintf(stderr, "hyper-trace: %s: corrupt ring (head %u tail %u size %u), stopped\n",
                    name, r.sb->head, r.sb->tail, r.size);
            rc = 2;
            break;
        }
        if (last)
            break;
        usleep(10000);
    }
    fprintf(stderr, "hyper-trace: %s: %llu entries, found full %llu times\n",
            name, r.taken, r.full);
    if (ferror(out) || fclose(out) != 0) {
        fprintf(stderr, "hyper-trace: %s: write failed\n", path);
        return rc > 1 ? rc : 1;
    }
    return rc;
}

int main(int argc, char **argv)
{
    struct sigaction sa = { .sa_handler = on_signal };  /* no SA_RESTART: wait() sees it */
    long seconds = argc > 1 ? strtol(argv[1], NULL, 10) : -1;
    int rc = 0, status;

    if (argc < 4 || seconds < 0) {
        fprintf(stderr, "usage: hyper-trace SECONDS DIR DEVICE...\n");
        return 1;
    }
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    for (int i = 3; i < argc; i++) {
        pid_t pid = fork();

        if (pid == 0)
            _exit(reader(argv[i], argv[2], seconds));
        if (pid < 0) {
            fprintf(stderr, "hyper-trace: fork: %s\n", strerror(errno));
            rc = 1;
        }
    }
    for (;;) {
        pid_t pid = wait(&status);
        int c;

        if (pid < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        c = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        if (c > rc)
            rc = c;
    }
    return rc;
}
