/* SPDX-License-Identifier: BSD-3-Clause */
/* Random guest input for the DM's PCI side, all in one process as the DM
 * runs it: the PCI core (configuration space, BAR sizing and moves,
 * decoding, MSI-X control and tables), virtio-pci (rnd and input: common,
 * ISR, device and notify windows), the xHCI controller (its registers,
 * DCBAA, contexts, command / event / transfer rings, ERST) with the
 * emulated tablet and a lent device on a fake usbfs, and ivshmem. A
 * fixed-seed generator plays the untrusted guest, mostly as a driver
 * would, so slots get enabled, endpoints run and the lent device has
 * control requests out; then it breaks things: TRBs rewritten, rings and
 * contexts at RAM's end, junk registers and BARs. The host side completes
 * URBs, sends tablet and input events, and runs dm.c's loop: one pass of
 * the ready sources before each guest access, as serve() does.
 * Expected: no sanitizer report; no access or pass does more than
 * WORK_MAX mappings, nor a pass more than one of usbfs's synchronous
 * calls; no URB usbfs would refuse; ivshmem's BAR2 is mapped where it
 * decodes, once, the VM paused; after a stop (xHCI R/S clear or HCRST, a
 * virtio status 0, the DM's guest reset) the host's events write no guest
 * memory; a reset gives the initial registers (and, from the DM's guest
 * reset, the initial configuration space); every so often a known-good
 * request is served on each device. The two directed cases first are
 * what the fuzz found, reduced: the DM's guest reset resets neither the
 * xHCI nor configuration space.
 * DMPCIFUZZ_SEED and DMPCIFUZZ_STEPS run the long version, DMPCIFUZZ_SKIP
 * masks a finding's input class (SK_*), DMPCIFUZZ_LOG keeps the DM's
 * messages. A failure prints the seed and the step; the end prints the
 * coverage counters. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <linux/input.h>
#include <linux/usbdevice_fs.h>
#include <linux/virtio_config.h>
#include <linux/virtio_pci.h>
#include <linux/virtio_ring.h>
#include <sanitizer/common_interface_defs.h>
#include "host_test.h"
#include "dm.h"
#include "ivshmem.h"
#include "mem.h"
#include "pci_core.h"
#include "usb_dev.h"
#include "virtio.h"
#include "virtio_input.h"
#include "virtio_pci.h"
#include "virtio_rnd.h"
#include "xhci.h"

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
#define FAIL(...) do { tests_failed++; dprintf(2, "FAIL dmpcifuzz: " __VA_ARGS__); \
                       dprintf(2, "\n"); where(); } while (0)

#define GMEM      0x100000U     /* guest RAM at GPA 0, on the heap */
#define WIN       0x10000000ULL /* the PCI window */
#define WIN_END   0x20000000ULL
#define WORK_MAX  (1U << 17)    /* mappings per access or pass */
#define SK_VMRESET  1U          /* the DM's guest reset */
#define SK_CFGRESET 2U          /* configuration space checked after it */

enum { S_RND = 1, S_INPUT, S_XHCI, S_SHM, NSLOT };
enum { Q_X = 1, Q_V = 2 };      /* whose host side a quiet window runs */

/* guest RAM: virtio rings and buffers, then the xHCI's */
#define VQH(d, q)  (0x4000ULL * (2 * (uint64_t)(d) + (uint64_t)(q)))
#define VBUF       0x10000ULL
#define CMDR       0x20000ULL   /* 64 TRBs */
#define ERST       0x20400ULL
#define EVT        0x20800ULL   /* NEV TRBs */
#define NEV        64U
#define DCBAA      0x20C00ULL
#define SLOTM(id)  (0x21000ULL + 0x1000ULL * (uint64_t)(id))   /* output ctx */
#define ICTX(id)   (SLOTM(id) + 0x400)
#define RING(id, k) (SLOTM(id) + 0x800 + 0x200ULL * (uint64_t)(k))  /* k: DCI 1, 3, 4 */
#define XBUF       0x30000ULL

static uint8_t *gmem, *shadow;
static uint64_t seed, rs, step;
static unsigned skip;
static const char *what = "init";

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

static void where(void)
{
    dprintf(2, "dmpcifuzz: seed 0x%llx step %llu at %s\n", (unsigned long long)seed,
            (unsigned long long)step, what);
}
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
    dprintf(2, "dmpcifuzz: watchdog: one step ran over 10 s\n");
    where();
    _exit(3);
}

/* what the generator reached */
static struct {
    unsigned long long slots, addressed, configured, ctl_ok[2], data_ok, urbs[3], landed, discarded,
                       sync, hcrst, vmreset, rnd_used, msis, bar_moves, maps, quiet, hse;
} cov;

/* ---- the DM's environment ------------------------------------------ */

static unsigned long work;

void *paddr_guest2host(struct vmctx *c, uint64_t gpa, size_t len)
{
    (void)c;
    work++;
    return in_gmem(gpa, len) ? gmem + gpa : NULL;
}

bool pci_msix_supported(void) { return true; }
uint32_t pci_intx_gsi(int slot, int pin) { return (uint32_t)(32 + slot + pin); }
int vm_set_mmio_window(struct vmctx *c, uint64_t base, uint64_t size) { (void)c; (void)base; (void)size; return 0; }
int vm_set_gsi_irq(struct vmctx *c, uint32_t gsi, uint32_t op) { (void)c; (void)gsi; (void)op; return 0; }
int vm_ioeventfd(struct vmctx *c, struct hv_hsm_ioeventfd *a) { (void)c; (void)a; return -ENOSYS; }
int vm_irqfd(struct vmctx *c, struct hv_hsm_irqfd *a) { (void)c; (void)a; return -ENOSYS; }
int vm_inject_msi(struct vmctx *c, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)c; (void)addr; (void)data; (void)devid;
    cov.msis++;
    return 0;
}

/* ivshmem's BAR2 in the VM: one mapping, edited only while paused once
 * the VM exists */
static int created, paused;
static uint64_t map_at;

int vm_pause_quiesced(struct vmctx *c)
{
    (void)c;
    if (paused)
        FAIL("paused while not running (paused, or reset)");
    paused = 1;
    return 0;
}
int vm_resume(struct vmctx *c)
{
    (void)c;
    if (!paused)
        FAIL("resumed unpaused");
    paused = 0;
    return 0;
}
int vm_map_memseg_vma(struct vmctx *c, size_t len, uint64_t gpa, void *vma)
{
    (void)c; (void)len; (void)vma;
    if (map_at != 0 || (created && !paused))
        FAIL("BAR2 mapped at 0x%llx over 0x%llx, paused %d", (unsigned long long)gpa,
             (unsigned long long)map_at, paused);
    map_at = gpa;
    cov.maps++;
    return 0;
}
int vm_unmap_memseg(struct vmctx *c, uint64_t gpa, size_t len)
{
    (void)c; (void)len;
    if (gpa != map_at || !paused)
        FAIL("BAR2 unmapped at 0x%llx, mapped 0x%llx", (unsigned long long)gpa, (unsigned long long)map_at);
    map_at = 0;
    return 0;
}

/* The keeper is not started: lent all the same. */
pid_t fork(void)
{
    errno = EAGAIN;
    return -1;
}

/* dm.c's sources; serve() runs the ready ones, a pass, before each
 * io_req. `who`: whose host side it is (Q_*). */
struct source { int fd, on, who; short ev; void (*cb)(void *); void *arg; };
static struct source src[16];
static int nsrc, later_fd = -1;

static void src_add(int fd, short ev, void (*cb)(void *), void *arg)
{
    if (nsrc == 16) {
        FAIL("too many sources");
        return;
    }
    src[nsrc++] = (struct source){ fd, 0, Q_X | Q_V, ev, cb, arg };
}
int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    if (later_fd < 0)
        later_fd = fd;          /* dm_later_init's, the first */
    src_add(fd, POLLIN, cb, arg);
    return 0;
}
int dm_add_fd_ev(int fd, short ev, void (*cb)(void *), void *arg)
{
    src_add(fd, ev, cb, arg);
    return 0;
}
void dm_enable_fd(int fd, int on)
{
    for (int i = 0; i < nsrc; i++)
        if (src[i].fd == fd)
            src[i].on = on;
}

/* ---- the fake usbfs: one device, on a temporary file --------------- */

/* configuration 1: interface 0 (EP 0x81 interrupt, 0x02 bulk, 0x83
 * isochronous), interface 1 in two alternate settings */
