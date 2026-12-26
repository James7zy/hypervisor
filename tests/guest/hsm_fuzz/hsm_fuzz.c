// SPDX-License-Identifier: GPL-2.0-only
/*
 * hsm_fuzz -- seeded stress of /dev/acrn_hsm from the Service VM.
 *
 *   hsm_fuzz [-s seed] [-d seconds] [-p procs] [-t threads]   random run
 *   hsm_fuzz clean                                            undo VM2 state
 *   hsm_fuzz case <name>                                      one directed case
 *
 * Worker processes run threads that issue ioctls with half-plausible
 * arguments on a shared table of HSM fds and eventfds, and open, close, dup,
 * mmap, poll and fork at random; the parent SIGKILLs workers at random and
 * starts new ones. The kernel side is judged outside (dmesg, KASAN/lockdep,
 * kmemleak, pinned-page counters, rmmod, a VM2 launch afterwards).
 *
 * Left out, because they take the Service VM or a static VM down by
 * legitimate means: VM_START; lifecycle, MEM_REGION, SET_MEMSEG, IRQ, MSI,
 * ioeventfd and io_req calls on VM0/VM1; SET/RESET_PTDEV_INTR and
 * ASSIGN/DEASSIGN_DEVICE (they move the Service VM's own devices); writes
 * into peer RAM; SET_MEMSEG beyond 4 backed pages (pinning up to 1 GB a
 * call is an OOM by design). MEM_CHECK and IO_PROBE are in: the Service VM
 * refuses them.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "hsm_uapi.h"

#define HSM_DEV   "/dev/acrn_hsm"
#define VM2       2U
#define RAM_GPA   0x40000000ULL     /* the DM's guest RAM base (ADR-0039) */
#define RAM_LEN   0x08000000ULL
#define PG        4096ULL
#define NFD       12
#define BUFPAGES  4
#define MAXTHR    16
#define MAXPROC   8

static int fds[NFD];                /* -1: free; HSM fds and eventfds mixed */
static unsigned char *buf;          /* BUFPAGES writable pages, for SET_MEMSEG */
static unsigned char *robuf;        /* one read-only page: FOLL_WRITE fails */
#define NOPS 31
static long *stats;                 /* shared by all workers: per op, calls and successes */
static unsigned long long mapped;   /* where this worker's last MEM_REGION MAP went */

static uint64_t rnd(uint64_t *s)    /* xorshift64*: one stream per thread */
{
    *s ^= *s >> 12;
    *s ^= *s << 25;
    *s ^= *s >> 27;
    return *s * 2685821657736338717ULL;
}

static unsigned int pick(uint64_t *s, unsigned int n)
{
    return (unsigned int)(rnd(s) % n);
}

/* a VM id the run may name: mostly VM2, sometimes one that is not there */
static unsigned int vm_any(uint64_t *s)
{
    static const unsigned int ids[] = { VM2, VM2, VM2, 3, 7, 8, 9, 0xffffffffU };

    return ids[pick(s, sizeof(ids) / sizeof(ids[0]))];
}

/* for read-only calls: VM0 and VM1 too */
static unsigned int vm_ro(uint64_t *s)
{
    return pick(s, 4) == 0 ? pick(s, 2) : vm_any(s);
}

static uint64_t gpa(uint64_t *s)
{
    switch (pick(s, 4)) {
    case 0: return RAM_GPA + (rnd(s) % (RAM_LEN / PG)) * PG;
    case 1: return RAM_GPA + rnd(s) % RAM_LEN;          /* unaligned */
    case 2: return HV_HSM_MEM_IPA;
    default: return rnd(s);
    }
}

static int fd_at(uint64_t *s)
{
    return fds[pick(s, NFD)];
}

static void fd_put(int fd)
{
    for (int i = 0; i < NFD; i++)
        if (__sync_bool_compare_and_swap(&fds[i], -1, fd))
            return;
    close(fd);
}

static void fd_close(uint64_t *s)
{
    int i = (int)pick(s, NFD), fd = fds[i];

    if (fd >= 0 && __sync_bool_compare_and_swap(&fds[i], fd, -1))
        close(fd);
}

