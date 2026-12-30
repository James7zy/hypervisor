/* SPDX-License-Identifier: BSD-3-Clause */
/* Random guest input for the DM's virtio-mmio devices (rnd, console, blk,
 * gpio, i2c, input, net) and its RTCs (pl031, CMOS), all in one process as
 * the DM runs them. A fixed-seed generator plays the untrusted guest: it
 * writes the registers, mostly as a driver would, puts mostly valid chains
 * on the rings with edge values, loops, indirect tables and addresses out
 * of guest memory, and plays the host side (completions, packets, events,
 * edges). The guest's other vCPU is the fakes' hook: when the DM calls out
 * (paddr_guest2host, the interrupt, an adapter ioctl) it may rewrite the
 * descriptor just read, the buffers just mapped, the used index, or
 * publish more chains. Expected: no sanitizer report (guest RAM is on the
 * heap, and its ring area poisoned but for what the DM mapped); no access
 * of the guest does more than WORK_MAX mappings; no step runs past the
 * watchdog; after a reset every device serves a known-good request again.
 * DMFUZZ_SEED and DMFUZZ_STEPS run the long version, DMFUZZ_SKIP masks the
 * input classes (SK_*) a known finding keeps hitting, DMFUZZ_LOG keeps
 * the DM's messages. A failure prints the seed and the step.
 * Not here: vsock and vhost-net (their rings go to the kernel); virtio-pci,
 * xHCI and USB, ivshmem and the PCI core are dm_pci_fuzz_test.c's. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/i2c-dev.h>
#include <linux/input.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_gpio.h>
#include <linux/virtio_mmio.h>
#include <linux/virtio_net.h>
#include <sanitizer/asan_interface.h>
#include <sanitizer/common_interface_defs.h>
#include "host_test.h"
#include "inout.h"
#include "mem.h"
#include "pl031.h"
#include "virtio.h"
#include "virtio_block.h"
#include "virtio_console.h"
#include "virtio_gpio.h"
#include "virtio_i2c.h"
#include "virtio_input.h"
#include "virtio_net.h"
#include "virtio_rnd.h"
#include "vrtc.h"

int tests_run;
int tests_failed;

/* host_test.h's, to fd 2: stdout is the DM's, and quiet. */
#undef TEST_ASSERT
#define TEST_ASSERT(cond) do { \
    tests_run++; \
    if (!(cond)) { \
        tests_failed++; \
        dprintf(2, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        where(); \
    } \
} while (0)
static void where(void);

#define GMEM      0x100000U     /* guest RAM, on the heap: ASan's redzone ends it */
#define BUF0      0x40000U      /* buffers from here; rings below */
#define WORK_MAX  (1U << 17)    /* mappings per access: 5 x 256 chains of <= 96 */
#define SK_STORM   1U           /* the other vCPU refills the ring without end */
#define SK_DISABLE 2U           /* QUEUE_READY 0 on a live queue */
#define SK_ALIGN   4U           /* ring addresses not aligned as virtio 2.7 asks */
#define SK_OVERLAP 8U           /* a queue's avail ring on its used ring */

/* virtio-i2c's request header, as the backend has it (uapi headers lag). */
struct i2c_hdr { uint16_t addr, padding; uint32_t flags; };
#define I2C_HDR_RD 2U

static uint8_t *gmem;
static uint64_t seed, rs, step;
static unsigned skip;
static const char *what = "init", *who = "-";     /* the step, its device */
static pthread_t main_tid;

static uint64_t rnd64(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}
static uint32_t rn(uint32_t n) { return n ? (uint32_t)(rnd64() % n) : 0; }
static int one_in(uint32_t n) { return rn(n) == 0; }
static int in_gmem(uint64_t gpa, uint64_t len) { return gpa < GMEM && len <= GMEM - gpa; }

/* The DM's own messages (stdout, stderr's stream) go to /dev/null unless
 * DMFUZZ_LOG is set; ours and the sanitizers' to fd 2. */
static const int logfd = 2;

static void where(void)
{
    dprintf(logfd, "dmfuzz: seed 0x%llx step %llu at %s %s\n", (unsigned long long)seed,
            (unsigned long long)step, what, who);
}
/* UBSan's runtime exits without ASan's death callback: make it abort. */
const char *__ubsan_default_options(void);
const char *__ubsan_default_options(void) { return "abort_on_error=1:print_stacktrace=1"; }
static void aborted(int sig)
{
    where();
    signal(sig, SIG_DFL);
    raise(sig);
}
static void watchdog(int sig)
{
    (void)sig;
    dprintf(logfd, "dmfuzz: watchdog: one step ran over 10 s\n");
    where();
    _exit(3);
}

/* ---- the guest as the generator sees it ---------------------------- */

struct gq {
    uint64_t desc, avail, used;
    uint16_t size, nd, ai;      /* ring size; next descriptor; avail idx */
    int ready;
    uint64_t md, ma, mu;        /* the rings as the DM mapped them (enable) */
    uint16_t mn;                /* their size then; 0: the DM holds none */
};
struct dev {
    const char *name;
    uint64_t ipa;
    int nvq;
    uint16_t qmax;
    uint32_t sel;
    struct gq q[2];
};
enum { RND, CON, BLK, GPIO, I2C, INPUT, NET, BLK2, NDEV };
static struct dev devs[NDEV] = {
    [RND] = { "rnd", 0x0a000000, 1, 64 },   [CON] = { "console", 0x0a000200, 2, 64 },
    [BLK] = { "blk", 0x0a000400, 1, 64 },   [GPIO] = { "gpio", 0x0a000600, 2, 64 },
    [I2C] = { "i2c", 0x0a000800, 1, 64 },   [INPUT] = { "input", 0x0a000a00, 2, 64 },
    [NET] = { "net", 0x0a000c00, 2, 256 },
    [BLK2] = { "blk2", 0x0a000e00, 1, 64 },
};
#define PL031_IPA 0x0a001000ULL