static const uint8_t pt_desc[] = {
    18, 1, 0x00, 0x02, 0, 0, 0, 64, 0x27, 0x06, 0x01, 0x00, 0, 0, 1, 2, 0, 1,
    9, 2, 55, 0, 2, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 3, 3, 0, 0, 0,
    7, 5, 0x81, 3, 8, 0, 10,
    7, 5, 0x02, 2, 0, 2, 0,
    7, 5, 0x83, 1, 8, 0, 1,
    9, 4, 1, 0, 0, 0xff, 0, 0, 0,
    9, 4, 1, 1, 0, 0xff, 0, 0, 0,
};
static ino_t pt_ino;
static int pt_fd = -1;
static struct usbdevfs_urb *fly[16], *done[16];
static int nfly, ndone;
static unsigned nsync;          /* usbfs's synchronous calls this pass */

static int is_pt(int fd)
{
    struct stat st;

    return pt_ino != 0 && fstat(fd, &st) == 0 && st.st_ino == pt_ino;
}

/* Whether usbfs takes URB u (Linux 6.12 proc_do_submiturb) and the DM
 * may give it: a control one's setup packet in its buffer, wLength of
 * room after it, not a request usbcore keeps state for; the others on
 * an endpoint of the configuration, of its type. */
static int urb_ok(const struct usbdevfs_urb *u)
{
    const uint8_t *s = u->buffer;

    if (u->buffer == NULL || u->buffer_length < 0)
        return 0;
    if (u->type == USBDEVFS_URB_TYPE_CONTROL)
        return (u->endpoint & 0x7f) == 0 && u->buffer_length >= 8 &&
               u->buffer_length >= 8 + (s[6] | s[7] << 8) &&
               !(s[0] == 0x00 && (s[1] == 5 || s[1] == 9)) && !(s[0] == 0x01 && s[1] == 11) &&
               !(s[0] == 0x02 && s[1] == 1 && s[2] == 0 && s[3] == 0 && (s[4] & 0xf) != 0);
    return (u->endpoint == 0x81 && u->type == USBDEVFS_URB_TYPE_INTERRUPT) ||
           (u->endpoint == 0x02 && u->type == USBDEVFS_URB_TYPE_BULK);
}

/* URB i in flight completes with `status`: an IN one moved some bytes,
 * all of them if `full`. */
static void urb_land(int i, int status, int full)
{
    struct usbdevfs_urb *u = fly[i];
    int ctl = u->type == USBDEVFS_URB_TYPE_CONTROL, at = ctl ? 8 : 0;
    int room = u->buffer_length - at, in = ctl ? (((uint8_t *)u->buffer)[0] & 0x80) != 0 :
                                              (u->endpoint & 0x80) != 0;
    int n = status == 0 || status == -ENOENT ? (full || one_in(2) ? room : (int)rn((uint32_t)room + 1)) : 0;

    if (in && n > 0)
        memset((uint8_t *)u->buffer + at, 0x5a, (size_t)n);
    u->actual_length = n;
    u->status = status;
    done[ndone++] = u;
    fly[i] = fly[--nfly];
    cov.landed++;
}

static int pt_ioctl(unsigned long req, void *p)
{
    struct usbdevfs_ctrltransfer *c = p;

    switch (req) {
    case USBDEVFS_GET_SPEED:
        return 5;               /* SuperSpeed: port 3 or 4 */
    case USBDEVFS_CONTROL:
        if (c->bRequestType == 0x80 && c->bRequest == 8) {     /* the lend's GET_CONFIGURATION */
            *(uint8_t *)c->data = 1;
            return 1;
        }
        FAIL("a synchronous control request %02x %02x", c->bRequestType, c->bRequest);
        errno = EPIPE;
        return -1;
    case USBDEVFS_DISCONNECT_CLAIM:
    case USBDEVFS_RELEASEINTERFACE:
        return 0;
    case USBDEVFS_IOCTL:
        return 1;               /* CONNECT: a driver bound */
    case USBDEVFS_SETINTERFACE:
    case USBDEVFS_CLEAR_HALT:
        nsync++;
        cov.sync++;
        if (one_in(8)) {
            errno = EPIPE;
            return -1;
        }
        return 0;
    case USBDEVFS_RESET:        /* a guest port reset: synchronous, no URB of the device left out */
        nsync++;
        cov.sync++;
        if (nfly > 0)
            FAIL("a device reset with %d URBs in flight", nfly);
        return 0;
    case USBDEVFS_SUBMITURB:
        for (int i = 0; i < nfly; i++)
            if (fly[i] == p)
                FAIL("a URB submitted while in flight");
        for (int i = 0; i < ndone; i++)
            if (done[i] == p)
                FAIL("a URB submitted before it was reaped");
        if (!urb_ok(p)) {
            FAIL("a URB usbfs refuses or must not get: type %u ep 0x%x",
                 ((struct usbdevfs_urb *)p)->type, ((struct usbdevfs_urb *)p)->endpoint);
            errno = EINVAL;
            return -1;
        }
        if (nfly == 8) {
            errno = ENOMEM;
            return -1;
        }
        fly[nfly++] = p;
        cov.urbs[((struct usbdevfs_urb *)p)->type == USBDEVFS_URB_TYPE_CONTROL ? 0 :
                 ((struct usbdevfs_urb *)p)->type == USBDEVFS_URB_TYPE_BULK ? 1 : 2]++;
        return 0;
    case USBDEVFS_DISCARDURB:
        for (int i = 0; i < nfly; i++)
            if (fly[i] == p) {
                urb_land(i, -ENOENT, 0);
                cov.discarded++;
                return 0;
            }
        errno = EINVAL;
        return -1;
    case USBDEVFS_REAPURBNDELAY:
        if (ndone == 0) {
            errno = EAGAIN;
            return -1;
        }
        *(void **)p = done[0];
        memmove(done, done + 1, sizeof(done[0]) * (size_t)--ndone);
        return 0;
    default:
        errno = ENOTTY;
        return -1;
    }
}

/* virtio-input's evdev and the tablet's: socket pairs */
static int inp[2] = { -1, -1 }, tab[2] = { -1, -1 };

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *p = NULL;

    va_start(ap, req);
    if (req != USBDEVFS_GET_SPEED && req != USBDEVFS_RESET)    /* the ones without an argument */
        p = va_arg(ap, void *);
    va_end(ap);
    if (is_pt(fd))
        return pt_ioctl(req, p);
    if (fd == inp[0]) {
        if (_IOC_DIR(req) & _IOC_READ)
            memset(p, 0, _IOC_SIZE(req));
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

/* ---- the loop ---------------------------------------------------------- */

static int ready(int i)
{
    struct pollfd pf = { src[i].fd, POLLIN, 0 };

    if (!src[i].on)
        return 0;
    if (src[i].ev == POLLOUT)
        return ndone > 0 && src[i].fd == pt_fd;
    return poll(&pf, 1, 0) == 1 && (pf.revents & POLLIN);
}

/* One pass of serve(): the ready sources of `who`, once each. Checks the
 * last pass with the io_req after it. */
static void pass_of(int who)
{
    if (nsync > 1)
        FAIL("%u synchronous usbfs calls in one pass", nsync);
    nsync = 0;
    work = 0;
    for (int i = 0; i < nsrc; i++)
        if ((src[i].who & who) && ready(i))
            src[i].cb(src[i].arg);
    if (work > WORK_MAX)
        FAIL("%lu mappings in one pass", work);
}
static void pass(void) { pass_of(Q_X | Q_V); }

/* ---- guest accesses -------------------------------------------------- */

static uint64_t gaccess(uint64_t addr, int size, int write, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = write ? HV_HSM_IO_DIR_WRITE : HV_HSM_IO_DIR_READ,
                               .addr = addr, .size = (uint32_t)size, .value = v };

    pass();
    work = 0;
    (void)emulate_mem(NULL, &r);
    if (work > WORK_MAX)
        FAIL("%lu mappings for one access", work);
    return r.value;
}

static uint32_t cfg(int slot, int off, int bytes, int write, uint32_t v)
{
    pass();
    (void)emulate_pci_cfgrw(NULL, 0, !write, 0, slot, 0, off, bytes, &v);
    return v;
}
static uint32_t cfgrd(int slot, int off) { return cfg(slot, off, 4, 0, 0); }

/* The BARs where the generator put them, their sizes, and where init had them. */
static uint64_t gbar[NSLOT][6], gsize[NSLOT][6], home[NSLOT][6];
static int is64[NSLOT][6], msixcap[NSLOT];
static struct pci_vdev *xdev, *shm;