/* the argument: mostly a real struct, sometimes a bad pointer */
static void *argp(uint64_t *s, void *real)
{
    switch (pick(s, 16)) {
    case 0: return NULL;
    case 1: return (void *)(uintptr_t)0xffff000000001000ULL;   /* kernel */
    case 2: return robuf;                                       /* RO page */
    default: return real;
    }
}

static void fill(uint64_t *s, void *p, size_t n)
{
    unsigned char *b = p;

    for (size_t i = 0; i < n; i++)
        b[i] = (unsigned char)rnd(s);
}

static void op_trace(uint64_t *s)
{
    char name[32];
    unsigned char *m;
    size_t len = (size_t)((pick(s, 34) + 1) * PG);   /* up to past the cap */
    int fd;

    snprintf(name, sizeof(name), "/dev/acrn_%s_%u", pick(s, 2) ? "trace" : "hvlog",
             pick(s, 5));
    fd = open(name, O_RDWR);
    if (fd < 0)
        return;
    m = mmap(NULL, len, PROT_READ | PROT_WRITE, pick(s, 4) ? MAP_SHARED : MAP_PRIVATE,
             fd, pick(s, 8) ? 0 : (off_t)PG);
    if (m != MAP_FAILED) {
        volatile unsigned char c = m[0];

        (void)c;
        if (pick(s, 4) == 0)        /* the reader's field: a corrupt head */
            ((volatile struct hv_hsm_sbuf *)m)->head = (unsigned int)rnd(s);
        munmap(m, len);
    }
    close(fd);
}

static void op_peer_mmap(uint64_t *s, int fd)
{
    size_t len = (size_t)((pick(s, 4) + 1) * PG);
    off_t off = (off_t)((rnd(s) % 0x11000ULL) * PG);   /* in and past 256 MB */
    unsigned char *m = mmap(NULL, len, PROT_READ, pick(s, 4) ? MAP_SHARED : MAP_PRIVATE,
                            fd, off);

    if (m != MAP_FAILED) {
        volatile unsigned char c = m[len - 1];

        (void)c;
        munmap(m, len);
    }
}

static int op_memseg(uint64_t *s, int fd, int unset)
{
    struct hv_hsm_memseg m = { .vmid = pick(s, 3) ? VM2 : vm_any(s) };
    unsigned int n = pick(s, BUFPAGES) + 1;

    m.user_vm_pa = pick(s, 4) ? RAM_GPA + pick(s, 8) * PG : gpa(s);
    m.len = n * PG;
    switch (pick(s, 8)) {
    case 0: m.vma_base = (uintptr_t)robuf; m.len = PG; break;
    case 1: m.vma_base = (uintptr_t)buf + 1; break;
    case 2: m.vma_base = (uintptr_t)buf; m.len = 1ULL << 30; break; /* runs off */
    case 3: m.attr = (unsigned int)rnd(s); m.vma_base = (uintptr_t)buf; break;
    default: m.vma_base = (uintptr_t)buf + (BUFPAGES - n) * PG; break;
    }
    if (unset && pick(s, 4) != 0)
        m.vma_base = 0;
    return ioctl(fd, unset ? HV_HSM_IOCTL_UNSET_MEMSEG : HV_HSM_IOCTL_SET_MEMSEG,
                 argp(s, &m));
}