/* the queue a notification or host event is for: the hook's target */
static struct gq *cur;
static int racy, storm;
static long refill;
static unsigned long work;
static struct { uint64_t gpa; size_t len; } seen[8];
static unsigned nseen;
static struct { uint64_t gpa, len; } lent[64];
static unsigned nlent;

/* The generator writes a ring only where it lies in RAM, aligned (2.7). */
static int ring_ok(const struct gq *g)
{
    return g != NULL && g->size != 0 && in_gmem(g->desc, 16ULL * g->size) && g->desc % 16 == 0 &&
           in_gmem(g->avail, 6 + 2ULL * g->size) && g->avail % 2 == 0 &&
           in_gmem(g->used, 6 + 8ULL * g->size) && g->used % 4 == 0;
}

/* The guest's other vCPU, run where the DM calls out. */
static void other_vcpu(uint64_t gpa)
{
    struct gq *g = cur;
    int ring = ring_ok(g);
    struct vring_desc *d = ring ? (struct vring_desc *)(gmem + g->desc) : NULL;
    struct vring_avail *a = ring ? (struct vring_avail *)(gmem + g->avail) : NULL;

    if (ring && storm && refill > 0) {
        a->ring[a->idx % g->size] = a->ring[(uint16_t)(a->idx - 1) % g->size];
        a->idx++;
        refill--;
        return;
    }
    switch (rn(8)) {
    case 0: case 1:             /* the descriptor just mapped: longer, or elsewhere */
        for (unsigned i = 0; ring && i < g->size; i++)
            if (d[i].addr == gpa) {
                if (one_in(2))
                    d[i].len = one_in(2) ? 0xFFFFFFFFU : GMEM;
                else
                    d[i].addr = GMEM - 1;
                break;
            }
        break;
    case 2:                     /* more chains */
        if (ring && refill > 0) {
            a->ring[a->idx % g->size] = (uint16_t)rn(g->size);
            a->idx++;
            refill--;
        }
        break;
    case 3: case 4: {           /* bytes of a buffer the DM mapped */
        unsigned k = rn(nseen < 8 ? nseen : 8);
        if (nseen != 0 && in_gmem(seen[k].gpa, seen[k].len))
            for (size_t i = 0; i < seen[k].len && i < 16; i++)
                gmem[seen[k].gpa + i] = (uint8_t)rnd64();
        break;
    }
    case 5:
        if (ring)
            ((struct vring_used *)(gmem + g->used))->idx = (uint16_t)rnd64();
        break;
    case 6:
        if (ring) {
            unsigned i = rn(g->size);
            d[i].next = (uint16_t)rn(g->size + 2);
            d[i].flags ^= (uint16_t)(1U << rn(3));
        }
        break;
    default:
        break;
    }
}

static void guard(int on);
static void worker_idle(void);
static void hook(uint64_t gpa)
{
    if (racy && pthread_equal(pthread_self(), main_tid) && (storm || one_in(4))) {
        worker_idle();          /* blk's worker may be reading what guard() poisons */
        guard(0);
        other_vcpu(gpa);
        guard(1);
    }
}

/* ---- the DM's environment ------------------------------------------ */

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (pthread_equal(pthread_self(), main_tid)) {
        work++;
        seen[nseen++ % 8].gpa = gpa;
        seen[(nseen - 1) % 8].len = len;
        hook(gpa);
    }
    if (!in_gmem(gpa, len))
        return NULL;
    if (gpa < BUF0) {
        uint64_t n = len < BUF0 - gpa ? len : BUF0 - gpa;

        lent[nlent++ % 64].gpa = gpa;
        lent[(nlent - 1) % 64].len = n;
        __asan_unpoison_memory_region(gmem + gpa, n);
    }
    return gmem + gpa;
}

int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    hook(~0ULL);
    return 0;
}

int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

/* The loop's sources, run by hand at a host-event step. */
static struct source { int fd, on; void (*cb)(void *); void *arg; } src[8];
static int nsrc;

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    if (nsrc == 8)
        return -ENOSPC;
    src[nsrc++] = (struct source){ fd, 0, cb, arg };
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            src[i].on = on;
}

/* While the DM runs, the ring area below BUF0 is poisoned but for the
 * rings the DM mapped at their sizes then and what paddr_guest2host gave
 * it lately: it may touch nothing else there. (Buffers lie above BUF0,
 * unchecked but for RAM's end.)
 * shortcut: "lately" is the last 64 mappings below BUF0; a DM that keeps
 * an older one (a held buffer) reads as a false use-after-poison -- keep
 * them per device until its reset then. */

static void guard(int on)
{
    __asan_unpoison_memory_region(gmem, BUF0);
    if (!on)
        return;
    __asan_poison_memory_region(gmem, BUF0);
    for (unsigned i = 0; i < 64 && i < nlent; i++)
        __asan_unpoison_memory_region(gmem + lent[i].gpa, lent[i].len);
    for (int i = 0; i < NDEV; i++)
        for (int q = 0; q < devs[i].nvq; q++) {
            const struct gq *g = &devs[i].q[q];
            const uint64_t at[3] = { g->md, g->ma, g->mu };
            const uint64_t len[3] = { 16ULL * g->mn, 6 + 2ULL * g->mn, 6 + 8ULL * g->mn };

            for (int k = 0; g->mn != 0 && k < 3; k++)
                if (at[k] < BUF0)
                    __asan_unpoison_memory_region(gmem + at[k], len[k] < BUF0 - at[k] ?
                                                  len[k] : BUF0 - at[k]);
        }
}