static void bar_put(int s, int b, uint64_t a)
{
    cfg(s, PCIR_BAR(b), 4, 1, (uint32_t)a);
    if (is64[s][b])
        cfg(s, PCIR_BAR(b + 1), 4, 1, (uint32_t)(a >> 32));
    gbar[s][b] = a;
}
static uint64_t bar_get(int s, int b)
{
    return (cfgrd(s, PCIR_BAR(b)) & ~0xfULL) |
           (is64[s][b] ? (uint64_t)cfgrd(s, PCIR_BAR(b + 1)) << 32 : 0);
}

/* As Linux sizes a BAR: all ones, read, the old value back. */
static uint64_t bar_size(int s, int b)
{
    uint64_t m;

    cfg(s, PCIR_BAR(b), 4, 1, ~0U);
    m = cfgrd(s, PCIR_BAR(b)) & ~0xfULL;
    if (is64[s][b]) {
        cfg(s, PCIR_BAR(b + 1), 4, 1, ~0U);
        m |= (uint64_t)cfgrd(s, PCIR_BAR(b + 1)) << 32;
    } else {
        m |= 0xFFFFFFFF00000000ULL;
    }
    bar_put(s, b, gbar[s][b]);
    return ~m + 1;
}

/* ivshmem's BAR2 is mapped where it decodes, and nowhere else. */
static void shm_check(void)
{
    const struct pcibar *b = &shm->bar[2];
    uint64_t want = b->decoded ? b->addr : 0;

    if (map_at != want)
        FAIL("ivshmem BAR2 decodes at 0x%llx, mapped at 0x%llx", (unsigned long long)want,
             (unsigned long long)map_at);
}

/* MSI-X on as a driver turns it on: n vectors aimed and unmasked. */
static void msix_on(int s, int n)
{
    uint64_t t = gbar[s][s == S_XHCI ? 2 : 1];

    for (int i = 0; i < n; i++) {
        gaccess(t + 16U * (unsigned)i, 4, 1, 0x08020040);   /* a GITS_TRANSLATER-like address */
        gaccess(t + 16U * (unsigned)i + 4, 4, 1, 0);
        gaccess(t + 16U * (unsigned)i + 8, 4, 1, (uint64_t)i);
        gaccess(t + 16U * (unsigned)i + 12, 4, 1, 0);
    }
    cfg(s, msixcap[s] + 2, 2, 1, PCIM_MSIXCTRL_MSIX_ENABLE);
}

/* BARs home and decoding on, as firmware left them */
static void bars_home(void)
{
    for (int s = 1; s < NSLOT; s++) {
        cfg(s, PCIR_COMMAND, 2, 1, cfg(s, PCIR_COMMAND, 2, 0, 0) & ~PCIM_CMD_MEMEN);
        for (int b = 0; b < 6; b++)
            if (gsize[s][b] != 0)
                bar_put(s, b, home[s][b]);
        cfg(s, PCIR_COMMAND, 2, 1, PCIM_CMD_MEMEN);
    }
    shm_check();
}

/* ---- the xHCI, as its driver -------------------------------------------- */

struct trb { uint64_t p; uint32_t s, c; };
struct ring { uint64_t base; unsigned n, i, pcs; };
static struct ring cr, er[9][3];        /* the command ring; each slot's DCI 1, 3, 4 */
static struct { int on, port, state; } gs[9];   /* by slot ID; state 1 addressed, 2 configured */
static uint64_t evq;
static unsigned evc, xon;
static uint32_t xcode[9][32];           /* the last transfer event's code, by slot and DCI */
static uint64_t xbufp = XBUF, vbufp = VBUF;
static int tame;                /* known-good requests: no edge addresses */

static struct trb *T(uint64_t gpa) { return gpa + 16 <= GMEM ? (struct trb *)(gmem + gpa) : NULL; }
static uint32_t *C32(uint64_t gpa) { return (uint32_t *)(gmem + gpa); }
static uint64_t xb(void) { return gbar[S_XHCI][0]; }
static uint32_t xr(uint32_t off) { return (uint32_t)gaccess(xb() + off, 4, 0, 0); }
static void xw(uint32_t off, uint32_t v) { gaccess(xb() + off, 4, 1, v); }
static void xw64(uint32_t off, uint64_t v) { gaccess(xb() + off, 8, 1, v); }
static int dci_k(int dci) { return dci == 1 ? 0 : dci == 3 ? 1 : 2; }

static uint64_t buf_at(uint64_t *p, uint64_t lo, uint64_t hi, uint32_t len)
{
    uint64_t a;

    if (!tame && one_in(64)) {
        static const uint64_t edge[] = { GMEM - 1, GMEM - 8, GMEM, ~0ULL, 1ULL << 40 };
        return edge[rn(5)] - (one_in(2) ? len : 0);
    }
    if (len > hi - lo)
        return lo;
    if (*p + len > hi)
        *p = lo;
    a = *p;
    *p = (*p + len + 63) & ~63ULL;
    return a;
}

static void ring_init(struct ring *r, uint64_t base, unsigned n)
{
    *r = (struct ring){ base, n, 0, 1 };
    memset(gmem + base, 0, 16U * n);
}

/* A TRB on ring r, its cycle bit last; at the end a Link back (TC). */
static uint64_t push(struct ring *r, uint64_t p, uint32_t s, uint32_t c)
{
    uint64_t at = r->base + 16ULL * r->i;
    struct trb *t = T(at);

    t->p = p;
    t->s = s;
    t->c = (c & ~1U) | r->pcs;
    if (++r->i == r->n - 1) {
        t = T(r->base + 16ULL * r->i);
        t->p = r->base;
        t->s = 0;
        t->c = 6U << 10 | 2U | (c & 1U << 4) | r->pcs;
        r->i = 0;
        r->pcs ^= 1;
    }
    return at;
}

/* The event ring up to what the controller wrote, ERDP moved past it:
 * the completion code of the command at `cmd` (0: none), *slot its slot. */
static unsigned events(uint64_t cmd, unsigned *slot)
{
    unsigned code = 0;

    for (unsigned k = 0; k < NEV; k++) {
        struct trb *e = T(evq);
        unsigned type = (e->c >> 10) & 0x3f, id = e->c >> 24, dci = (e->c >> 16) & 0x1f;

        if ((e->c & 1) != evc)
            break;
        if (type == 33 && e->p == cmd) {
            code = e->s >> 24;
            if (slot != NULL)
                *slot = id;
        }
        if (type == 32 && id >= 1 && id <= 8) {
            xcode[id][dci] = e->s >> 24;
            if (xcode[id][dci] == 1 || xcode[id][dci] == 13) {
                if (dci == 1)
                    cov.ctl_ok[gs[id].port == 4]++;
                else
                    cov.data_ok++;
            }
        }
        evq += 16;
        if (evq == EVT + 16ULL * NEV) {
            evq = EVT;
            evc ^= 1;
        }
    }
    xw64(0x1038, evq | 8);      /* EHB cleared */
    return code;
}

static unsigned command(unsigned type, uint32_t ctl, uint64_t p, unsigned *slot)
{
    uint64_t at = push(&cr, p, 0, type << 10 | ctl);

    xw(0x2000, 0);              /* DB0 */
    return events(at, slot);
}

/* Reset, program the rings as Linux does, run with interrupts on. */
static void xstart(void)
{
    what = "xhci start";
    xw(0x20, 2);
    memset(gmem + CMDR, 0, XBUF - CMDR);
    memset(gs, 0, sizeof(gs));
    xw(0x58, 8);
    ring_init(&cr, CMDR, 64);
    xw64(0x38, CMDR | 1);
    *(uint64_t *)(gmem + ERST) = EVT;
    *(uint64_t *)(gmem + ERST + 8) = NEV;
    xw(0x1028, 1);
    xw64(0x1030, ERST);
    evq = EVT;
    evc = 1;
    xw64(0x1038, EVT);
    xw64(0x50, DCBAA);
    xw(0x1020, 2);
    xw(0x1024, 160);            /* IMOD: Linux's 40 us */
    msix_on(S_XHCI, 1);
    xw(0x20, 5);
    xon = 1;
}