static void op_fork(uint64_t *s)
{
    pid_t pid = fork();

    if (pid == 0) {
        uint64_t cs = rnd(s) | 1;
        int fd = fd_at(&cs);
        unsigned int v = VM2;

        /* the child shares every open file with the parent */
        if (fd >= 0) {
            (void)ioctl(fd, HV_HSM_IOCTL_IO_REQ_ATTACH, &v);
            (void)ioctl(fd, HV_HSM_IOCTL_VM_CREATE, &v);
        }
        usleep(pick(&cs, 3000));
        _exit(0);
    }
    if (pid > 0) {
        usleep(pick(s, 3000));
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
}

static void one_op(uint64_t *s)
{
    int fd = fd_at(s);
    unsigned int v = vm_any(s);
    union {
        unsigned int u;
        unsigned long long ull;
        struct hv_hsm_vm_query q;
        struct hv_hsm_vm_affinity a;
        struct hv_hsm_io_req r;
        struct hv_hsm_mem_region mr;
        struct hv_hsm_vm_event_fd e;
        struct hv_hsm_ioeventfd io;
        struct hv_hsm_irqfd irq;
        struct hv_hsm_mmio_window w;
        struct hv_hsm_gpa2hpa g;
        struct hv_hsm_irqline l;
        struct hv_hsm_msi msi;
        struct hv_hsm_vm_ram ram;
        struct hv_hsm_irq_owner own;
        struct hv_hsm_mem_check mc;
        unsigned char raw[64];
    } a;
    static const unsigned long life[] = {
        HV_HSM_IOCTL_VM_PAUSE, HV_HSM_IOCTL_VM_RESUME, HV_HSM_IOCTL_VM_CREATE,
        HV_HSM_IOCTL_VM_RESET, HV_HSM_IOCTL_VM_DESTROY,
    };

    unsigned int op = pick(s, NOPS);
    int rc = -1;

    fill(s, &a, sizeof(a));
    if (fd < 0 && pick(s, 4) != 0) {
        fd = open(HSM_DEV, O_RDWR);
        if (fd >= 0)
            fd_put(fd);
        return;
    }
    switch (op) {
    case 0: rc = ioctl(fd, HV_HSM_IOCTL_VERSION, argp(s, &a)); break;
    case 1:
        a.q.vmid = vm_ro(s);
        a.q.flags = pick(s, 4) ? 0 : a.q.flags;
        rc = ioctl(fd, HV_HSM_IOCTL_VM_QUERY, argp(s, &a));
        break;
    case 2: case 3:
        a.u = v;
        rc = ioctl(fd, life[pick(s, 5)], argp(s, &a));
        break;
    case 4:
        a.a.vmid = v;
        a.a.flags = pick(s, 8);
        a.a.nr_vcpus = pick(s, 4);
        a.a.pad = pick(s, 4) ? 0 : 1;
        a.a.pcpus = pick(s, 2) ? 0x0302ULL : rnd(s);
        rc = ioctl(fd, HV_HSM_IOCTL_VM_SET_AFFINITY, argp(s, &a));
        break;
    case 5: case 6:
        a.u = v;
        rc = ioctl(fd, pick(s, 2) ? HV_HSM_IOCTL_IO_REQ_ATTACH : HV_HSM_IOCTL_IO_REQ_START,
                    argp(s, &a));
        break;
    case 7:
        rc = ioctl(fd, pick(s, 2) ? HV_HSM_IOCTL_IO_REQ_WAIT : HV_HSM_IOCTL_IO_REQ_WAIT_V10,
                    argp(s, &a));
        break;
    case 8:
        a.r.slot = pick(s, 18);
        rc = ioctl(fd, pick(s, 2) ? HV_HSM_IOCTL_IO_REQ_COMPLETE
                                   : HV_HSM_IOCTL_IO_REQ_COMPLETE_V10, argp(s, &a));
        break;
    case 9: rc = ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, argp(s, &a)); break;
    case 10:
        a.mr.vmid = v;
        a.mr.op = pick(s, 3);
        /* half the time where the module page went: an UNMAP that matches */
        a.mr.ipa = pick(s, 2) ? __atomic_load_n(&mapped, __ATOMIC_RELAXED) : gpa(s);
        a.mr.len = pick(s, 4) ? PG : a.mr.len;
        rc = ioctl(fd, HV_HSM_IOCTL_MEM_REGION, argp(s, &a));
        if (rc == 0 && a.mr.op == HV_HSM_MEM_OP_MAP)
            __atomic_store_n(&mapped, a.mr.ipa, __ATOMIC_RELAXED);
        break;
    case 11:
        a.e.vmid = pick(s, 4) ? pick(s, 10) : v;
        a.e.fd = pick(s, 3) ? fd_at(s) : (pick(s, 2) ? -1 : (int)rnd(s));
        rc = ioctl(fd, HV_HSM_IOCTL_SETUP_VM_EVENT_FD, argp(s, &a));
        break;
    case 12: case 13:
        a.io.vmid = v;
        a.io.fd = fd_at(s);
        a.io.flags = pick(s, 4) ? (pick(s, 3) << 1) : a.io.flags;
        a.io.len = 1U << pick(s, 4);
        a.io.addr = pick(s, 2) ? 0x10000000ULL + pick(s, 4) * 8U : gpa(s);
        a.io.data = pick(s, 2) ? pick(s, 4) : a.io.data;
        rc = ioctl(fd, HV_HSM_IOCTL_IOEVENTFD, argp(s, &a));
        break;
    case 14: case 15:
        a.irq.vmid = v;
        a.irq.fd = fd_at(s);
        a.irq.flags = pick(s, 8) ? pick(s, 4) : a.irq.flags;
        a.irq.virq = pick(s, 2) ? 32U + pick(s, 64) : a.irq.virq;
        rc = ioctl(fd, HV_HSM_IOCTL_IRQFD, argp(s, &a));
        break;
    case 16: rc = op_memseg(s, fd, 0); break;
    case 17: rc = op_memseg(s, fd, 1); break;
    case 18:
        a.w.vmid = v;
        a.w.flags = pick(s, 4) ? 0 : a.w.flags;
        a.w.base = pick(s, 2) ? 0x10000000ULL : a.w.base;
        a.w.size = pick(s, 2) ? pick(s, 4) * 0x100000ULL : a.w.size;
        rc = ioctl(fd, HV_HSM_IOCTL_VM_SET_MMIO_WINDOW, argp(s, &a));
        break;
    case 19:
        a.g.vmid = vm_ro(s);
        a.g.gpa = gpa(s);
        rc = ioctl(fd, HV_HSM_IOCTL_GPA2HPA, argp(s, &a));
        break;
    case 20:
        a.l.vmid = v;
        a.l.virq = pick(s, 2) ? 32U + pick(s, 64) : a.l.virq;
        a.l.op = pick(s, 4);
        a.l.pad = 0;
        rc = ioctl(fd, HV_HSM_IOCTL_SET_IRQLINE, argp(s, &a));
        break;
    case 21:
        a.msi.vmid = v;
        rc = ioctl(fd, HV_HSM_IOCTL_INJECT_MSI, argp(s, &a));
        break;
    case 22:
        a.ram.vmid = vm_ro(s);
        rc = ioctl(fd, HV_HSM_IOCTL_VM_RAM, argp(s, &a));
        break;
    case 23:
        a.own.irq = pick(s, 1100);
        rc = ioctl(fd, HV_HSM_IOCTL_IRQ_OWNER, argp(s, &a));
        break;
    case 24: {
        struct pollfd p = { .fd = fd, .events = POLLIN };

        (void)poll(&p, 1, (int)pick(s, 3));
        break;
    }
    case 25: op_peer_mmap(s, fd); break;
    case 26:                        /* not a call: ENOTTY, any size */
        rc = ioctl(fd, _IOC(pick(s, 4), 'H', 32U + pick(s, 8), pick(s, 64)), argp(s, &a));
        break;
    case 27:
        switch (pick(s, 4)) {
        case 0: fd_close(s); break;
        case 1: if (fd >= 0) fd_put(dup(fd)); break;
        case 2: fd_put(eventfd(0, pick(s, 2) ? EFD_NONBLOCK : 0)); break;
        default: if (fd >= 0) { uint64_t one = 1; (void)!write(fd, &one, 8); } break;
        }
        break;
    case 28: op_trace(s); break;
    case 29:
        a.mc.gpa = gpa(s);
        rc = ioctl(fd, pick(s, 2) ? HV_HSM_IOCTL_MEM_CHECK : HV_HSM_IOCTL_IO_PROBE, argp(s, &a));
        break;
    default:
        if (pick(s, 8) == 0)
            op_fork(s);
        else
            fd_close(s);
        break;
    }
    __sync_fetch_and_add(&stats[op * 2U], 1);
    if (rc == 0)
        __sync_fetch_and_add(&stats[op * 2U + 1U], 1);
}