/* Work the DM does for one access or host event, bounded. */
static void dm_begin(void)
{
    work = 0;
    guard(1);
}
static void dm_end(void)
{
    worker_idle();
    guard(0);
    if (work > WORK_MAX) {
        dprintf(logfd, "FAIL dmfuzz: %lu mappings for one access\n", work);
        where();
        tests_failed++;
    }
    storm = 0;
}

static void run_src(int fd)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd) {
            dm_begin();
            src[i].cb(src[i].arg);
            dm_end();
        }
}

/* blk's and i2c's workers, made deterministic: every request or job the
 * loop hands over (its broadcast) is done (the worker's completion write)
 * before the generator goes on. */
static volatile unsigned queued, served;
int __real_pthread_cond_broadcast(pthread_cond_t *c);
int __wrap_pthread_cond_broadcast(pthread_cond_t *c)
{
    if (pthread_equal(pthread_self(), main_tid))
        queued++;
    return __real_pthread_cond_broadcast(c);
}

ssize_t __real_write(int fd, const void *b, size_t n);
ssize_t __wrap_write(int fd, const void *b, size_t n);
ssize_t __wrap_write(int fd, const void *b, size_t n)
{
    ssize_t r = __real_write(fd, b, n);

    if (!pthread_equal(pthread_self(), main_tid))
        __atomic_add_fetch(&served, 1, __ATOMIC_RELEASE);
    return r;
}

static void worker_idle(void)
{
    while (__atomic_load_n(&served, __ATOMIC_ACQUIRE) != queued)
        sched_yield();
}

/* The adapters: a gpiochip (8 lines, its line request a pipe), an i2c bus
 * whose reads fill the buffer, an evdev and a tap that take anything. */
#define CHIP 900
#define I2CBUS 901
static int gp[2], inp[2], tap[2], blkevfd = -1, blk2evfd = -1, i2cevfd = -1;

int __real_ioctl(int fd, unsigned long req, ...);
int __wrap_ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (fd == CHIP && req == GPIO_GET_CHIPINFO_IOCTL) {
        *(struct gpiochip_info *)arg = (struct gpiochip_info){ .name = "gpiochip0", .lines = 8 };
        return 0;
    }
    if (fd == CHIP && req == GPIO_V2_GET_LINE_IOCTL) {
        ((struct gpio_v2_line_request *)arg)->fd = gp[0];
        return 0;
    }
    if (fd == gp[0]) {
        hook(~0ULL);
        if (req == GPIO_V2_LINE_GET_VALUES_IOCTL)
            ((struct gpio_v2_line_values *)arg)->bits = rnd64();
        return 0;
    }
    if (fd == I2CBUS) {
        if (req == I2C_FUNCS)
            *(unsigned long *)arg = I2C_FUNC_I2C;
        if (req == I2C_RDWR) {
            struct i2c_rdwr_ioctl_data *d = arg;

            hook(~0ULL);
            for (unsigned i = 0; i < d->nmsgs; i++)
                if ((d->msgs[i].flags & I2C_M_RD) && d->msgs[i].len != 0)
                    memset(d->msgs[i].buf, 0x5A, d->msgs[i].len);
            if (one_in(8)) {
                errno = EIO;
                return -1;
            }
            return (int)d->nmsgs;
        }
        return 0;
    }
    if (fd == inp[0] || fd == tap[0]) {
        if (_IOC_DIR(req) & _IOC_READ)
            memset(arg, 0, _IOC_SIZE(req));
        return 0;
    }
    return __real_ioctl(fd, req, arg);
}

/* ---- guest accesses -------------------------------------------------- */

static uint64_t gaccess(uint64_t addr, int size, int write, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = write ? HV_HSM_IO_DIR_WRITE : HV_HSM_IO_DIR_READ,
                               .addr = addr, .size = (uint32_t)size, .value = v };

    dm_begin();
    (void)emulate_mem(NULL, &r);       /* -ESRCH past a window: the HSM's to answer */
    dm_end();
    return r.value;
}

static uint32_t rd(struct dev *d, uint32_t off) { return (uint32_t)gaccess(d->ipa + off, 4, 0, 0); }

/* A register write, mirrored into the generator's view as the DM keeps it. */
static void wr(struct dev *d, uint32_t off, uint32_t v)
{
    struct gq *g = d->sel < (uint32_t)d->nvq ? &d->q[d->sel] : NULL;

    if (off == VIRTIO_MMIO_QUEUE_READY && g && v == 1 && !g->ready) {
        g->md = g->desc, g->ma = g->avail, g->mu = g->used;
        g->mn = g->size;        /* what the enable maps (and reads) */
    }
    gaccess(d->ipa + off, 4, 1, v);
    switch (off) {
    case VIRTIO_MMIO_QUEUE_SEL: d->sel = v; break;
    case VIRTIO_MMIO_QUEUE_NUM:
        if (g && !g->ready && v && !(v & (v - 1)) && v <= d->qmax)
            g->size = (uint16_t)v;
        break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW:  if (g && !g->ready) g->desc = (g->desc & ~0xFFFFFFFFULL) | v; break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH: if (g && !g->ready) g->desc = (uint32_t)g->desc | (uint64_t)v << 32; break;
    case VIRTIO_MMIO_QUEUE_AVAIL_LOW: if (g && !g->ready) g->avail = (g->avail & ~0xFFFFFFFFULL) | v; break;
    case VIRTIO_MMIO_QUEUE_AVAIL_HIGH: if (g && !g->ready) g->avail = (uint32_t)g->avail | (uint64_t)v << 32; break;
    case VIRTIO_MMIO_QUEUE_USED_LOW:  if (g && !g->ready) g->used = (g->used & ~0xFFFFFFFFULL) | v; break;
    case VIRTIO_MMIO_QUEUE_USED_HIGH: if (g && !g->ready) g->used = (uint32_t)g->used | (uint64_t)v << 32; break;
    case VIRTIO_MMIO_QUEUE_READY:
        if (g && v == 1 && !g->ready) {
            g->ready = rd(d, VIRTIO_MMIO_QUEUE_READY) == 1;
            g->nd = g->ai = 0;
            if (!g->ready)
                g->mn = 0;      /* a failed enable drops the old rings */
        } else if (g && v == 0) {
            g->ready = 0;
        }
        break;
    case VIRTIO_MMIO_STATUS:
        if ((uint8_t)v == 0) {
            d->sel = 0;
            for (int q = 0; q < d->nvq; q++)
                d->q[q] = (struct gq){ .desc = d->q[q].desc, .avail = d->q[q].avail,
                                       .used = d->q[q].used, .size = d->qmax };
        }
        break;
    default:
        break;
    }
}

