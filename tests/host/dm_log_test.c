/* SPDX-License-Identifier: BSD-3-Clause */
/* The whole DM (main.c and all) on an HSM the test plays, serving a guest
 * that makes it print more than a pipe or terminal holds, while nobody
 * takes the lines: every request is served, the guest's reset and SIGTERM
 * still work, and a line lost is counted. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "dm.h"
#include "guest_layout.h"
#include "vmmapi.h"

#undef main                     /* the Makefile names the DM's own dm_main */
int dm_main(int argc, char **argv);

int tests_run;
int tests_failed;

/* A round of the guest: the driver negotiates (a line on stdout) and
 * enables a queue at a bad address (one on stderr). */
static const struct { unsigned int reg, val; } script[] = {
    { VIRTIO_MMIO_STATUS, 0 },
    { VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1 }, { VIRTIO_MMIO_DRIVER_FEATURES, 1 },
    { VIRTIO_MMIO_STATUS, 0xb }, { VIRTIO_MMIO_QUEUE_NUM, 64 },
    { VIRTIO_MMIO_QUEUE_DESC_LOW, 8 }, { VIRTIO_MMIO_QUEUE_READY, 1 },
};
#define STEPS   (sizeof(script) / sizeof(script[0]))
#define TOTAL   (3000U * STEPS)
#define CHAT    5000            /* lines of each of two threads */
#define LONG    20000           /* bytes of one line */
#define LIMIT   20000U          /* ms: a DM still there then is stuck */
#define OUT_MAX 0x200000U

/* Counted in the DM's process: requests completed; ms waited for a reader
 * in vain; waits of a guest's request for one; writes refused; lines
 * written; the guest at rest, a line waits for its reader. */
static volatile struct { unsigned int served, vain, held, refused, wrote, late; } *n;

/* What a run does besides. FULL: stdout is full once the VM starts, or
 * --reclaim is about to serve it. STOP: Ctrl-S on it as the VM starts.
 * THREADS: they print while the guest is served. LINE: a long line before
 * the VM exists, taken in parts. TERM: one SIGTERM, once a line waits. DRIP:
 * once the VM runs, room for one byte each 0.1 s. DEAF: poll never says
 * there is room (/dev/kmsg; a serial line with some bytes to send). */
enum { FULL = 1, STOP = 2, THREADS = 4, LINE = 8, TERM = 16, DRIP = 32, DEAF = 64 };
static int does;
static int refuse, refuse_err, refuse_run;     /* that many writes of lines fail; from the VM's start */

static char kernel[] = "/tmp/dm_log_test.XXXXXX", disk[] = "/tmp/dm_log_disk.XXXXXX";
static int hsm = -1, evfd = -1, bell[2], serving, running, reclaim;
static unsigned long long seq;
static char is_log[1024] = { 0, 1, 1 };        /* the fds of the DM's lines */
static pthread_t chat[2];

static unsigned int now(void)
{
    struct timespec t;

    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned int)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

int __real_open(const char *path, int flags, ...);
ssize_t __real_write(int fd, const void *s, size_t len);

/* Not a byte more goes in, whatever its size. */
static void fill(int fd)
{
    static const char x[4096];
    char path[32];

    (void)snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    fd = __real_open(path, O_WRONLY | O_NONBLOCK);
    for (size_t len = sizeof(x); len > 0; len /= 2)
        while (__real_write(fd, x, len) > 0)
            ;
    (void)close(fd);
}

static void *chatter(void *f)
{
    for (int i = 0; i < CHAT; i++)
        fprintf(f, "dm: chat %d end\n", i);
    return NULL;
}

int __wrap_open(const char *path, int flags, ...)
{
    if (strcmp(path, "/dev/acrn_hsm") == 0)
        return hsm = dup(bell[0]);      /* as the HSM's: readable at most, a request waits */
    int fd = __real_open(strcmp(path, "/sys/firmware/fdt") == 0 ? HOST_DTB : path, flags);

    if (fd >= 0 && fd < (int)sizeof(is_log) && strncmp(path, "/proc/self/fd/", 14) == 0)
        is_log[fd] = 1;
    return fd;
}