static void on_sig(int sig)
{
    (void)sig;                      /* only to interrupt a blocking WAIT */
}

static void *thread_fn(void *p)
{
    uint64_t s = (uint64_t)(uintptr_t)p;

    for (;;)                        /* until its process is killed */
        one_op(&s);
    return NULL;
}

/* one worker process: its own fd table, threads, and a ticker that keeps
 * interrupting them, so a WAIT with no request never blocks for good. */
static void worker(uint64_t seed, int threads)
{
    pthread_t t[MAXTHR];
    struct sigaction sa = { .sa_handler = on_sig };   /* no SA_RESTART */

    sigaction(SIGUSR1, &sa, NULL);
    for (int i = 0; i < NFD; i++)
        fds[i] = -1;
    fds[0] = open(HSM_DEV, O_RDWR);
    fds[1] = eventfd(0, 0);
    for (int i = 0; i < threads; i++)
        pthread_create(&t[i], NULL, thread_fn, (void *)(uintptr_t)(seed * 31U + (uint64_t)i + 1U));
    for (;;) {
        usleep(5000);
        for (int i = 0; i < threads; i++)
            pthread_kill(t[i], SIGUSR1);
    }
}

static int devfd(void)
{
    int fd = open(HSM_DEV, O_RDWR);

    if (fd < 0) {
        perror(HSM_DEV);
        exit(2);
    }
    return fd;
}