/* Queue q's rings where a driver puts them: 16 KiB a queue below BUF0. */
static uint64_t home(struct dev *d, int q) { return 0x4000ULL * (2 * (uint64_t)(d - devs) + q); }

static void ring_at(struct dev *d, int q, uint64_t desc, uint64_t avail, uint64_t used)
{
    wr(d, VIRTIO_MMIO_QUEUE_SEL, (uint32_t)q);
    wr(d, VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)desc);
    wr(d, VIRTIO_MMIO_QUEUE_DESC_HIGH, (uint32_t)(desc >> 32));
    wr(d, VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)avail);
    wr(d, VIRTIO_MMIO_QUEUE_AVAIL_HIGH, (uint32_t)(avail >> 32));
    wr(d, VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)used);
    wr(d, VIRTIO_MMIO_QUEUE_USED_HIGH, (uint32_t)(used >> 32));
}

static void enable(struct dev *d, int q, uint16_t size)
{
    uint64_t h = home(d, q);

    wr(d, VIRTIO_MMIO_QUEUE_SEL, (uint32_t)q);
    wr(d, VIRTIO_MMIO_QUEUE_NUM, size);
    ring_at(d, q, h, h + 0x1000, h + 0x2000);
    memset(gmem + h, 0, 0x4000);
    wr(d, VIRTIO_MMIO_QUEUE_READY, 1);
}

/* Reset and bring the device up as Linux does, with `low` feature bits,
 * the rings qmax >> shift. */
static void bring_up(struct dev *d, uint32_t low, unsigned shift)
{
    const uint32_t s = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER;

    wr(d, VIRTIO_MMIO_STATUS, 0);
    wr(d, VIRTIO_MMIO_STATUS, s);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES, low);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(d, VIRTIO_MMIO_DRIVER_FEATURES, 1);              /* VERSION_1 */
    wr(d, VIRTIO_MMIO_STATUS, s | VIRTIO_CONFIG_S_FEATURES_OK);
    for (int q = 0; q < d->nvq; q++)
        enable(d, q, (uint16_t)(d->qmax >> shift));
    wr(d, VIRTIO_MMIO_STATUS, s | VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK);
}

/* ---- chains ----------------------------------------------------------- */

struct seg { uint32_t len; uint16_t w; uint8_t hlen; uint8_t h[16]; };
#define SEG(l, wr) ((struct seg){ .len = (l), .w = (wr) })
static uint64_t bufp = BUF0;
static int tame;                /* a known-good request: no edge addresses */

static uint64_t buf_at(uint32_t len)
{
    uint64_t a;

    if (!tame && one_in(64)) {
        static const uint64_t edge[] = { GMEM - 1, GMEM - 8, GMEM, ~0ULL, 1ULL << 40 };
        return edge[rn(5)] - (one_in(2) ? len : 0);
    }
    if (len > GMEM - BUF0 - 0x100)
        return BUF0;
    if (bufp + len > GMEM)
        bufp = BUF0;
    a = bufp;
    bufp = (bufp + len + 15) & ~15ULL;
    return a;
}

static uint32_t edge_len(void)
{
    static const uint32_t e[] = { 0, 1, 2, 7, 8, 11, 12, 15, 16, 17, 511, 512, 513,
                                  4096, 8193, 65535, 0x7FFFFFFF, 0xFFFFFFFF };
    return e[rn(sizeof(e) / sizeof(e[0]))];
}

static void hdr(struct seg *s, const void *p, size_t n)
{
    s->hlen = (uint8_t)n;
    memcpy(s->h, p, n);
}