/* Port reset, Enable Slot, Address Device: the slot ID, or 0. */
static unsigned enumerate(int port)
{
    unsigned id = 0;
    uint32_t *ic;

    what = "xhci enumerate";
    xw(0x420 + 16U * (unsigned)(port - 1), 0x200 | 0x10);
    events(0, NULL);
    if (command(9, 0, 0, &id) != 1 || id < 1 || id > 8)
        return 0;
    cov.slots++;
    gs[id].on = 1;
    gs[id].port = port;
    memset(gmem + SLOTM(id), 0, 0x800);
    for (int k = 0; k < 3; k++)
        ring_init(&er[id][k], RING(id, k), 32);
    *(uint64_t *)(gmem + DCBAA + 8ULL * id) = SLOTM(id);
    ic = C32(ICTX(id));
    ic[1] = 3;
    ic[8] = 1U << 27;                           /* slot: one context entry */
    ic[9] = (uint32_t)port << 16;               /* its root port */
    ic[17] = 4U << 3 | 64U << 16;               /* EP0: control, 64 bytes */
    ic[18] = (uint32_t)RING(id, 0) | 1;
    ic[19] = 0;
    if (command(11, id << 24, ICTX(id), NULL) != 1)
        return id;
    gs[id].state = 1;
    cov.addressed++;
    return id;
}

/* Configure Endpoint: EP 0x81 (DCI 3) and EP 0x02 (DCI 4). */
static void configure(unsigned id)
{
    uint32_t *ic = C32(ICTX(id));

    what = "xhci configure";
    memset(ic, 0, 33 * 32);
    ic[1] = 1 | 1U << 3 | 1U << 4;
    ic[8] = 4U << 27;
    ic[9] = (uint32_t)gs[id].port << 16;
    for (int k = 1; k < 3; k++) {
        uint32_t *e = C32(ICTX(id) + 32ULL * (k == 1 ? 4 : 5));

        ring_init(&er[id][k], RING(id, k), 32);
        e[1] = (k == 1 ? 7U : 2U) << 3 | 512U << 16;
        e[2] = (uint32_t)RING(id, k) | 1;
    }
    if (command(12, id << 24, ICTX(id), NULL) == 1) {
        gs[id].state = 2;
        cov.configured++;
    }
}

static void doorbell(unsigned id, unsigned dci) { xw(0x2000 + 4 * id, dci); }

/* A control TD on slot id's EP0: Setup, a Data stage of len, Status;
 * its doorbell rung by the caller. */
static uint64_t ctl_push(unsigned id, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len)
{
    struct ring *r = &er[id][0];
    uint64_t setup = rt | (uint64_t)req << 8 | (uint64_t)val << 16 | (uint64_t)idx << 32 |
                     (uint64_t)len << 48, buf = 0;
    int in = (rt & 0x80) != 0;

    push(r, setup, 8, 2U << 10 | 1U << 6 | (len ? (in ? 3U : 2U) << 16 : 0));
    if (len) {
        buf = buf_at(&xbufp, XBUF, GMEM, len);
        if (!in && in_gmem(buf, len))
            memset(gmem + buf, 0xa5, len);
        push(r, buf, len, 3U << 10 | (in ? 1U << 16 : 0) | (one_in(2) ? 1U << 2 : 0));
    }
    push(r, 0, 0, 4U << 10 | 1U << 5 | (len && in ? 0 : 1U << 16));
    return buf;
}

static uint64_t ctl_td(unsigned id, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len)
{
    uint64_t buf = ctl_push(id, rt, req, val, idx, len);

    doorbell(id, 1);
    return buf;
}

static const struct { uint8_t rt, req; uint16_t val, idx, len; } reqs[] = {
    { 0x80, 6, 0x100, 0, 18 }, { 0x80, 6, 0x200, 0, 9 }, { 0x80, 6, 0x200, 0, 255 },
    { 0x80, 6, 0x300, 0, 4 }, { 0x80, 0, 0, 0, 2 }, { 0x80, 8, 0, 0, 1 },
    { 0x00, 9, 1, 0, 0 }, { 0x01, 11, 1, 1, 0 }, { 0x01, 11, 0, 1, 0 },
    { 0x02, 1, 0, 0x81, 0 }, { 0x02, 1, 0, 0x02, 0 }, { 0x21, 0x0a, 0, 0, 0 },
    { 0xa1, 1, 0x100, 0, 6 }, { 0xc0, 0x33, 0, 0, 64 }, { 0x40, 0x34, 1, 2, 16 },
    { 0x81, 6, 0x2200, 0, 74 },
};

/* A Normal TD of 1-3 TRBs on slot id's DCI 3 (IN) or 4 (OUT). */
static void data_td(unsigned id, unsigned dci)
{
    struct ring *r = &er[id][dci_k((int)dci)];
    int n = 1 + (int)rn(3);

    for (int i = 0; i < n; i++) {
        uint32_t len = one_in(16) ? rn(0x20000) : 1 + rn(1024);
        uint64_t a = buf_at(&xbufp, XBUF, GMEM, len);

        push(r, a, len, 1U << 10 | (i + 1 < n ? 1U << 4 : 1U << 5) | (one_in(4) ? 1U << 2 : 0));
    }
    doorbell(id, dci);
}

/* the slot an endpoint step works on: an enabled one, mostly the lent device's */
static unsigned pick(int state)
{
    unsigned first = 0;

    for (unsigned id = 1; id <= 8; id++)
        if (gs[id].on && gs[id].state >= state) {
            if (gs[id].port == 4 && !one_in(4))
                return id;
            if (first == 0 || one_in(2))
                first = id;
        }
    return first;
}

static void xhci_step(void)
{
    unsigned id = pick(1), dci = one_in(2) ? 3 : 4;
    uint32_t v;

    if (!xon || one_in(128)) {
        xstart();
        return;
    }
    switch (rn(23)) {
    case 0: case 1: {
        int port = one_in(8) ? 1 + (int)rn(4) : one_in(3) ? 1 : 4;
        unsigned n = enumerate(port);
        if (n != 0 && gs[n].state == 1 && !one_in(4))
            configure(n);
        break;
    }
    case 2:
        if (id != 0)
            configure(id);
        break;
    case 3: case 4: case 5: case 6: case 7:
        what = "xhci control";
        if (id != 0) {
            unsigned k = rn(sizeof(reqs) / sizeof(reqs[0]));
            if (one_in(16))
                ctl_td(id, (uint8_t)rnd64(), (uint8_t)rnd64(), (uint16_t)rnd64(), (uint16_t)rnd64(),
                       (uint16_t)rn(600));
            else
                ctl_td(id, reqs[k].rt, reqs[k].req, reqs[k].val, reqs[k].idx, reqs[k].len);
        }
        break;
    case 8: case 9: case 10:
        what = "xhci data";
        id = pick(2);
        if (id != 0)
            data_td(id, dci);
        break;
    case 11:
        what = "xhci doorbell";
        if (one_in(4))
            gaccess(xb() + 0x2000 + 4 * rn(12), 4, 1, rnd64());
        else if (id != 0)
            doorbell(id, one_in(4) ? rn(32) : one_in(2) ? 1 : dci);
        break;
    case 12: {                  /* Stop, Reset (as Linux, then Set TR Deq), Set TR Deq */
        what = "xhci endpoint command";
        unsigned d = one_in(3) ? 1 : dci;
        struct ring *r;
        if (id == 0)
            break;
        r = &er[id][dci_k((int)d)];
        switch (rn(4)) {
        case 0: command(15, id << 24 | d << 16, 0, NULL); break;
        case 1:
            command(14, id << 24 | d << 16, 0, NULL);
            command(16, id << 24 | d << 16, (r->base + 16ULL * r->i) | r->pcs, NULL);
            break;
        case 2: command(16, id << 24 | d << 16, one_in(2) ? rnd64() : r->base | r->pcs, NULL); break;
        default:
            command(15, id << 24 | d << 16, 0, NULL);
            command(16, id << 24 | d << 16, (r->base + 16ULL * r->i) | r->pcs, NULL);
            break;
        }
        break;
    }
    case 13:
        what = "xhci slot command";
        switch (rn(6)) {
        case 0:
            if (id != 0 && command(10, id << 24, 0, NULL) == 1)
                gs[id].on = 0;
            break;
        case 1:
            if (id != 0 && command(17, id << 24, 0, NULL) == 1)
                gs[id].state = 1;
            break;
        case 2: command(13, id << 24, one_in(2) ? ICTX(id) : rnd64(), NULL); break;
        case 3: command(23, 0, 0, NULL); break;
        case 4: command(rn(64), (uint32_t)rnd64() & ~0xfc01U, rnd64(), NULL); break;
        default: command(one_in(2) ? 11 : 12, (uint32_t)rn(10) << 24 | (one_in(2) ? 1U << 9 : 0),
                         one_in(2) ? GMEM - 32 * rn(40) : rnd64(), NULL); break;
        }
        break;
    case 14:
        events(0, NULL);
        break;
    case 15: {                  /* a TRB rewritten, maybe under a request out */
        what = "xhci trb";
        struct ring *r = id != 0 ? &er[id][rn(3)] : &cr;
        struct trb *t = T(r->base + 16ULL * rn(r->n));
        switch (rn(6)) {
        case 0: t->c ^= 1; break;
        case 5:                 /* a Link to itself where the ring goes on */
            t = T(r->base + 16ULL * r->i);
            t->p = r->base + 16ULL * r->i;
            t->c = 6U << 10 | r->pcs;
            break;
        case 1: t->c = (t->c & ~(0x3fU << 10)) | rn(64) << 10; break;
        case 2: t->p = rnd64(); break;
        case 3: t->s = (uint32_t)rnd64(); break;
        default: t->c = (t->c & 1) | 6U << 10 | (one_in(2) ? 2U : 0); t->p = r->base; break;
        }
        if (one_in(2) && id != 0)
            doorbell(id, rn(5));
        break;
    }
    case 16:
        what = "xhci register";
        v = (uint32_t)rnd64();
        gaccess(xb() + (one_in(2) ? rn(0x60) : one_in(2) ? 0x1000 + rn(0x40) : rn(0x10000)),
                1 << rn(4), 1, one_in(4) ? v : v & 0xffff);
        if (one_in(8))
            xon = 0;            /* the driver's view lost: start again */
        break;
    case 17:
        gaccess(xb() + rn(0x10000), 1 << rn(4), 0, 0);
        break;
    case 18:                    /* structures at RAM's end, or out of it */
        what = "xhci pointers";
        switch (rn(4)) {
        case 0: if (id != 0) *(uint64_t *)(gmem + DCBAA + 8ULL * id) = GMEM - 32 * rn(40); break;
        case 1: *(uint64_t *)(gmem + ERST) = one_in(2) ? GMEM - 64 * rn(4) : rnd64(); xw64(0x1030, ERST); break;
        case 2: *(uint64_t *)(gmem + ERST + 8) = rn(5000); xw64(0x1030, ERST); break;
        default: xw64(0x38, (one_in(2) ? GMEM - 16 * rn(4) : rnd64()) | 1); break;
        }
        xon = !one_in(2);
        break;
    case 19:
        what = "xhci port";
        xw(0x420 + 16 * rn(4), (uint32_t)rnd64() & (one_in(2) ? 0xfe0002f2U : ~0U));
        break;
    case 21:                    /* usbfs's own calls, several on one doorbell */
        what = "xhci sync burst";
        if (id != 0) {
            for (int k = 0, n = 2 + (int)rn(3); k < n; k++)
                ctl_push(id, one_in(2) ? 0x01 : 0x02, one_in(2) ? 11 : 1, 0,
                         one_in(2) ? 1 : 0x81, 0);
            doorbell(id, 1);
        }
        break;
    case 20:                    /* the event ring left full: the controller halts */
        if (one_in(4)) {
            for (int k = 0; k < 70 && id != 0; k++)
                ctl_td(id, 0x80, 6, 0x100, 0, 18);
            xon = 0;
        }
        break;
    default:
        if (one_in(16) && (xr(0x24) & 4)) {
            cov.hse++;
            xon = 0;
        }
        break;
    }
}