static unsigned long long lc(int fd, unsigned int vmid)
{
    struct hv_hsm_vm_query q = { .vmid = vmid };

    return ioctl(fd, HV_HSM_IOCTL_VM_QUERY, &q) == 0 ? HV_HSM_VM_QUERY_LC(q.state) : 9;
}

/* Undo what a run may leave: consumers stopped, the post-launched VMs it
 * names (2, 3: where the board has it) destroyed -- which releases their memsegs, module page and
 * eventfds. 0: each EMPTY. */
static int clean(void)
{
    int fd = devfd(), left = 0;
    unsigned long long h;

    for (int i = 0; i < 16; i++)    /* kernel-mode consumers: any fd stops one */
        (void)ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &h);
    for (unsigned int v = VM2; v <= 3U; v++) {
        unsigned long long l = lc(fd, v);
        int dm = devfd();

        /* a DM consumer only its own fd stops: take over the one whose
         * DM was killed (or start one), then stop it */
        if (ioctl(dm, HV_HSM_IOCTL_IO_REQ_ATTACH, &v) == 0)
            for (int i = 0; i < 1000 && ioctl(dm, HV_HSM_IOCTL_IO_REQ_STOP, &h) != 0 &&
                            (errno == EBUSY || errno == EINTR); i++)
                usleep(1000);
        close(dm);

        if (l == 9)                 /* no such VM on this board */
            continue;
        if (l != 0) {
            (void)ioctl(fd, HV_HSM_IOCTL_VM_PAUSE, &v);
            if (ioctl(fd, HV_HSM_IOCTL_VM_DESTROY, &v) != 0)
                printf("hsm_fuzz: clean: destroy vm%u: %s\n", v, strerror(errno));
            l = lc(fd, v);
        }
        printf("hsm_fuzz: clean: vm%u lc %llu\n", v, l);
        left |= l != 0;
    }
    close(fd);
    return left;
}

static int verdict(const char *name, int ok, const char *why)
{
    printf("hsm_fuzz: case %s %s%s%s\n", name, ok ? "PASS" : "FAIL", ok ? "" : ": ", ok ? "" : why);
    return ok ? 0 : 1;
}

/* MEM_REGION MAP of a VM that is not there must fail with the hypervisor's
 * error and leave the module page free: a second MAP sees the same error,
 * not EBUSY. Run with the page free (no VM that could hold it). */
static int case_map_leak(void)
{
    int fd = devfd();
    struct hv_hsm_mem_region r = { .vmid = 9, .op = HV_HSM_MEM_OP_MAP,
                                   .ipa = HV_HSM_MEM_IPA, .len = PG };
    int e1, e2;

    e1 = ioctl(fd, HV_HSM_IOCTL_MEM_REGION, &r) == 0 ? 0 : errno;
    e2 = ioctl(fd, HV_HSM_IOCTL_MEM_REGION, &r) == 0 ? 0 : errno;
    printf("hsm_fuzz: map vm9: %s, again: %s\n", strerror(e1), strerror(e2));
    close(fd);
    return verdict("map-leak", e1 != 0 && e1 != EBUSY && e2 == e1,
                   "a failed MAP kept the module page (EBUSY)");
}

/* An fd that attached no DM consumer must not stop another fd's: STOP
 * from a fresh fd, while only fd A's DM consumer of VM2 runs. */