/* A valid request for the device's queue q, mostly; n segments in s[]. */
static int shape(int dev, int q, struct seg *s)
{
    const uint16_t W = VRING_DESC_F_WRITE;
    int n = 0;

    switch (dev) {
    case RND:
        for (int i = 0, k = 1 + (int)rn(3); i < k; i++)
            s[n++] = SEG(1 + rn(256), W);
        break;
    case CON:
        s[n++] = SEG(1 + rn(64), q == 0 ? W : 0);
        break;
    case BLK:
    case BLK2: {
        static const uint32_t type[] = { VIRTIO_BLK_T_IN, VIRTIO_BLK_T_OUT, VIRTIO_BLK_T_FLUSH,
                                         VIRTIO_BLK_T_GET_ID, 77 };
        struct virtio_blk_outhdr h = { .type = type[rn(5)],
                                       .sector = one_in(8) ? rnd64() : rn(140) };
        uint16_t dir = h.type == VIRTIO_BLK_T_OUT ? 0 : W;

        s[n] = SEG(16, 0);
        hdr(&s[n++], &h, sizeof(h));
        for (int i = 0, k = h.type == VIRTIO_BLK_T_FLUSH ? 0 : 1 + (int)rn(3); i < k; i++)
            s[n++] = SEG(h.type == VIRTIO_BLK_T_GET_ID ? 20 : 512 * (1 + rn(4)), dir);
        s[n++] = SEG(1, W);
        break;
    }
    case GPIO:
        if (q == 0) {
            struct virtio_gpio_request r = { .type = (uint16_t)(1 + rn(7)), .gpio = (uint16_t)rn(10),
                                             .value = rn(5) };
            s[n] = SEG(8, 0);
            hdr(&s[n++], &r, sizeof(r));
            s[n++] = SEG(2, W);
        } else {
            uint16_t l = (uint16_t)rn(10);
            s[n] = SEG(2, 0);
            hdr(&s[n++], &l, sizeof(l));
            s[n++] = SEG(1, W);
        }
        break;
    case I2C: {
        struct i2c_hdr h = { .addr = (uint16_t)(one_in(4) ? rn(0x100) : one_in(2) ? 0x20 : 0xA0),
                                        .flags = rn(4) };
        s[n] = SEG(8, 0);
        hdr(&s[n++], &h, sizeof(h));
        if (!one_in(4))
            s[n++] = SEG(1 + rn(64), (h.flags & I2C_HDR_RD) ? W : 0);
        s[n++] = SEG(1, W);
        break;
    }
    case INPUT:
        if (q == 0) {
            s[n++] = SEG(8, W);
        } else {
            uint16_t e[4] = { EV_LED, (uint16_t)rn(16), (uint16_t)rn(2), 0 };
            s[n] = SEG(8, 0);
            hdr(&s[n++], e, sizeof(e));
        }
        break;
    case NET:
        if (q == 0) {
            if (one_in(2)) {
                s[n++] = SEG(12 + 1514, W);
            } else {
                s[n++] = SEG(12, W);
                s[n++] = SEG(1514, W);
            }
        } else {
            struct virtio_net_hdr_v1 h = { 0 };
            if (one_in(8))
                h.flags = (uint8_t)rnd64(), h.gso_type = (uint8_t)rnd64(),
                h.csum_start = (uint16_t)rnd64(), h.csum_offset = (uint16_t)rnd64();
            s[n] = SEG(12, 0);
            hdr(&s[n++], &h, sizeof(h));
            s[n++] = SEG(14 + rn(1501), 0);
        }
        break;
    }
    return n;
}

/* One malformed thing about a valid shape. */
static int mangle(struct seg *s, int n)
{
    int i = (int)rn((uint32_t)n);

    switch (rn(5)) {
    case 0: s[i].len = edge_len(); break;
    case 1: s[i].w ^= VRING_DESC_F_WRITE; break;
    case 2: if (n > 1) { memmove(s + i, s + i + 1, (size_t)(n - i - 1) * sizeof(*s)); n--; } break;
    case 3: while (n < 40 && !one_in(8)) s[n++] = SEG(1 + rn(64), (uint16_t)(rn(2) ? VRING_DESC_F_WRITE : 0)); break;
    default: for (int k = 0; k < s[i].hlen; k++) s[i].h[k] = (uint8_t)rnd64(); break;
    }
    return n;
}