/* The DM waits up to `ms` for the reader of a line. */
static void waits(int ms)
{
    if (__atomic_load_n(&serving, __ATOMIC_RELAXED))
        __atomic_fetch_add(&n->held, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&n->served, __ATOMIC_RELAXED) == TOTAL)
        __atomic_store_n(&n->late, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&n->vain, ms, __ATOMIC_RELAXED);
}

int __real_poll(struct pollfd *p, nfds_t k, int ms);
int __wrap_poll(struct pollfd *p, nfds_t k, int ms)
{
    int rc, deaf = k == 1 && p->events == POLLOUT && (does & DEAF);

    rc = __real_poll(p, deaf ? 0 : k, ms);
    if (rc == 0 && ms != 0 && k == 1 && p->events == POLLOUT)
        waits(ms);
    return rc;
}

static _Thread_local int no_room;       /* the last call was a line's write, EAGAIN */
int __real_usleep(useconds_t us);
int __wrap_usleep(useconds_t us)
{
    if (no_room)
        waits((int)us / 1000);
    return __real_usleep(us);
}

/* One of the writes to refuse, claimed: threads never take refuse below 0. */
static int refused(void)
{
    int k = __atomic_load_n(&refuse, __ATOMIC_RELAXED);

    while (k > 0 && !__atomic_compare_exchange_n(&refuse, &k, k - 1, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        ;
    return k != 0;
}

ssize_t __wrap_write(int fd, const void *s, size_t len)
{
    static unsigned int next;           /* DRIP's next byte */
    int log = fd >= 0 && fd < (int)sizeof(is_log) && is_log[fd], drip = log && (does & DRIP) && running;

    if (log && (!refuse_run || running) && refused()) {
        __atomic_fetch_add(&n->refused, 1, __ATOMIC_RELAXED);
        errno = refuse_err;
        no_room = refuse_err == EAGAIN;
        return -1;
    }
    if (drip && now() < next) {
        errno = EAGAIN;
        no_room = 1;
        return -1;
    }
    if (drip)
        next = now() + 100;
    ssize_t w = __real_write(fd, s, drip ? 1 : log && (does & LINE) && len > 1000 ? 1000 : len);

    no_room = log && w < 0 && errno == EAGAIN;
    if (log && w == (ssize_t)len && ((const char *)s)[len - 1] == '\n')
        __atomic_fetch_add(&n->wrote, 1, __ATOMIC_RELAXED);
    return w;
}

int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
    unsigned int s = n->served;
    uint64_t v = 1;
    va_list ap;

    va_start(ap, cmd);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    no_room = 0;
    if (fd != hsm)
        return 0;
    __atomic_store_n(&serving, cmd == HV_HSM_IOCTL_IO_REQ_WAIT, __ATOMIC_RELAXED);
    if (cmd == HV_HSM_IOCTL_VERSION) {
        *(unsigned int *)arg = (1U << 16) | 0xFFFFU;
        if (does & LINE)
            printf("dm: %0*d\n", LONG, 7);
    } else if (cmd == HV_HSM_IOCTL_SETUP_VM_EVENT_FD) {
        if (((struct hv_hsm_vm_event_fd *)arg)->fd >= 0)
            evfd = ((struct hv_hsm_vm_event_fd *)arg)->fd;
    } else if (cmd == HV_HSM_IOCTL_VM_SET_AFFINITY) {
        errno = EINVAL;         /* to --reclaim: a VM a device model launched */
        return -1;
    } else if (cmd == HV_HSM_IOCTL_IO_REQ_STOP && reclaim && s == 0) {
        if (does & FULL)
            fill(STDOUT_FILENO);
        errno = EBUSY;          /* the dead DM's guest is owed an answer */
        return -1;
    } else if (cmd == HV_HSM_IOCTL_VM_QUERY) {
        ((struct hv_hsm_vm_query *)arg)->state = (seq << 40) | (1ULL << 34) |
            ((unsigned long long)HV_HSM_LIFELINE_GUEST_RESET << 36);
    } else if (cmd == HV_HSM_IOCTL_VM_START && !running) {
        running = 1;
        if (does & FULL)
            fill(STDOUT_FILENO);
        if (does & STOP)
            (void)tcflow(STDOUT_FILENO, TCOOFF);
    } else if (cmd == HV_HSM_IOCTL_IO_REQ_WAIT) {
        *(struct hv_hsm_io_req *)arg = (struct hv_hsm_io_req){
            .dir = HV_HSM_IO_DIR_WRITE, .type = HV_HSM_IO_TYPE_MMIO, .size = 4,
            .addr = GUEST_VIRTIO_BASE + script[s % STEPS].reg, .value = script[s % STEPS].val };
    } else if (cmd == HV_HSM_IOCTL_IO_REQ_COMPLETE) {
        __atomic_store_n(&n->served, ++s, __ATOMIC_RELAXED);
        if ((does & THREADS) && s == 1 && (pthread_create(&chat[0], NULL, chatter, stdout) != 0 ||
                                           pthread_create(&chat[1], NULL, chatter, stderr) != 0))
            abort();
        if ((does & THREADS) && s == TOTAL / 4)
            (void)(pthread_join(chat[0], NULL) + pthread_join(chat[1], NULL));
        if (s == TOTAL / 2 && (seq = 1) != 0 && __real_write(evfd, &v, sizeof(v)) < 0)
            abort();
        if (s == TOTAL && read(hsm, &v, 1) == 1)
            (void)raise(SIGTERM);       /* the guest rests; let in at the next wait */
    }
    return 0;
}

static char out[OUT_MAX], file[OUT_MAX];
static unsigned int took;       /* the last run, ms */

/* Run the DM with `opt`, stdout and stderr (or `err_w`) on `w`, the fds of the bit mask
 * `closed` closed, and read `r` (-1: nobody does) from `from` ms on, or
 * once the guest rests. Its exit code, or -1: it did not end by itself. */
static int closed, err_w = -1;
static int dm(int w, int r, unsigned int from, const char *opt, const char *arg)
{
    char *argv[] = { "hyper-dm", "--vmid", "2", (char *)opt, (char *)arg, "--kernel", kernel, "--vcon", NULL };
    int st = -1, termed = 0;
    unsigned int t0 = now();
    pid_t pid, done = 0;
    size_t len = 0;

    reclaim = strcmp(opt, "--reclaim") == 0;
    memset((void *)n, 0, sizeof(*n));
    fflush(NULL);
    if (pipe(bell) != 0 || __real_write(bell[1], "", 1) != 1)
        return -1;
    if ((pid = fork()) == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);     /* a stuck one does not outlive the test */
        (void)(dup2(w, STDOUT_FILENO) + dup2(err_w < 0 ? w : err_w, STDERR_FILENO));
        for (int fd = 0; fd < 3; fd++)
            if (closed & (1 << fd))
                (void)close(fd);
        st = dm_main(reclaim ? 4 : 8, argv);
        fflush(NULL);
        _exit(st);
    }
    do {
        struct pollfd p = { r, POLLIN, 0 };
        int more = r >= 0 && (done != 0 || n->late || now() - t0 >= from) && __real_poll(&p, 1, 0) > 0 &&
                   len < OUT_MAX - 1;
        ssize_t k = more ? read(r, out + len, OUT_MAX - 1 - len) : 0;

        if ((does & TERM) && n->vain > 0 && !termed)
            termed = kill(pid, SIGTERM) == 0;
        if (k > 0)
            len += (size_t)k;
        else if (done != 0)
            break;              /* ended, and nothing is left in it */
        else if ((done = waitpid(pid, &st, WNOHANG)) == 0)
            (void)__real_usleep(1000);
    } while (now() - t0 < LIMIT);
    if (done == 0) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &st, 0);
    }
    (void)(close(bell[0]) + close(bell[1]));
    out[len] = '\0';
    took = now() - t0;
    printf("  served %u of %u, status 0x%x, %u ms, in vain %u ms, held %u, refused %u, wrote %u, %zu bytes\n",
           n->served, (unsigned int)TOTAL, st, took, n->vain, n->held, n->refused, n->wrote, len);
    return done != 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* Served to the end, reset and SIGTERM included, no request waiting for a
 * reader; around the loop -- start, reset, end -- one second each (stderr
 * has no line then). */