static int case_stop_other(void)
{
    int a = devfd(), b = devfd();
    unsigned int v = VM2;
    unsigned long long h;
    int rc, ok;

    if (ioctl(a, HV_HSM_IOCTL_VM_CREATE, &v) != 0 || ioctl(a, HV_HSM_IOCTL_IO_REQ_ATTACH, &v) != 0) {
        printf("hsm_fuzz: stop-other setup: %s\n", strerror(errno));
        return 2;
    }
    rc = ioctl(b, HV_HSM_IOCTL_IO_REQ_STOP, &h) == 0 ? 0 : errno;
    /* still A's: WAIT would block (EAGAIN-free check via poll: not readable) */
    {
        struct pollfd p = { .fd = a, .events = POLLIN };

        ok = rc != 0 && poll(&p, 1, 0) == 0;
    }
    printf("hsm_fuzz: stop from another fd: %s\n", rc == 0 ? "stopped" : strerror(rc));
    close(b);
    close(a);
    (void)clean();
    return verdict("stop-other", ok, "a fresh fd stopped fd A's DM consumer");
}

/* The same through a stale attachment: A attached and stopped its own
 * consumer; B attached VM2 since. A's STOP must not stop B's. */
static int case_stop_stale(void)
{
    int a = devfd(), b = devfd();
    unsigned int v = VM2;
    unsigned long long h;
    int rc, ok;

    if (ioctl(a, HV_HSM_IOCTL_VM_CREATE, &v) != 0 || ioctl(a, HV_HSM_IOCTL_IO_REQ_ATTACH, &v) != 0 ||
        ioctl(a, HV_HSM_IOCTL_IO_REQ_STOP, &h) != 0 || ioctl(b, HV_HSM_IOCTL_IO_REQ_ATTACH, &v) != 0) {
        printf("hsm_fuzz: stop-stale setup: %s\n", strerror(errno));
        return 2;
    }
    rc = ioctl(a, HV_HSM_IOCTL_IO_REQ_STOP, &h) == 0 ? 0 : errno;
    {
        struct pollfd p = { .fd = b, .events = POLLIN };

        ok = rc != 0 && poll(&p, 1, 0) == 0;
    }
    printf("hsm_fuzz: stale fd's stop: %s\n", rc == 0 ? "stopped" : strerror(rc));
    close(b);
    close(a);
    (void)clean();
    return verdict("stop-stale", ok, "fd A stopped fd B's DM consumer");
}

/* The test-only calls: the Service VM refuses both; elsewhere MEM_CHECK
 * reads the gate's scratch page and nothing else. Never a read of the
 * address itself in the Service VM: its own RAM, or MMIO. */
static int case_test_only(void)
{
    int fd = devfd();
    struct hv_hsm_irq_owner o = { .irq = 0 };
    int service = ioctl(fd, HV_HSM_IOCTL_IRQ_OWNER, &o) == 0 || errno != EPERM;
    struct hv_hsm_mem_check c = { .gpa = HV_HSM_MEM_IPA + PG };
    unsigned int v;
    int e1, e2 = EPERM, e3 = EPERM;

    e1 = ioctl(fd, HV_HSM_IOCTL_MEM_CHECK, &c) == 0 ? 0 : errno;
    if (service) {
        c.gpa = HV_HSM_MEM_IPA;
        e2 = ioctl(fd, HV_HSM_IOCTL_MEM_CHECK, &c) == 0 ? 0 : errno;
        e3 = ioctl(fd, HV_HSM_IOCTL_IO_PROBE, &v) == 0 ? 0 : errno;
    }
    printf("hsm_fuzz: %s: mem-check next page %s, scratch %s, probe %s\n",
           service ? "Service VM" : "user VM", strerror(e1), strerror(e2), strerror(e3));
    close(fd);
    return verdict("test-only", e1 == EPERM && e2 == EPERM && e3 == EPERM,
                   "a test-only call ran where it must be refused");
}

/* A WAIT that cannot copy the request out gives it back: the same fd's
 * next WAIT gets it. Run while VM1 probes the DM address (the probe is a
 * read and a write); answers both, the read with the test magic. */