/* ---- virtio-pci ---------------------------------------------------------- */

struct vq { uint64_t desc, avail, used; uint16_t size, nd, ai, seen; int on; };
static struct vdev { int slot, nvq; uint16_t qmax; struct vq q[2]; } vd[2] = {
    { S_RND, 1, 0, { { 0 } } }, { S_INPUT, 2, 0, { { 0 } } },
};

static uint64_t vb(struct vdev *d) { return gbar[d->slot][VIRTIO_PCI_BAR]; }
static uint64_t cr_(struct vdev *d, unsigned off, int size) { return gaccess(vb(d) + off, size, 0, 0); }
static void cw(struct vdev *d, unsigned off, int size, uint64_t v) { gaccess(vb(d) + off, size, 1, v); }

static void vq_up(struct vdev *d, int q, uint16_t size)
{
    struct vq *g = &d->q[q];
    uint64_t h = VQH(d - vd, q);

    *g = (struct vq){ h, h + 0x1000, h + 0x2000, size, 0, 0, 0, 0 };
    memset(gmem + h, 0, 0x4000);
    cw(d, VIRTIO_PCI_COMMON_Q_SELECT, 2, (uint64_t)q);
    cw(d, VIRTIO_PCI_COMMON_Q_SIZE, 2, size);
    cw(d, VIRTIO_PCI_COMMON_Q_DESCLO, 4, (uint32_t)g->desc);
    cw(d, VIRTIO_PCI_COMMON_Q_DESCHI, 4, 0);
    cw(d, VIRTIO_PCI_COMMON_Q_AVAILLO, 4, (uint32_t)g->avail);
    cw(d, VIRTIO_PCI_COMMON_Q_AVAILHI, 4, 0);
    cw(d, VIRTIO_PCI_COMMON_Q_USEDLO, 4, (uint32_t)g->used);
    cw(d, VIRTIO_PCI_COMMON_Q_USEDHI, 4, 0);
    cw(d, VIRTIO_PCI_COMMON_Q_MSIX, 2, one_in(8) ? rnd64() : (uint64_t)(q + 1));
    cw(d, VIRTIO_PCI_COMMON_Q_ENABLE, 2, 1);
    g->on = cr_(d, VIRTIO_PCI_COMMON_Q_ENABLE, 2) == 1;
}

static void bring_up(struct vdev *d, uint16_t size)
{
    cw(d, VIRTIO_PCI_COMMON_STATUS, 1, 0);
    cw(d, VIRTIO_PCI_COMMON_STATUS, 1, 3);
    cw(d, VIRTIO_PCI_COMMON_GFSELECT, 4, 1);
    cw(d, VIRTIO_PCI_COMMON_GF, 4, 1);          /* VERSION_1 */
    cw(d, VIRTIO_PCI_COMMON_STATUS, 1, 0xb);
    if (!one_in(4))
        msix_on(d->slot, d->nvq + 1);
    cw(d, VIRTIO_PCI_COMMON_MSIX, 2, 0);
    for (int q = 0; q < d->nvq; q++)
        vq_up(d, q, size);
    cw(d, VIRTIO_PCI_COMMON_STATUS, 1, 0xf);
}

/* n chains of one buffer on queue q: writable but on the input's status
 * queue; the index published, the doorbell rung. */
static void vpost(struct vdev *d, int q, int n)
{
    struct vq *g = &d->q[q];
    struct vring_desc *t = (struct vring_desc *)(gmem + g->desc);
    struct vring_avail *a = (struct vring_avail *)(gmem + g->avail);
    int sts = d->slot == S_INPUT && q == 1;

    if (!g->on || g->size == 0)
        return;
    for (int i = 0; i < n; i++) {
        uint32_t len = one_in(32) ? (uint32_t)rnd64() : sts || d->slot == S_INPUT ? 8 : 1 + rn(256);
        uint16_t k = (uint16_t)(g->nd++ % g->size);

        t[k] = (struct vring_desc){ .addr = buf_at(&vbufp, VBUF, CMDR, len), .len = len,
                                    .flags = (uint16_t)(sts ? 0 : VRING_DESC_F_WRITE) };
        if (one_in(32))
            t[k].flags |= (uint16_t)(1U << rn(3)), t[k].next = (uint16_t)rn(g->size + 2);
        if (sts && in_gmem(t[k].addr, 8)) {
            uint16_t e[4] = { EV_LED, (uint16_t)rn(16), (uint16_t)rn(2), 0 };
            memcpy(gmem + t[k].addr, e, 8);
        }
        a->ring[g->ai++ % g->size] = k;
    }
    a->idx = one_in(64) ? (uint16_t)rnd64() : g->ai;
    cw(d, VIRTIO_PCI_CAP_NOTIFY + 4U * (unsigned)q, 2, (uint64_t)q);
    if (d->slot == S_RND) {
        uint16_t u = ((struct vring_used *)(gmem + g->used))->idx;
        cov.rnd_used += (uint16_t)(u - g->seen);
        g->seen = u;
    }
}