#define SERVED(w) (dm(w, -1, 0, "--vblk", disk) == 0 && n->served == TOTAL && n->held == 0 && n->vain <= 3100)

/* The lines in s, but for the count of lost ones: that is added to *lost. */
static unsigned int lines(char *s, unsigned int *lost)
{
    unsigned int k = 0, l;

    for (char *e; (e = strchr(s, '\n')) != NULL; s = e + 1)
        if (sscanf(s, "dm: %u lines lost here", &l) == 1)
            *lost += l;
        else if (e != s)
            k++;
    return k;
}

int main(void)
{
    static char image[4096], again[4096];
    uint64_t size = sizeof(image);
    int p[2], out_p[2], sv[2], m, s, k = mkstemp(kernel), d = mkstemp(disk);
    unsigned int all, got, lost = 0;
    FILE *t = tmpfile();
    int null = __real_open("/dev/null", O_WRONLY);
    char *head;

    setvbuf(stdout, NULL, _IOLBF, 0);   /* the DM's own call comes too late for a stream in use */
    memcpy(image + 16, &size, 8);
    memcpy(image + 56, "ARM\x64", 4);
    n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (k < 0 || d < 0 || t == NULL || n == MAP_FAILED || write(k, image, sizeof(image)) != sizeof(image) ||
        write(d, image, sizeof(image)) != sizeof(image))
        return 1;

    printf("a file: every line, no count\n");
    does = THREADS;
    TEST_ASSERT(SERVED(fileno(t)) && pread(fileno(t), file, OUT_MAX - 1, 0) > 0);
    all = lines(file, &lost);
    printf("  %u lines\n", all);
    TEST_ASSERT(lost == 0 && all > 2 * TOTAL / STEPS + 2 * CHAT && n->wrote == all);
    printf("a device whose poll never says there is room, though there is: every line\n");
    does = THREADS | DEAF;
    TEST_ASSERT(SERVED(null) && n->wrote == all && n->vain == 0);
    does = THREADS;

    printf("a pipe read once the guest rests: each line is there or counted\n");
    TEST_ASSERT(pipe(p) == 0 && dm(p[1], p[0], LIMIT, "--vblk", disk) == 0 && n->served == TOTAL);
    got = lines(out, &lost);
    printf("  %u lines there, %u lost\n", got, lost);
    TEST_ASSERT(lost > 0 && got + lost == all);
    TEST_ASSERT(strstr(out, "dm: vm2 created") != NULL && strstr(out, "dm: vm2 destroyed\n") != NULL);

    printf("a disk full for some lines: they are counted\n");
    does = THREADS;
    refuse = 100;
    refuse_err = ENOSPC;
    lost = 0;
    TEST_ASSERT(ftruncate(fileno(t), 0) == 0 && lseek(fileno(t), 0, SEEK_SET) == 0 && SERVED(fileno(t)));
    memset(out, 0, sizeof(out));
    TEST_ASSERT(pread(fileno(t), out, OUT_MAX - 1, 0) > 0);
    got = lines(out, &lost);
    printf("  %u lines there, %u lost\n", got, lost);
    TEST_ASSERT(n->refused > 0 && lost > 0 && got + lost == all);

    /* The last run's pipe, full again: what comes before the VM waits, and
     * tries again when another writer takes the room it was promised. */
    printf("a full pipe with another writer, read after 1.5 s: nothing lost before the VM runs\n");
    does = LINE | DEAF;
    refuse = 50;
    refuse_err = EAGAIN;
    fill(p[1]);
    TEST_ASSERT(dm(p[1], p[0], 1500, "--vblk", disk) == 0 && n->served == TOTAL);
    head = strstr(file, "dm: vm2 started");
    TEST_ASSERT(head != NULL && memmem(out, OUT_MAX, file, (size_t)(head - file)) != NULL);
    for (head = out; head < out + OUT_MAX - LONG && strspn(head, "0") < LONG - 1; head++)
        ;
    TEST_ASSERT(head < out + OUT_MAX - LONG && strncmp(head + LONG - 1, "7\n", 2) == 0);
    TEST_ASSERT((fcntl(p[1], F_GETFL) & O_NONBLOCK) == 0);      /* the shell's too: not ours to change */

    /* ... and for ever, once the VM runs: a second each at the start, the
     * reset and the end, without spinning. */
    printf("a pipe with another writer always first\n");
    does = DEAF;
    refuse = -1;
    refuse_run = 1;
    TEST_ASSERT(SERVED(p[1]) && n->refused < 6 * 1100 + 4 * TOTAL / STEPS &&
                took >= 3000 && took < 9000);
    refuse = 0;
    printf("a line taken byte by byte: a second for all of it\n");
    does = DRIP;
    TEST_ASSERT(SERVED(p[1]) && took >= 3000 && took < 6000);

    printf("a pipe nobody reads, full as the VM starts\n");
    does = FULL;
    (void)(close(p[0]) + close(p[1]));
    TEST_ASSERT(pipe(p) == 0 && SERVED(p[1]));
    printf("--reclaim, on that pipe\n");
    TEST_ASSERT(dm(p[1], -1, 0, "--reclaim", NULL) == 0 && n->served == 1 && n->held == 0 &&
                took >= 3000 && n->vain <= 2100);
    TEST_ASSERT(pipe(sv) == 0 && dm(sv[1], -1, 0, "--reclaim", NULL) == 0 && n->served == 1 && n->held == 0);
    printf("one SIGTERM before the VM runs, on that pipe: the DM ends\n");
    does = TERM;
    TEST_ASSERT(dm(p[1], -1, 0, "--vblk", disk) == 1 && n->served == 0);
    printf("stdout on a pipe nobody reads, stderr on one that is read\n");
    does = FULL;
    TEST_ASSERT(pipe(out_p) == 0 && pipe(sv) == 0);
    err_w = sv[1];
    TEST_ASSERT(dm(out_p[1], sv[0], 0, "--vblk", disk) == 0 && n->served == TOTAL && strstr(out, "vm2 created") == NULL);
    lost = 0;
    TEST_ASSERT(lines(out, &lost) >= TOTAL / STEPS && lost > 0);
    err_w = -1;
    does = 0;
    (void)close(p[0]);
    printf("a pipe whose reader is gone\n");
    TEST_ASSERT(SERVED(p[1]));
    printf("a socket nobody reads\n");
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && SERVED(sv[1]));
    does = DEAF;                /* it is not opened again; no wait on poll before the VM */
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0 && SERVED(sv[1]));
    does = 0;
    printf("a terminal nobody reads\n");
    TEST_ASSERT(openpty(&m, &s, NULL, NULL, NULL) == 0 && SERVED(s));
    printf("a terminal stopped as the VM starts\n");
    does = STOP;
    TEST_ASSERT(openpty(&m, &s, NULL, NULL, NULL) == 0 && SERVED(s));
    does = 0;

    /* Closed ones: the next files opened get their numbers. */
    printf("stdout closed: the HSM is number 1\n");
    closed = 2;
    TEST_ASSERT(SERVED(fileno(t)));
    printf("all three closed: the disk is number 2, and no log\n");
    closed = 7;
    TEST_ASSERT(SERVED(fileno(t)));
    TEST_ASSERT(pread(d, again, sizeof(again), 0) == sizeof(again) && memcmp(image, again, sizeof(image)) == 0);

    (void)(unlink(kernel) + unlink(disk));
    printf("dm_log %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