static int case_wait_fault(void)
{
    int fd = devfd(), e, served = 0, ok;
    unsigned int v = 1;
    struct pollfd p = { .fd = fd, .events = POLLIN };
    struct hv_hsm_io_req r;
    unsigned long long h;
    void *ro = mmap(NULL, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (ro == MAP_FAILED || ioctl(fd, HV_HSM_IOCTL_IO_REQ_ATTACH, &v) != 0 ||
        poll(&p, 1, 20000) != 1) {
        printf("hsm_fuzz: wait-fault setup: %s\n", strerror(errno));
        return 2;
    }
    e = ioctl(fd, HV_HSM_IOCTL_IO_REQ_WAIT, ro) == 0 ? 0 : errno;
    ok = e == EFAULT && poll(&p, 1, 0) == 1;    /* ready again */
    while (served < 2 && poll(&p, 1, 10000) == 1 && ioctl(fd, HV_HSM_IOCTL_IO_REQ_WAIT, &r) == 0) {
        r.value = HV_HSM_IO_READ_MAGIC;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_COMPLETE, &r) != 0)
            break;
        served++;
    }
    /* the last DONE leaves after COMPLETE returns: EBUSY until then */
    for (int i = 0; i < 1000 && ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &h) != 0 &&
                    (errno == EBUSY || errno == EINTR); i++)
        usleep(1000);
    printf("hsm_fuzz: wait to a read-only buffer: %s, then served %d\n", strerror(e), served);
    close(fd);
    return verdict("wait-fault", ok && served == 2, "a WAIT that could not copy out kept the request");
}

int main(int argc, char **argv)
{
    uint64_t seed = 1;
    int secs = 60, procs = 3, threads = 4, opt;
    pid_t pid[MAXPROC];
    uint64_t s;
    time_t end;

    if (argc >= 2 && strcmp(argv[1], "clean") == 0)
        return clean();
    if (argc >= 3 && strcmp(argv[1], "case") == 0) {
        if (strcmp(argv[2], "map-leak") == 0)
            return case_map_leak();
        if (strcmp(argv[2], "stop-other") == 0)
            return case_stop_other();
        if (strcmp(argv[2], "stop-stale") == 0)
            return case_stop_stale();
        if (strcmp(argv[2], "test-only") == 0)
            return case_test_only();
        if (strcmp(argv[2], "wait-fault") == 0)
            return case_wait_fault();
        fprintf(stderr, "unknown case %s\n", argv[2]);
        return 2;
    }
    while ((opt = getopt(argc, argv, "s:d:p:t:")) != -1) {
        switch (opt) {
        case 's': seed = strtoull(optarg, NULL, 0); break;
        case 'd': secs = atoi(optarg); break;
        case 'p': procs = atoi(optarg); break;
        case 't': threads = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-s seed] [-d secs] [-p procs] [-t threads] | clean | case <name>\n",
                    argv[0]);
            return 2;
        }
    }
    if (procs < 1 || procs > MAXPROC || threads < 1 || threads > MAXTHR || seed == 0) {
        fprintf(stderr, "procs 1..%d, threads 1..%d, seed != 0\n", MAXPROC, MAXTHR);
        return 2;
    }
    close(devfd());                 /* fail early without the module */
    buf = mmap(NULL, BUFPAGES * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    robuf = mmap(NULL, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED || robuf == MAP_FAILED)
        return 2;
    memset(buf, 0x5a, BUFPAGES * PG);
    stats = mmap(NULL, 2 * NOPS * sizeof(long), PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (stats == MAP_FAILED)
        return 2;
    printf("hsm_fuzz: seed %llu, %d s, %d procs x %d threads\n",
           (unsigned long long)seed, secs, procs, threads);
    fflush(stdout);
    s = seed;
    for (int i = 0; i < procs; i++)
        if ((pid[i] = fork()) == 0)
            worker(rnd(&s) | 1, threads);
    end = time(NULL) + secs;
    while (time(NULL) < end) {
        int i = (int)pick(&s, (unsigned int)procs);

        usleep(20000 + pick(&s, 200000));
        kill(pid[i], SIGKILL);      /* killed in the middle of whatever */
        waitpid(pid[i], NULL, 0);
        if ((pid[i] = fork()) == 0)
            worker(rnd(&s) | 1, threads);
    }
    for (int i = 0; i < procs; i++) {
        kill(pid[i], SIGKILL);
        waitpid(pid[i], NULL, 0);
    }
    printf("hsm_fuzz: run done; op calls/ok:");
    for (int i = 0; i < NOPS; i++)
        printf(" %d:%ld/%ld", i, stats[2 * i], stats[2 * i + 1]);
    printf("\n");
    return clean();
}