/* the common configuration as a reset leaves it, by device */
static uint64_t vinit[2][16];
static void vstate(struct vdev *d, uint64_t *s)
{
    int n = 0;

    s[n++] = cr_(d, VIRTIO_PCI_COMMON_STATUS, 1);
    s[n++] = cr_(d, VIRTIO_PCI_COMMON_DFSELECT, 4);
    s[n++] = cr_(d, VIRTIO_PCI_COMMON_GFSELECT, 4);
    s[n++] = cr_(d, VIRTIO_PCI_COMMON_GF, 4);
    s[n++] = cr_(d, VIRTIO_PCI_COMMON_MSIX, 2);
    s[n++] = cr_(d, VIRTIO_PCI_CAP_ISR, 1);
    for (int q = 0; q < d->nvq; q++) {
        cw(d, VIRTIO_PCI_COMMON_Q_SELECT, 2, (uint64_t)q);
        s[n++] = cr_(d, VIRTIO_PCI_COMMON_Q_SIZE, 2);
        s[n++] = cr_(d, VIRTIO_PCI_COMMON_Q_MSIX, 2);
        s[n++] = cr_(d, VIRTIO_PCI_COMMON_Q_ENABLE, 2);
    }
    cw(d, VIRTIO_PCI_COMMON_Q_SELECT, 2, 0);
    s[n++] = cr_(d, VIRTIO_PCI_COMMON_Q_SELECT, 2);
}
static void vcheck(struct vdev *d)
{
    uint64_t s[16] = { 0 };

    vstate(d, s);
    for (int i = 0; i < 16; i++)
        if (s[i] != vinit[d - vd][i]) {
            FAIL("virtio slot %d: common field %d is 0x%llx after a reset, 0x%llx at init", d->slot,
                 i, (unsigned long long)s[i], (unsigned long long)vinit[d - vd][i]);
            break;
        }
}

static void quiet(int who, const char *why);

static void virtio_step(void)
{
    struct vdev *d = &vd[rn(2)];
    int q = (int)rn((uint32_t)d->nvq);

    what = d->slot == S_RND ? "virtio rnd" : "virtio input";
    if (d->q[0].on == 0 && !one_in(4)) {
        bring_up(d, (uint16_t)(d->qmax >> rn(3)));
        return;
    }
    switch (rn(12)) {
    case 0: case 1: case 2: case 3: vpost(d, q, 1 + (int)rn(4)); break;
    case 4: {                   /* a common field, any width */
        static const int w[] = { 1, 2, 4, 8 };
        cw(d, rn(0x40), w[rn(4)], one_in(2) ? rnd64() : rn(4));
        break;
    }
    case 5: cr_(d, rn(0x40), 1 << rn(3)); break;
    case 6: cr_(d, VIRTIO_PCI_CAP_DEVICE + rn(0x100), 1 << rn(3)); break;
    case 7: cw(d, VIRTIO_PCI_CAP_DEVICE + rn(0x100), 1 << rn(3), rnd64()); break;
    case 8: cr_(d, VIRTIO_PCI_CAP_ISR + (one_in(4) ? rn(8) : 0), 1); break;
    case 9: cw(d, VIRTIO_PCI_CAP_NOTIFY + rn(0x40), 2, rnd64()); break;
    case 10:                    /* the guest resets it: initial, and silent */
        what = "virtio reset";
        bars_home();
        cw(d, VIRTIO_PCI_COMMON_STATUS, 1, 0);
        d->q[0].on = d->q[1].on = 0;
        vcheck(d);
        if (d->slot == S_INPUT)     /* rnd's host side is synchronous */
            quiet(Q_V, "a virtio status 0");
        break;
    default: bring_up(d, (uint16_t)(one_in(4) ? rnd64() : (uint64_t)(d->qmax >> rn(3)))); break;
    }
}

/* ---- the PCI core and ivshmem ------------------------------------------ */

static const int bars_of[NSLOT][3] = {
    [S_RND] = { 1, 4, -1 }, [S_INPUT] = { 1, 4, -1 }, [S_XHCI] = { 0, 2, -1 }, [S_SHM] = { 0, 1, 2 },
};

static void pci_step(void)
{
    int s = 1 + (int)rn(NSLOT - 1), b = bars_of[s][rn(one_in(3) && s == S_SHM ? 3 : 2)];

    what = "pci config";
    if (b < 0)
        b = 0;
    switch (rn(10)) {
    case 0: cfg((int)rn(NSLOT + 1), (int)rn(0x110), 1 << rn(3), 0, 0); break;
    case 1: {                   /* any write, then the generator's view as the guest reads it */
        int off = one_in(2) ? (int)rn(0x40) : (int)rn(0x100), w = 1 << rn(3);
        cfg(s, off & ~(w - 1), w, 1, (uint32_t)rnd64());
        for (int k = 0; k < 6; k++)
            if (gsize[s][k] != 0)
                gbar[s][k] = bar_get(s, k);
        break;
    }
    case 2: (void)bar_size(s, b); break;
    case 3: case 4: {           /* a move in the window, mostly as Linux, low then high */
        uint64_t a = WIN + gsize[s][b] * rn((uint32_t)(0x1000000 / gsize[s][b]));
        bar_put(s, b, one_in(4) ? home[s][b] : a);
        cov.bar_moves++;
        break;
    }
    case 5: cfg(s, PCIR_COMMAND, 2, 1, (uint32_t)(PCIM_CMD_MEMEN ^ (one_in(2) ? 0 : PCIM_CMD_MEMEN)) |
                (one_in(2) ? PCIM_CMD_INTxDIS : 0)); break;
    case 6:                     /* MSI-X Enable and Function Mask */
        cfg(s, msixcap[s] + 2, 2, 1, (uint32_t)rn(4) << 14);
        break;
    case 7: case 8: {           /* the MSI-X table: unmask, aim, past it, the PBA */
        int mb = s == S_XHCI ? 2 : 1;
        uint32_t off = one_in(8) ? rn(0x1000) : 16 * rn(9) + 4 * rn(4);
        gaccess(gbar[s][mb] + off, one_in(8) ? 1 << rn(4) : 4, 1,
                (off & 15) == 12 ? rn(2) : rnd64());
        break;
    }
    default: cfg(s, PCIR_COMMAND, 2, 1, PCIM_CMD_MEMEN); break;
    }
    shm_check();
}

static void shm_step(void)
{
    what = "ivshmem";
    switch (rn(4)) {
    case 0: gaccess(gbar[S_SHM][0] + 0xc, 4, 1, one_in(4) ? rnd64() : rn(3)); break;   /* doorbell */
    case 1: gaccess(gbar[S_SHM][0] + rn(0x100), 1 << rn(4), rn(2), rnd64()); break;
    case 2: gaccess(gbar[S_SHM][2] + rn(0x1000), 1 << rn(4), rn(2), rnd64()); break;
    default: gaccess(gbar[S_SHM][1] + rn(0x1000), 4, rn(2), rnd64()); break;
    }
}

/* ---- the host side ---------------------------------------------------- */

static void tablet_event(void)
{
    struct input_event e[3] = {
        { .type = EV_ABS, .code = ABS_X, .value = (int32_t)rn(0x8000) },
        { .type = EV_KEY, .code = BTN_LEFT, .value = (int32_t)rn(2) },
        { .type = EV_SYN, .code = SYN_REPORT },
    };

    (void)!write(tab[1], e, sizeof(e));
}

static void input_event(void)
{
    struct input_event e[4];
    char drain[256];

    for (int i = 0; i < 4; i++)
        e[i] = (struct input_event){ .type = (uint16_t)rn(EV_CNT), .code = (uint16_t)rnd64(),
                                     .value = (int32_t)rnd64() };
    (void)!write(inp[1], e, sizeof(e[0]) * (1 + rn(4)));
    while (read(inp[1], drain, sizeof(drain)) > 0)
        ;                       /* status events back to the evdev */
}

static void host_step(void)
{
    what = "host";
    switch (rn(6)) {
    case 0: case 1:
        if (nfly > 0) {
            static const int st[] = { 0, 0, 0, 0, 0, -EPIPE, -EPROTO, -EOVERFLOW };
            urb_land((int)rn((uint32_t)nfly), st[rn(8)], 0);
        }
        break;
    case 2: while (nfly > 0) urb_land(0, 0, 0); break;
    case 3: tablet_event(); break;
    case 4: input_event(); break;
    default: break;
    }
    for (int k = 0, n = 1 + (int)rn(3); k < n; k++)
        pass();
}

/* The guest stopped what `who` covers: its host side may finish what was
 * out, but writes nothing to guest memory. Settled first (the next-pass
 * source may hold a virtio queue served again: left out if it stays). */