static void put(struct vring_desc *t, const struct seg *s, int n, uint16_t base, uint16_t mask)
{
    for (int i = 0; i < n; i++) {
        uint64_t a = buf_at(s[i].len);
        uint16_t k = (uint16_t)((base + i) & mask);

        t[k] = (struct vring_desc){ .addr = a, .len = s[i].len,
            .flags = (uint16_t)(s[i].w | (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)((base + i + 1) & mask) };
        if (in_gmem(a, s[i].hlen))
            memcpy(gmem + a, s[i].h, s[i].hlen);
    }
}

/* Put one chain on queue q (as the generator sees it); 0 if it cannot. */
static int post(int dev, int q, int bad)
{
    struct dev *d = &devs[dev];
    struct gq *g = &d->q[q];
    struct seg s[48];
    int n = shape(dev, q, s);

    if (!ring_ok(g))
        return 0;
    struct vring_desc *t = (struct vring_desc *)(gmem + g->desc);
    struct vring_avail *a = (struct vring_avail *)(gmem + g->avail);
    uint16_t head = (uint16_t)(g->nd % g->size);

    if (bad)
        n = mangle(s, n);
    if (bad && one_in(3)) {     /* indirect, maybe broken */
        uint64_t it = (buf_at(16U * (uint32_t)n) + 15) & ~15ULL;
        uint32_t len = 16U * (uint32_t)n;

        if (in_gmem(it, len)) {
            put((struct vring_desc *)(gmem + it), s, n, 0, 0xFFFF);
            if (one_in(4))
                ((struct vring_desc *)(gmem + it))[rn((uint32_t)n)].flags ^= (uint16_t)(1U << rn(3));
            if (one_in(4))
                ((struct vring_desc *)(gmem + it))[n - 1].next = (uint16_t)rn((uint32_t)n + 1),
                ((struct vring_desc *)(gmem + it))[n - 1].flags |= VRING_DESC_F_NEXT;
        }
        t[head] = (struct vring_desc){ .addr = it, .len = one_in(4) ? edge_len() : len,
                                       .flags = VRING_DESC_F_INDIRECT };
        g->nd++;
    } else {
        if (n > g->size)
            n = g->size;
        put(t, s, n, g->nd, (uint16_t)(g->size - 1));
        g->nd = (uint16_t)(g->nd + n);
        if (bad && one_in(3))   /* a loop back to the head, or past the ring */
            t[(uint16_t)(g->nd - 1) % g->size].flags |= VRING_DESC_F_NEXT,
            t[(uint16_t)(g->nd - 1) % g->size].next = one_in(2) ? head : (uint16_t)(g->size + rn(4));
    }
    a->ring[g->ai % g->size] = bad && one_in(8) ? (uint16_t)rnd64() : head;
    g->ai = (uint16_t)(g->ai + (bad && one_in(16) ? 1 + rn(3U * g->size) : 1));
    if (one_in(8))
        a->ring[g->size] = (uint16_t)rnd64();       /* used_event */
    a->flags = one_in(8) ? VRING_AVAIL_F_NO_INTERRUPT : 0;
    a->idx = g->ai;
    return 1;
}

static void notify(int dev, int q, int n, int bad)
{
    struct dev *d = &devs[dev];

    for (int i = 0; i < n; i++)
        if (!post(dev, q, bad && one_in(2)))
            break;
    cur = q < d->nvq ? &d->q[q] : NULL;
    racy = bad && one_in(2);
    if (racy) {
        storm = !(skip & SK_STORM) && one_in(256);
        refill = storm ? 2L * WORK_MAX : (long)rn(4U * d->qmax);
    }
    wr(d, VIRTIO_MMIO_QUEUE_NOTIFY, bad && one_in(16) ? (uint32_t)rnd64() : (uint32_t)q);
    racy = 0;
}

/* ---- the generator's steps ------------------------------------------ */

/* Where the guest puts ring `role` (desc, avail, used) of queue q. */
static uint64_t ring_gpa(struct dev *d, int q, int role, uint64_t span)
{
    uint64_t own = home(d, q) + ((uint64_t)role << 12), a;

    switch (rn(8)) {
    case 0: a = (skip & SK_OVERLAP) && role != 2 ? own : GMEM - span; break;  /* RAM's last bytes */
    case 1: a = own + 1 + rn(15); break;
    case 2: a = one_in(2) ? GMEM - span + 2 : rnd64(); break;
    default: a = (skip & SK_OVERLAP) ? own : home(d, q) + (rn(3) << 12); break;
    }
    return (skip & SK_ALIGN) ? a & ~15ULL : a;
}

static void reg_step(int dev)
{
    struct dev *d = &devs[dev];
    int q = (int)(one_in(16) ? rn(4) : rn((uint32_t)d->nvq));
    uint16_t size = q < d->nvq ? d->q[q].size : 1;

    switch (rn(13)) {
    case 0: wr(d, VIRTIO_MMIO_QUEUE_SEL, one_in(8) ? (uint32_t)rnd64() : (uint32_t)q); break;
    case 1: wr(d, VIRTIO_MMIO_QUEUE_NUM, one_in(4) ? (uint32_t)rnd64() & 0x3FF : 1U << rn(9)); break;
    case 2:
        what = "ring addresses";
        ring_at(d, q, ring_gpa(d, q, 0, 16U * size), ring_gpa(d, q, 1, 6 + 2U * size),
                ring_gpa(d, q, 2, 6 + 8U * size));
        break;
    case 3:
        wr(d, VIRTIO_MMIO_QUEUE_SEL, (uint32_t)q);
        if (q < d->nvq && in_gmem(d->q[q].avail, 0x1000) && one_in(2))
            memset(gmem + d->q[q].avail, 0, 6 + 2U * size);
        if (q < d->nvq && in_gmem(d->q[q].used, 0x1000) && one_in(2))
            memset(gmem + d->q[q].used, 0, 6 + 8U * size);
        wr(d, VIRTIO_MMIO_QUEUE_READY, (skip & SK_DISABLE) || !one_in(3) ? 1 : 0);
        break;
    case 4: wr(d, VIRTIO_MMIO_STATUS, one_in(4) ? (uint32_t)rnd64() & 0xFF : 1U << rn(8)); break;
    case 5:
        wr(d, VIRTIO_MMIO_DRIVER_FEATURES_SEL, rn(3));
        wr(d, VIRTIO_MMIO_DRIVER_FEATURES, one_in(4) ? (uint32_t)rnd64() :
           (uint32_t)(rn(2) << VIRTIO_RING_F_INDIRECT_DESC | rn(2) << VIRTIO_RING_F_EVENT_IDX | rn(4)));
        break;
    case 6: wr(d, VIRTIO_MMIO_INTERRUPT_ACK, (uint32_t)rnd64()); break;
    case 7: {                   /* configuration space, any width */
        static const int w[] = { 1, 2, 4, 8, 3 };
        uint32_t off = 0x100 + rn(0x100);
        int sz = w[rn(5)];

        what = "config";
        gaccess(d->ipa + off, sz, rn(2), rnd64());
        break;
    }
    case 8: gaccess(d->ipa + rn(0x200), 1 << rn(4), rn(2), rnd64()); break;
    case 9: bring_up(d, one_in(2) ? 0 : (uint32_t)(rn(2) << VIRTIO_RING_F_INDIRECT_DESC |
                                                 rn(2) << VIRTIO_RING_F_EVENT_IDX | rn(2)),
                     one_in(2) ? 0 : rn(7)); break;
    case 10:                    /* stop a live queue, resize it, maybe restart */
        if (skip & SK_DISABLE)
            break;
        what = "requeue";
        wr(d, VIRTIO_MMIO_QUEUE_SEL, (uint32_t)q);
        wr(d, VIRTIO_MMIO_QUEUE_READY, 0);
        wr(d, VIRTIO_MMIO_QUEUE_NUM, 1U << rn(9));
        if (one_in(2))
            wr(d, VIRTIO_MMIO_QUEUE_READY, 1);
        break;
    default: (void)rd(d, (uint32_t)rn(0x100) & ~3U); break;
    }
}

/* What the host does on its own: a completion, a packet, events, edges. */
static void host_step(int dev)
{
    struct dev *d = &devs[dev];
    uint8_t pkt[1600];
    struct input_event ev[4];

    cur = &d->q[0];
    racy = one_in(2);
    switch (dev) {
    case BLK:
    case BLK2:
        run_src(dev == BLK ? blkevfd : blk2evfd);
        break;
    case I2C:
        run_src(i2cevfd);
        break;
    case NET: {
        size_t n = 14 + rn(1500);
        memset(pkt, (int)rn(256), n);
        if (write(tap[1], pkt, n) > 0)
            run_src(tap[0]);
        while (read(tap[1], pkt, sizeof(pkt)) > 0)
            ;                   /* what the guest sent */
        break;
    }
    case INPUT:
        for (int i = 0; i < 4; i++)
            ev[i] = (struct input_event){ .type = (uint16_t)rn(EV_CNT), .code = (uint16_t)rnd64(),
                                          .value = (int32_t)rnd64() };
        if (write(inp[1], ev, sizeof(ev[0]) * (1 + rn(4))) > 0)
            run_src(inp[0]);
        while (read(inp[1], ev, sizeof(ev)) > 0)
            ;                   /* status events (LEDs) */
        break;
    case GPIO: {
        struct gpio_v2_line_event e = { .offset = rn(10), .id = GPIO_V2_LINE_EVENT_RISING_EDGE };
        cur = &d->q[1];
        if (write(gp[1], &e, sizeof(e)) == (ssize_t)sizeof(e))
            run_src(gp[0]);
        break;
    }
    default:
        break;
    }
    racy = 0;
}

static void rtc_step(void)
{
    struct hv_hsm_io_req r = { .type = HV_HSM_IO_TYPE_PORTIO, .dir = rn(2) ? HV_HSM_IO_DIR_WRITE :
                               HV_HSM_IO_DIR_READ, .addr = 0x70 + rn(2), .size = 1U << rn(3),
                               .value = rnd64() };

    what = "rtc";
    if (one_in(2))
        (void)emulate_inout(NULL, &r);
    else
        gaccess(PL031_IPA + (rn(0x1000) & ~3U), one_in(8) ? 2 : 4, rn(2), rnd64());
}

/* ---- after a reset, a known-good request is served -------------------- */

static struct vring_used *used(struct dev *d, int q) { return (struct vring_used *)(gmem + d->q[q].used); }

static void good(int dev, int q, const struct seg *s, int n)
{
    struct dev *d = &devs[dev];
    struct gq *g = &d->q[q];
    struct vring_desc *t = (struct vring_desc *)(gmem + g->desc);
    struct vring_avail *a = (struct vring_avail *)(gmem + g->avail);

    put(t, s, n, g->nd, (uint16_t)(g->size - 1));
    a->ring[g->ai % g->size] = (uint16_t)(g->nd % g->size);
    g->nd = (uint16_t)(g->nd + n);
    a->idx = ++g->ai;
    cur = g;
    wr(d, VIRTIO_MMIO_QUEUE_NOTIFY, (uint32_t)q);
}

static uint8_t *last(struct dev *d, int q, int back)
{
    struct gq *g = &d->q[q];
    struct vring_desc *t = (struct vring_desc *)(gmem + g->desc);

    return gmem + t[(uint16_t)(g->nd - back) % g->size].addr;
}

static int probe(int dev)
{
    struct dev *d = &devs[dev];
    const uint16_t W = VRING_DESC_F_WRITE;
    struct seg s[3];
    uint8_t pkt[128];

    bufp = BUF0;
    tame = 1;
    bring_up(d, 0, 0);
    if (rd(d, VIRTIO_MMIO_STATUS) != (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                                      VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK))
        return 0;
    switch (dev) {
    case RND:
        s[0] = SEG(16, W);
        good(dev, 0, s, 1);
        return used(d, 0)->idx == 1 && used(d, 0)->ring[0].len == 16;
    case CON:
        s[0] = SEG(4, 0);
        hdr(&s[0], "ping", 4);
        good(dev, 1, s, 1);
        s[0] = SEG(8, W);
        good(dev, 0, s, 1);
        return used(d, 1)->idx == 1 && used(d, 0)->idx == 1 && used(d, 0)->ring[0].len == 4 &&
               memcmp(last(d, 0, 1), "ping", 4) == 0;
    case BLK:
    case BLK2: {
        struct virtio_blk_outhdr h = { .type = VIRTIO_BLK_T_IN };
        s[0] = SEG(16, 0);
        hdr(&s[0], &h, sizeof(h));
        s[1] = SEG(512, W);
        s[2] = SEG(1, W);
        good(dev, 0, s, 3);
        run_src(dev == BLK ? blkevfd : blk2evfd);
        return used(d, 0)->idx == 1 && used(d, 0)->ring[0].len == 513 && *last(d, 0, 1) == 0;
    }
    case GPIO: {
        struct virtio_gpio_request r = { .type = VIRTIO_GPIO_MSG_GET_DIRECTION, .gpio = 0 };
        s[0] = SEG(8, 0);
        hdr(&s[0], &r, sizeof(r));
        s[1] = SEG(2, W);
        good(dev, 0, s, 2);
        return used(d, 0)->idx == 1 && used(d, 0)->ring[0].len == 2 &&
               *last(d, 0, 1) == VIRTIO_GPIO_STATUS_OK;
    }
    case I2C: {
        struct i2c_hdr h = { .addr = 0xA0 };
        s[0] = SEG(8, 0);
        hdr(&s[0], &h, sizeof(h));
        s[1] = SEG(4, 0);
        s[2] = SEG(1, W);
        for (int i = 0; i < 8; i++) {   /* the fake bus fails one in 8 */
            uint16_t before = used(d, 0)->idx;
            good(dev, 0, s, 3);
            /* a job from before the reset first: dropped, this one taken up */
            for (int k = 0; k < 2 && used(d, 0)->idx == before; k++)
                run_src(i2cevfd);
            if (used(d, 0)->idx == before + 1 && *last(d, 0, 1) == 0)
                return 1;
        }
        return 0;
    }
    case INPUT: {
        uint16_t e[4] = { EV_LED, LED_CAPSL, 1, 0 };
        s[0] = SEG(8, 0);
        hdr(&s[0], e, sizeof(e));
        good(dev, 1, s, 1);
        return used(d, 1)->idx == 1;
    }
    case NET:
        while (read(tap[1], pkt, sizeof(pkt)) > 0)
            ;
        s[0] = SEG(12, 0);
        s[1] = SEG(60, 0);
        memset(s[0].h, 0, 12);
        s[0].hlen = 12;
        good(dev, 1, s, 2);
        return used(d, 1)->idx == 1 && read(tap[1], pkt, sizeof(pkt)) == 72;    /* our header + 60 */
    }
    return 0;
}

static void checkpoint(void)
{
    for (int i = 0; i < NDEV; i++) {
        int ok;

        what = "probe";
        who = devs[i].name;
        ok = probe(i);
        tame = 0;
        if (!ok) {
            dprintf(logfd, "FAIL dmfuzz: %s does not serve a good request after a reset\n",
                    devs[i].name);
            where();
            tests_failed++;
        }
        tests_run++;
    }
}

static void init(void)
{
    static uint8_t gpio_allow[VIRTIO_GPIO_LINES], i2c_allow[VIRTIO_I2C_ADDRS];
    char path[32];
    int disk = memfd_create("dmfuzz-disk", MFD_CLOEXEC), rndfd = open("/dev/zero", O_RDONLY);
    struct virtio_where w = { .slot = -1 };

    TEST_ASSERT(disk >= 0 && rndfd >= 0 && ftruncate(disk, 128 * 512) == 0);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", disk);
    TEST_ASSERT(pipe2(gp, O_NONBLOCK) == 0);
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, inp) == 0);
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, tap) == 0);
    gpio_allow[0] = gpio_allow[1] = gpio_allow[2] = gpio_allow[5] = 1;
    i2c_allow[0x10] = i2c_allow[0x50] = 1;

    w.ipa = devs[RND].ipa, w.irq = 40;
    TEST_ASSERT(virtio_rnd_init(NULL, &w, rndfd) == 0);
    w.ipa = devs[CON].ipa, w.irq = 41;
    TEST_ASSERT(virtio_console_init(NULL, &w) == 0);
    w.ipa = devs[BLK].ipa, w.irq = 42;
    TEST_ASSERT(virtio_block_init(NULL, &w, path) == 0);
    blkevfd = src[nsrc - 1].fd;
    w.ipa = devs[GPIO].ipa, w.irq = 43;
    TEST_ASSERT(virtio_gpio_init(NULL, &w, CHIP, gpio_allow) == 0);
    w.ipa = devs[I2C].ipa, w.irq = 44;
    TEST_ASSERT(virtio_i2c_init(NULL, &w, I2CBUS, i2c_allow) == 0);
    i2cevfd = src[nsrc - 1].fd;
    w.ipa = devs[INPUT].ipa, w.irq = 45;
    TEST_ASSERT(virtio_input_init(NULL, &w, inp[0], "dmfuzz") == 0);
    w.ipa = devs[NET].ipa, w.irq = 46;
    TEST_ASSERT(virtio_net_init(&(struct vmctx){ .vmid = 2 }, &w, tap[0], -1) == 0);
    int disk2 = memfd_create("dmfuzz-disk2", MFD_CLOEXEC);
    TEST_ASSERT(disk2 >= 0 && ftruncate(disk2, 64 * 512) == 0);
    snprintf(path, sizeof(path), "/proc/self/fd/%d", disk2);
    w.ipa = devs[BLK2].ipa, w.irq = 47;
    TEST_ASSERT(virtio_block_init(NULL, &w, path) == 0);
    blk2evfd = src[nsrc - 1].fd;
    close(disk2);
    TEST_ASSERT(pl031_init(PL031_IPA) == 0);
    TEST_ASSERT(vrtc_init() == 0);
    close(disk);
}