static void quiet(int who, const char *why)
{
    int later = 1;

    for (int k = 0; k < 16; k++)
        pass();
    for (int i = 0; i < nsrc && later; i++)
        if (src[i].fd == later_fd && ready(i))
            later = 0;
    memcpy(shadow, gmem, GMEM);
    if (who & Q_X) {
        while (nfly > 0)
            urb_land(0, one_in(2) ? 0 : -EPIPE, 0);
        tablet_event();
    }
    if (who & Q_V)
        input_event();
    for (int i = 0; i < nsrc; i++)
        src[i].who = src[i].fd == pt_fd || src[i].fd == tab[0] ? Q_X :
                     src[i].fd == inp[0] ? Q_V : later ? Q_X | Q_V : 0;
    for (int k = 0; k < 4; k++)
        pass_of(who);
    for (int i = 0; i < nsrc; i++)
        src[i].who = Q_X | Q_V;
    cov.quiet++;
    for (uint32_t a = 0; a < GMEM; a++)
        if (gmem[a] != shadow[a]) {
            FAIL("guest memory at 0x%x written after %s", a, why);
            break;
        }
}

/* ---- resets ------------------------------------------------------------- */

/* launch.c's GUEST_RESET path: what resets the DM's devices there, the
 * VM paused and then reset (CREATED, not running). */
static void vm_reset_devices(void)
{
    paused = 1;
    virtio_reset_all();
    pci_reset_all();
    paused = 0;
}

static const uint16_t xregs[] = { 0x20, 0x24, 0x38, 0x50, 0x54, 0x58, 0x1020, 0x1024, 0x1028,
                                  0x1030, 0x1034, 0x1038, 0x103c, 0x420, 0x430, 0x440, 0x450 };
static uint32_t xinit[sizeof(xregs) / sizeof(xregs[0])];
static uint32_t cfg0[NSLOT][64], msix0[NSLOT];

static int xcheck(const char *why)
{
    for (unsigned i = 0; i < sizeof(xregs) / sizeof(xregs[0]); i++)
        if (xr(xregs[i]) != xinit[i]) {
            FAIL("xHCI register 0x%x is 0x%x after %s, 0x%x at init", xregs[i], xr(xregs[i]), why,
                 xinit[i]);
            return 0;
        }
    return 1;
}

/* configuration space and the first MSI-X vector's mask as at init */
static void cfg_snap(uint32_t c[NSLOT][64], uint32_t *m)
{
    for (int s = 1; s < NSLOT; s++) {
        for (int i = 0; i < 64; i++)
            c[s][i] = cfgrd(s, 4 * i);
        m[s] = (uint32_t)gaccess(home[s][s == S_XHCI ? 2 : 1] + 12, 4, 0, 0);
    }
}
static int cfg_same(void)
{
    static uint32_t c[NSLOT][64], m[NSLOT];

    cfg_snap(c, m);
    for (int s = 1; s < NSLOT; s++) {
        for (int i = 0; i < 64; i++)
            if (c[s][i] != cfg0[s][i]) {
                dprintf(2, "dmpcifuzz: slot %d config 0x%x is 0x%x after the guest reset, 0x%x at init\n",
                        s, 4 * i, c[s][i], cfg0[s][i]);
                return 0;
            }
        if (m[s] != msix0[s]) {
            dprintf(2, "dmpcifuzz: slot %d MSI-X vector 0 control is 0x%x after the guest reset\n", s, m[s]);
            return 0;
        }
    }
    return 1;
}

static void vm_reset_step(void)
{
    what = "vm reset";
    cov.vmreset++;
    vm_reset_devices();
    if (!(skip & SK_CFGRESET) && !cfg_same())
        FAIL("configuration space not as at init after the DM's guest reset");
    bars_home();                /* the firmware's, booting again */
    quiet(Q_X | Q_V, "the DM's guest reset");
    (void)xcheck("the DM's guest reset");
    vcheck(&vd[0]);
    vcheck(&vd[1]);
    xon = 0;
    vd[0].q[0].on = vd[1].q[0].on = vd[1].q[1].on = 0;
}

static void reset_step(void)
{
    bars_home();                /* the registers where the driver has them */
    switch (rn(4)) {
    case 0:                     /* the guest's HCRST */
        what = "xhci reset";
        cov.hcrst++;
        xw(0x20, 2);
        xon = 0;
        (void)xcheck("HCRST");
        quiet(Q_X, "HCRST");
        break;
    case 1:                     /* R/S clear: halted, then on again */
        what = "xhci stop";
        xw(0x20, 0);
        quiet(Q_X, "R/S clear");
        xw(0x20, 5);
        break;
    default:
        if (!(skip & SK_VMRESET) && one_in(4))
            vm_reset_step();
        break;
    }
}

/* ---- known-good requests ---------------------------------------------- */

/* 0, or the stage that failed */
static int xprobe(void)
{
    unsigned t, p;
    uint64_t b;

    xstart();
    t = enumerate(1);
    if (t == 0 || gs[t].state != 1)
        return 1;
    b = ctl_td(t, 0x80, 6, 0x100, 0, 18);
    events(0, NULL);
    if (xcode[t][1] != 1 || gmem[b] != 18)
        return 2;
    p = enumerate(4);
    if (p == 0 || gs[p].state != 1)
        return 3;
    xcode[p][1] = 0;
    b = ctl_td(p, 0x80, 6, 0x100, 0, 18);
    for (int k = 0; k < nfly; k++)
        if (fly[k]->type == USBDEVFS_URB_TYPE_CONTROL)
            urb_land(k, 0, 1);
    pass();
    events(0, NULL);
    return xcode[p][1] == 1 && gmem[b] == 0x5a ? 0 : 4;
}

static int vprobe(void)
{
    struct vdev *d = &vd[0];
    struct vring_used *u;

    bring_up(d, 16);
    if (!d->q[0].on)
        return 0;
    u = (struct vring_used *)(gmem + d->q[0].used);
    vbufp = VBUF;
    struct vring_desc *t = (struct vring_desc *)(gmem + d->q[0].desc);
    struct vring_avail *a = (struct vring_avail *)(gmem + d->q[0].avail);
    t[0] = (struct vring_desc){ .addr = VBUF, .len = 16, .flags = VRING_DESC_F_WRITE };
    a->ring[0] = 0;
    a->idx = 1;
    d->q[0].nd = d->q[0].ai = 1;
    cw(d, VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    return u->idx == 1 && u->ring[0].len == 16;
}

static void checkpoint(void)
{
    what = "probe";
    tame = 1;
    bars_home();
    int st = xprobe();

    if (st != 0)
        FAIL("the xHCI does not serve a good request after a reset (stage %d, USBSTS 0x%x)", st, xr(0x24));
    if (!vprobe())
        FAIL("virtio-rnd does not serve a good request after a reset");
    tests_run += 2;
    tame = 0;
}

/* ---- directed: the findings ------------------------------------------- */

/* The DM's guest reset leaves the xHCI running on the old guest's rings:
 * the lent device's answer and the tablet's report land in the new guest's
 * memory, and the controller reads as it was left. `landed`: usbfs
 * finished the request before the reset, not yet reaped -- the reset's
 * cancel reaps it, and must end no TD either. After it the new guest
 * enumerates both again and the lent device answers. */
static void reset_xhci_case(int landed)
{
    unsigned t, p;

    what = "directed: xhci across the guest reset";
    tame = 1;                                   /* good addresses only */
    xstart();
    t = enumerate(1);
    configure(t);
    p = enumerate(4);
    data_td(t, 3);                              /* the tablet NAKs: nothing to report */
    ctl_td(p, 0x80, 6, 0x100, 0, 18);           /* out on usbfs */
    events(0, NULL);
    what = "directed: xhci across the guest reset";
    TEST_ASSERT(nfly == 1);
    if (landed && nfly == 1)
        urb_land(0, 0, 1);
    memcpy(shadow, gmem, GMEM);
    vm_reset_devices();
    TEST_ASSERT(xr(0x20) == 0 && xr(0x24) == 1);        /* halted, as reset */
    TEST_ASSERT(memcmp(shadow, gmem, GMEM) == 0);       /* nor by the reset itself */
    while (nfly > 0)
        urb_land(0, 0, 0);
    tablet_event();
    for (int k = 0; k < 4; k++)
        pass();
    TEST_ASSERT(memcmp(shadow, gmem, GMEM) == 0);       /* nothing written to the new guest */
    bars_home();
    TEST_ASSERT(xprobe() == 0);                         /* still lent, and answering */
    tame = 0;
    xon = 0;
}

/* The DM's guest reset leaves configuration space as the old guest left
 * it: a BAR it moved, the decoding it turned off, MSI-X on. */
static void reset_cfg_case(void)
{
    what = "directed: configuration space across the guest reset";
    bar_put(S_RND, 4, home[S_RND][4] + 0x100000);
    cfg(S_SHM, PCIR_COMMAND, 2, 1, 0);
    cfg(S_XHCI, msixcap[S_XHCI] + 2, 2, 1, PCIM_MSIXCTRL_MSIX_ENABLE);
    gaccess(home[S_XHCI][2] + 12, 4, 1, 0);     /* vector 0 unmasked */
    vm_reset_devices();
    TEST_ASSERT(cfg_same());
    TEST_ASSERT(shm->bar[2].decoded && map_at == home[S_SHM][2]);    /* BAR2 home, mapped */
    bars_home();
    cfg(S_XHCI, msixcap[S_XHCI] + 2, 2, 1, 0);
}

/* ---- set-up ------------------------------------------------------------- */

static void init(void)
{
    static struct virtio_where w;
    struct usb_dev *tu, *pu;
    struct stat st;
    char opts[64], pt_path[32], shm_name[48];
    int fd, rndfd = open("/dev/zero", O_RDONLY);

    TEST_ASSERT(dm_later_init() == 0);          /* as main.c: before any device */
    init_pci(NULL, WIN, WIN_END);
    virtio_pci_use_msix(1);
    TEST_ASSERT(rndfd >= 0);
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, inp) == 0);
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, tab) == 0);
    w.slot = S_RND;
    TEST_ASSERT(virtio_rnd_init(NULL, &w, rndfd) == 0);
    w.slot = S_INPUT;
    TEST_ASSERT(virtio_input_init(NULL, &w, inp[0], "dmpcifuzz") == 0);
    TEST_ASSERT(pci_emul_add(NULL, S_XHCI, &pci_ops_xhci, NULL, &xdev) == 0);
    snprintf(shm_name, sizeof(shm_name), "/dmpcifuzz-%d", (int)getpid());
    shm_unlink(shm_name);
    snprintf(opts, sizeof(opts), "%s,0x1000", shm_name + 1);
    TEST_ASSERT(pci_emul_add(NULL, S_SHM, &pci_ops_ivshmem, opts, &shm) == 0);
    shm_unlink(shm_name);       /* mapped: the name is not needed, nor left after a crash */
    pci_vm_created(NULL);
    created = 1;
    /* the tablet on port 1, the lent device on port 4 */
    TEST_ASSERT((tu = usb_tablet_new(tab[0])) != NULL && xhci_attach(xdev, 1, tu) == 0);
    strcpy(pt_path, "/tmp/dmpcifuzz-XXXXXX");
    fd = mkstemp(pt_path);
    TEST_ASSERT(fd >= 0 && write(fd, pt_desc, sizeof(pt_desc)) == (ssize_t)sizeof(pt_desc) &&
                fstat(fd, &st) == 0);
    close(fd);
    pt_ino = st.st_ino;
    TEST_ASSERT((pu = usb_pt_new(pt_path)) != NULL && xhci_attach(xdev, 4, pu) == 0);
    unlink(pt_path);            /* open: its inode stays the device's */
    for (int i = 0; i < nsrc; i++)
        if (src[i].ev == POLLOUT)
            pt_fd = src[i].fd;
    /* the BARs as firmware left them, sized as Linux does */
    for (int s = 1; s < NSLOT; s++) {
        for (int b = 0; b < 6; b++) {
            uint32_t lo = cfgrd(s, PCIR_BAR(b));

            if (lo == 0 || (b > 0 && is64[s][b - 1]))
                continue;
            is64[s][b] = (lo & PCIM_BAR_MEM_64) != 0;
            home[s][b] = gbar[s][b] = bar_get(s, b);
            gsize[s][b] = bar_size(s, b);
        }
        for (int c = cfg(s, PCIR_CAP_PTR, 1, 0, 0); c != 0; c = cfg(s, c + 1, 1, 0, 0))
            if (cfg(s, c, 1, 0, 0) == PCIY_MSIX)
                msixcap[s] = c;
        TEST_ASSERT(msixcap[s] != 0);
    }
    TEST_ASSERT(gsize[S_RND][4] == VIRTIO_PCI_BAR_SIZE && gsize[S_XHCI][0] == 0x10000 &&
                gsize[S_SHM][2] == 0x1000 && is64[S_SHM][2]);
    shm_check();
    for (unsigned i = 0; i < sizeof(xregs) / sizeof(xregs[0]); i++)
        xinit[i] = xr(xregs[i]);
    for (int i = 0; i < 2; i++) {
        cw(&vd[i], VIRTIO_PCI_COMMON_Q_SELECT, 2, 0);
        vd[i].qmax = (uint16_t)cr_(&vd[i], VIRTIO_PCI_COMMON_Q_SIZE, 2);
        vstate(&vd[i], vinit[i]);
    }
    cfg_snap(cfg0, msix0);
}

int main(void)
{
    const char *e;
    uint64_t steps = 30000, fails;

    setvbuf(stdout, NULL, _IONBF, 0);
    seed = 0x5eed0002;
    if ((e = getenv("DMPCIFUZZ_SEED")) != NULL)
        seed = strtoull(e, NULL, 0);
    if ((e = getenv("DMPCIFUZZ_STEPS")) != NULL)
        steps = strtoull(e, NULL, 0);
    if ((e = getenv("DMPCIFUZZ_SKIP")) != NULL)
        skip = (unsigned)strtoul(e, NULL, 0);
    rs = seed ? seed : 1;
    if (getenv("DMPCIFUZZ_LOG") == NULL) {
        stderr = fopen("/dev/null", "w");
        TEST_ASSERT(stderr != NULL && freopen("/dev/null", "w", stdout) != NULL);
    }
    gmem = calloc(1, GMEM);
    shadow = malloc(GMEM);
    TEST_ASSERT(gmem != NULL && shadow != NULL);
    __sanitizer_set_death_callback(where);
    signal(SIGALRM, watchdog);
    signal(SIGABRT, aborted);
    signal(SIGPIPE, SIG_IGN);
    init();
    reset_xhci_case(0);
    reset_xhci_case(1);
    reset_cfg_case();
    fails = (uint64_t)tests_failed;
    checkpoint();
    for (step = 1; step <= steps && (uint64_t)tests_failed == fails; step++) {
        alarm(10);
        switch (rn(16)) {
        case 0: case 1: case 2: case 3: case 4: case 5: case 6: xhci_step(); break;
        case 7: case 8: case 9: virtio_step(); break;
        case 10: case 11: pci_step(); break;
        case 12: shm_step(); break;
        case 13: case 14: host_step(); break;
        default: reset_step(); break;
        }
        if (step % 4096 == 0)
            checkpoint();
        else if (step % 512 == 0)
            bars_home();
    }
    alarm(0);
    if ((uint64_t)tests_failed == fails) {
        checkpoint();
        /* the generator reached the states it is for */
        TEST_ASSERT(cov.configured > 0 && cov.ctl_ok[0] > 0 && cov.ctl_ok[1] > 0 && cov.data_ok > 0);
        TEST_ASSERT(cov.urbs[0] > 0 && cov.urbs[1] > 0 && cov.urbs[2] > 0 && cov.sync > 1);
        TEST_ASSERT(cov.rnd_used > 0 && cov.msis > 0 && cov.bar_moves > 0 && cov.maps > 2);
        TEST_ASSERT(cov.hcrst > 0 && cov.quiet > 0 && ((skip & SK_VMRESET) || cov.vmreset > 0));
    }
    dprintf(2, "dmpcifuzz: slots %llu addressed %llu configured %llu control ok %llu/%llu data ok %llu "
            "urbs %llu/%llu/%llu landed %llu discarded %llu sync %llu hcrst %llu vm resets %llu "
            "rnd used %llu msi %llu bar moves %llu maps %llu quiet %llu hse %llu\n",
            cov.slots, cov.addressed, cov.configured, cov.ctl_ok[0], cov.ctl_ok[1], cov.data_ok,
            cov.urbs[0], cov.urbs[1], cov.urbs[2], cov.landed, cov.discarded, cov.sync, cov.hcrst,
            cov.vmreset, cov.rnd_used, cov.msis, cov.bar_moves, cov.maps, cov.quiet, cov.hse);
    dprintf(2, "dm_pci_fuzz %s (seed 0x%llx, %llu steps, %d assertions)\n", tests_failed ? "FAIL" : "PASS",
            (unsigned long long)seed, (unsigned long long)(step - 1), tests_run);
    return tests_failed != 0;
}