int main(void)
{
    const char *e;
    uint64_t steps = 200000;

    setvbuf(stdout, NULL, _IONBF, 0);
    main_tid = pthread_self();
    seed = 0x5eed0001;
    if ((e = getenv("DMFUZZ_SEED")) != NULL)
        seed = strtoull(e, NULL, 0);
    if ((e = getenv("DMFUZZ_STEPS")) != NULL)
        steps = strtoull(e, NULL, 0);
    if ((e = getenv("DMFUZZ_SKIP")) != NULL)
        skip = (unsigned)strtoul(e, NULL, 0);
    rs = seed ? seed : 1;
    if (getenv("DMFUZZ_LOG") == NULL) {
        stderr = fopen("/dev/null", "w");
        TEST_ASSERT(stderr != NULL && freopen("/dev/null", "w", stdout) != NULL);
    }
    gmem = calloc(1, GMEM);
    TEST_ASSERT(gmem != NULL);
    __sanitizer_set_death_callback(where);
    signal(SIGALRM, watchdog);
    signal(SIGABRT, aborted);
    signal(SIGPIPE, SIG_IGN);
    init();
    checkpoint();
    for (step = 1; step <= steps && tests_failed == 0; step++) {
        int dev = (int)rn(NDEV), q = (int)rn((uint32_t)devs[dev].nvq);

        alarm(10);
        what = "registers";
        who = devs[dev].name;
        switch (rn(16)) {
        case 0: case 1: case 2: case 3: case 4: reg_step(dev); break;
        case 5: case 6: case 7: case 8: case 9: case 10:
            what = "notify";
            notify(dev, q, 1 + (int)rn(4), 1);
            break;
        case 11: case 12: what = "notify"; notify(dev, q, 1 + (int)rn(4), 0); break;
        case 13: case 14: what = "host"; host_step(dev); break;
        default: rtc_step(); break;
        }
        if (step % 4096 == 0)
            checkpoint();
    }
    alarm(0);
    checkpoint();
    dprintf(logfd, "dm_fuzz %s (seed 0x%llx, %llu steps, %d assertions)\n", tests_failed ? "FAIL" : "PASS",
           (unsigned long long)seed, (unsigned long long)(step - 1), tests_run);
    return tests_failed != 0;
}
