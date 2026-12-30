/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtio-pci modern transport -- identity and capability
 * chain in configuration space, then the BAR's common / ISR / device /
 * notify structures driven through the MMIO table as forwarded guest
 * accesses arrive. Guest memory, the line and INTx routing are faked. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_pci.h>
#include "host_test.h"
#include "mem.h"
#include "virtio_pci.h"

int tests_run;
int tests_failed;

#define GMEM 0x4000U
static _Alignas(4096) uint8_t gmem[GMEM];

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    return gpa < GMEM && len <= GMEM - gpa ? gmem + gpa : NULL;
}

uint32_t pci_intx_gsi(int slot, int pin) { return 16U + (uint32_t)(slot + pin) % 4U; }

static struct { int n; uint32_t gsi, op; } line;
static struct { int n; uint64_t addr; uint32_t data, devid; } msi;

int vm_inject_msi(struct vmctx *ctx, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)ctx;
    msi.n++; msi.addr = addr; msi.data = data; msi.devid = devid;
    return 0;
}
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx;
    line.n++; line.gsi = gsi; line.op = op;
    return 0;
}
/* pci_vm_created's window call (vmmapi.c, not linked). */
int vm_set_mmio_window(struct vmctx *ctx, uint64_t base, uint64_t size)
{
    (void)ctx; (void)base; (void)size;
    return 0;
}

/* what the transport registers with the HSM and the DM loop. */
static struct hv_hsm_ioeventfd iofd[16];
static struct hv_hsm_irqfd last_irqfd;
static int niofd, irqfds_made, kick_fd = -1, kick_on;
static void (*kick_cb)(void *);
static void *kick_arg;

int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    a->vmid = ctx->vmid;
    if (niofd < 16)
        iofd[niofd] = *a;
    niofd++;
    return 0;
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    a->vmid = ctx->vmid;
    last_irqfd = *a;
    irqfds_made++;
    return 0;
}

int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    kick_fd = fd;
    kick_cb = cb;
    kick_arg = arg;
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    if (fd == kick_fd)
        kick_on = on;
}

/* The count an eventfd holds (0: none), read empty without blocking. */
static uint64_t take(int fd)
{
    uint64_t n = 0;

    (void)fcntl(fd, F_SETFL, O_NONBLOCK);
    return read(fd, &n, sizeof(n)) == (ssize_t)sizeof(n) ? n : 0;
}

static int qnotifies, resets, cfgreads, cfg_off, cfg_size;

static struct { struct virtio_base base; struct virtio_vq_info vq[2]; } dev;

static void b_reset(void *d) { resets++; virtio_reset_dev(d); }
/* drain: take every chain as a device loop does (vq_has_descs, then
 * vq_getchain, stopping on a refused one) and complete what it took. */
static int drain;
static void b_qnotify(void *d, struct virtio_vq_info *vq)
{
    struct iovec iov[2];
    uint16_t idx;
    int any = 0;

    qnotifies++;
    if (!drain) {
        vq_interrupt(d, vq);        /* as if a chain had completed */
        return;
    }
    while (vq_has_descs(vq) && vq_getchain(vq, &idx, iov, 2, NULL) > 0) {
        vq_relchain(vq, idx, 0);
        any = 1;
    }
    if (any)
        vq_endchains(vq, 0);
}
static int b_cfgread(void *d, int off, int size, uint32_t *v)
{
    (void)d;
    cfgreads++; cfg_off = off; cfg_size = size;
    *v = 0xAB;
    return 0;
}

static struct virtio_ops ops = { .name = "vptest", .nvq = 2, .cfgsize = 8, .reset = b_reset,
                                 .qnotify = b_qnotify, .cfgread = b_cfgread };

/* weak: until the core has it, the cases below fail rather than the link */
void virtio_needs_reset(struct virtio_base *base) __attribute__((weak));
static void needs_reset(struct virtio_base *b)
{
    TEST_ASSERT(virtio_needs_reset != NULL);
    if (virtio_needs_reset != NULL)
        virtio_needs_reset(b);
}

/* weak, as above: the DM's MSI-X switch (default off) */
void virtio_pci_use_msix(int on) __attribute__((weak));
static void use_msix(int on)
{
    TEST_ASSERT(virtio_pci_use_msix != NULL);
    if (virtio_pci_use_msix != NULL)
        virtio_pci_use_msix(on);
}

#define SLOT 1
static uint64_t bar;
static int cslot = SLOT;        /* the device cfg() and the BAR helpers reach */

static uint32_t cfg(int coff, int bytes)
{
    uint32_t v = 0;

    emulate_pci_cfgrw(NULL, 0, 1, 0, cslot, 0, coff, bytes, &v);
    return v;
}

static void cfg_wr(int coff, int bytes, uint32_t v)
{
    emulate_pci_cfgrw(NULL, 0, 0, 0, cslot, 0, coff, bytes, &v);
}

static uint64_t rd(uint64_t off, int size)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = bar + off, .size = size };

    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}

static void wr(uint64_t off, int size, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = bar + off, .size = size,
                               .value = v };

    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

#define C(f) (VIRTIO_PCI_CAP_COMMON + VIRTIO_PCI_COMMON_##f)

/* Linux's virtio_pci_find_capability walk: each type once, in BAR 4. */
static void config_space(void)
{
    int seen = 0, ptr = (int)cfg(PCIR_CAP_PTR, 1);
    static const uint32_t where[5] = { 0, VIRTIO_PCI_CAP_COMMON, VIRTIO_PCI_CAP_NOTIFY,
                                       VIRTIO_PCI_CAP_ISR, VIRTIO_PCI_CAP_DEVICE };

    TEST_ASSERT(cfg(PCIR_VENDOR, 4) == (0x1043U << 16 | 0x1AF4U));     /* 0x1040 + console */
    TEST_ASSERT(cfg(PCIR_REVID, 4) == 0x07800001U);    /* rev 1, communication / other */
    TEST_ASSERT(cfg(PCIR_SUBVEND_0, 4) == (0x1043U << 16 | 0x1AF4U));
    TEST_ASSERT(cfg(PCIR_STATUS, 2) & PCIM_STATUS_CAPPRESENT);
    TEST_ASSERT(cfg(PCIR_INTPIN, 1) == 1 && cfg(PCIR_INTLINE, 1) == 17);
    for (int n = 0; ptr != 0 && n < 8; n++, ptr = (int)cfg(ptr + 1, 1)) {
        int type = (int)cfg(ptr + 3, 1);

        TEST_ASSERT(cfg(ptr, 1) == PCIY_VENDOR && (ptr & 3) == 0 && type >= 1 && type <= 4);
        TEST_ASSERT(cfg(ptr + 4, 1) == VIRTIO_PCI_BAR && cfg(ptr + 8, 4) == where[type] &&
                    cfg(ptr + 12, 4) == VIRTIO_PCI_CAP_SIZE);
        TEST_ASSERT(cfg(ptr + 2, 1) == (type == VIRTIO_PCI_CAP_NOTIFY_CFG ? 20U : 16U));
        if (type == VIRTIO_PCI_CAP_NOTIFY_CFG)
            TEST_ASSERT(cfg(ptr + 16, 4) == VIRTIO_PCI_NOTIFY_MULT);
        seen |= 1 << type;
    }
    TEST_ASSERT(seen == 0x1E && ptr == 0);
    /* One 64-bit memory BAR, the first in the window, decoding on. */
    TEST_ASSERT((cfg(PCIR_BAR(4), 4) & 0xF) == PCIM_BAR_MEM_64);
    bar = (cfg(PCIR_BAR(4), 4) & ~0xFULL) | (uint64_t)cfg(PCIR_BAR(5), 4) << 32;
    TEST_ASSERT(bar == 0xC0000000ULL && (cfg(PCIR_COMMAND, 2) & PCIM_CMD_MEMEN));
}

static void common_cfg(void)
{
    const uint64_t v1 = 1ULL << VIRTIO_F_VERSION_1;

    TEST_ASSERT(rd(C(NUMQ), 2) == 2 && rd(C(MSIX), 2) == VIRTIO_MSI_NO_VECTOR);
    TEST_ASSERT(rd(C(CFGGENERATION), 1) == 0);
    wr(C(DFSELECT), 4, 0);
    TEST_ASSERT(rd(C(DF), 4) == 2);
    wr(C(DFSELECT), 4, 1);
    TEST_ASSERT(rd(C(DF), 4) == 1 && rd(C(DFSELECT), 4) == 1);
    wr(C(DFSELECT), 4, 2);
    TEST_ASSERT(rd(C(DF), 4) == 0);
    /* A field at the wrong width reads 0 and writes nothing. */
    TEST_ASSERT(rd(C(NUMQ), 4) == 0);
    wr(C(STATUS), 4, VIRTIO_CONFIG_S_ACKNOWLEDGE);
    TEST_ASSERT(rd(C(STATUS), 1) == 0);

    wr(C(STATUS), 1, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(C(GFSELECT), 4, 0);
    wr(C(GF), 4, 2);
    wr(C(GFSELECT), 4, 1);
    wr(C(GF), 4, 1);
    TEST_ASSERT(rd(C(GF), 4) == 1);
    wr(C(STATUS), 1, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                     VIRTIO_CONFIG_S_FEATURES_OK);
    TEST_ASSERT((rd(C(STATUS), 1) & VIRTIO_CONFIG_S_FEATURES_OK) && dev.base.negotiated_caps == (v1 | 2));

    /* Queue size: the backend's maximum, a smaller power of two; queue n
     * notifies at offset n; a queue that does not exist reads 0. */
    wr(C(Q_SELECT), 2, 1);
    TEST_ASSERT(rd(C(Q_SIZE), 2) == 8 && rd(C(Q_NOFF), 2) == 1);
    wr(C(Q_SELECT), 2, 5);
    TEST_ASSERT(rd(C(Q_SIZE), 2) == 0 && rd(C(Q_ENABLE), 2) == 0 && rd(C(Q_DESCLO), 4) == 0);
    /* Past the structure nothing aliases a field: 0x114 is not STATUS,
     * 0x404 not the device features. */
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_COMMON + 0x114, 1) == 0 && rd(VIRTIO_PCI_CAP_COMMON + 0x404, 4) == 0);
    wr(VIRTIO_PCI_CAP_COMMON + 0x114, 1, 0);
    TEST_ASSERT(resets == 0 && rd(C(STATUS), 1) != 0);
    wr(C(Q_SELECT), 2, 0);
    wr(C(Q_SIZE), 2, 16);
    wr(C(Q_SIZE), 2, 6);
    TEST_ASSERT(rd(C(Q_SIZE), 2) == 8);
    wr(C(Q_SIZE), 2, 4);
    TEST_ASSERT(rd(C(Q_SIZE), 2) == 4 && rd(C(Q_MSIX), 2) == VIRTIO_MSI_NO_VECTOR);
    /* Ring addresses as two dwords (Linux vp_iowrite64_twopart) or one
     * 8-byte store, which the PCI core splits. */
    wr(C(Q_DESCLO), 4, 0x1000);
    wr(C(Q_DESCHI), 4, 0);
    wr(C(Q_AVAILLO), 8, 0x2000);
    wr(C(Q_USEDLO), 4, 0x3000);
    wr(C(Q_USEDHI), 4, 0);
    TEST_ASSERT(rd(C(Q_DESCLO), 4) == 0x1000 && rd(C(Q_AVAILLO), 4) == 0x2000 &&
                rd(C(Q_AVAILHI), 4) == 0 && rd(C(Q_USEDLO), 4) == 0x3000);
    wr(C(Q_ENABLE), 2, 1);
    TEST_ASSERT(rd(C(Q_ENABLE), 2) == 1 && dev.vq[0].enabled && dev.vq[0].qsize == 4);
    /* A live queue keeps its size and rings; 0 does not turn it off. */
    wr(C(Q_SIZE), 2, 2);
    wr(C(Q_DESCLO), 4, 0x1800);
    wr(C(Q_ENABLE), 2, 0);
    TEST_ASSERT(dev.vq[0].qsize == 4 && dev.vq[0].desc_gpa == 0x1000 && dev.vq[0].enabled);
    /* Queue 1's rings are outside guest memory: it stays off. */
    wr(C(Q_SELECT), 2, 1);
    wr(C(Q_DESCLO), 4, 0x8000);
    wr(C(Q_ENABLE), 2, 1);
    TEST_ASSERT(rd(C(Q_ENABLE), 2) == 0);
}

static void notify_isr_device(void)
{
    int n0;

    /* Doorbells count once DRIVER_OK is set, on an enabled queue. */
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(qnotifies == 0 && line.n == 0);
    wr(C(STATUS), 1, rd(C(STATUS), 1) | VIRTIO_CONFIG_S_DRIVER_OK);
    wr(VIRTIO_PCI_CAP_NOTIFY + 1 * VIRTIO_PCI_NOTIFY_MULT, 2, 1);      /* queue 1: off */
    wr(VIRTIO_PCI_CAP_NOTIFY + 5 * VIRTIO_PCI_NOTIFY_MULT, 2, 5);      /* no such queue */
    TEST_ASSERT(qnotifies == 0);
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(qnotifies == 1 && line.n == 1 && line.gsi == 17 && line.op == HV_HSM_IRQLINE_HIGH);
    TEST_ASSERT(cfg(PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE);
    /* A second used buffer before the driver looks: still one level. */
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(qnotifies == 2 && line.n == 1);
    /* The ISR read returns and clears the cause and drops the line. */
    wr(VIRTIO_PCI_CAP_ISR, 1, 0xFF);                                    /* read-only */
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_ISR, 1) == VIRTIO_ISR_QUEUE);
    TEST_ASSERT(line.n == 2 && line.op == HV_HSM_IRQLINE_LOW && rd(VIRTIO_PCI_CAP_ISR, 1) == 0);
    TEST_ASSERT((cfg(PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0);
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_NOTIFY, 4) == 0);

    /* The device needs a reset (virtio 1.x 2.1.2): device_status reads
     * NEEDS_RESET and INTx goes up once (no MSI-X here); the driver
     * writing status back without the bit keeps it; the ISR read
     * returns the configuration change alone, clears it and lowers the
     * line. The reset below clears the status bit. */
    const uint32_t live = (uint32_t)rd(C(STATUS), 1);
    const int n1 = line.n;

    needs_reset(&dev.base);
    TEST_ASSERT(line.n == n1 + 1 && line.gsi == 17 && line.op == HV_HSM_IRQLINE_HIGH);
    TEST_ASSERT(cfg(PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE);
    TEST_ASSERT(rd(C(STATUS), 1) == (live | VIRTIO_CONFIG_S_NEEDS_RESET));
    wr(C(STATUS), 1, live);
    TEST_ASSERT(rd(C(STATUS), 1) == (live | VIRTIO_CONFIG_S_NEEDS_RESET));
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_ISR, 1) == VIRTIO_PCI_ISR_CONFIG);
    TEST_ASSERT(line.n == n1 + 2 && line.op == HV_HSM_IRQLINE_LOW && rd(VIRTIO_PCI_CAP_ISR, 1) == 0);

    /* Device configuration, bounded by the backend's size. */
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_DEVICE + 4, 4) == 0xAB && cfg_off == 4 && cfg_size == 4);
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_DEVICE + 6, 4) == 0 && rd(VIRTIO_PCI_CAP_DEVICE + 8, 1) == 0);
    TEST_ASSERT(cfgreads == 1);
    wr(VIRTIO_PCI_CAP_DEVICE, 4, 1);                                    /* no cfgwrite: dropped */

    /* Status 0 resets device and transport, and lowers a raised line. */
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(line.op == HV_HSM_IRQLINE_HIGH);
    wr(C(Q_SELECT), 2, 1);
    wr(C(STATUS), 1, 0);
    TEST_ASSERT(resets == 1 && rd(C(STATUS), 1) == 0 && rd(C(Q_SELECT), 2) == 0);
    TEST_ASSERT(rd(C(Q_SIZE), 2) == 8 && !dev.vq[0].enabled && line.op == HV_HSM_IRQLINE_LOW);
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_ISR, 1) == 0);

    /* a guest reset resets every attached device the same way. */
    wr(C(Q_SELECT), 2, 1);
    virtio_reset_all();
    TEST_ASSERT(resets == 2 && rd(C(Q_SELECT), 2) == 0);

    /* Before DRIVER_OK the bit is set but INTx stays down (2.1.2). */
    wr(C(STATUS), 1, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    n0 = line.n;
    needs_reset(&dev.base);
    TEST_ASSERT(line.n == n0 && (cfg(PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0);
    TEST_ASSERT(rd(C(STATUS), 1) == (VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                                     VIRTIO_CONFIG_S_NEEDS_RESET));
}

/* the transport's kick_fd hook; -2 where it has none */
static int pci_transport_kick(struct virtio_base *b, int q)
{
    return b->transport->kick_fd != NULL ? b->transport->kick_fd(b, q) : -2;
}

/* An ioeventfd call as the transport made it: queue 0's doorbell, 2 bytes
 * of value 0, at `addr`, assigned or dropped. */
static int doorbell(int i, uint64_t addr, int assign)
{
    return i < niofd && iofd[i].vmid == 2 && iofd[i].fd == kick_fd && iofd[i].len == 2 &&
           iofd[i].data == 0 && iofd[i].addr == addr &&
           iofd[i].flags == (HV_HSM_IOEVENTFD_FLAG_DATAMATCH |
                             (assign ? 0U : HV_HSM_IOEVENTFD_FLAG_DEASSIGN));
}

/* a device on eventfds -- its doorbell completes in the HSM
 * (an ioeventfd that follows the BAR) and its INTx goes HIGH through a
 * LEVEL irqfd; the ISR read still lowers it through SET_IRQLINE. */
static void eventfds(void)
{
    static struct vmctx ectx = { .fd = -1, .vmid = 2, .abi_minor = 5 };
    static struct { struct virtio_base base; struct virtio_vq_info vq[1]; } edev[2];
    static struct virtio_ops eops = { .name = "vpefd", .nvq = 1, .qnotify = b_qnotify };
    struct virtio_where ew = { .slot = 2, .eventfds = 1 };
    const uint64_t one = 1, v1 = 1ULL << VIRTIO_F_VERSION_1;
    unsigned long long io, kicks, irqs;
    uint64_t home;
    int q0, n0;

    for (int i = 0; i < 2; i++) {
        virtio_linkup(&edev[i].base, &eops, NULL, &ectx, edev[i].vq);
        edev[i].base.device_caps = v1;
        edev[i].vq[0].qsize = 8;
    }
    /* Below ABI 1.6: refused, nothing registered (the slot stays taken). */
    TEST_ASSERT(virtio_attach(&edev[0].base, VIRTIO_ID_RNG, &ew) == -ENOSYS);
    TEST_ASSERT(niofd == 0 && irqfds_made == 0 && kick_fd < 0);
    ectx.abi_minor = 6;
    ew.slot = 3;
    TEST_ASSERT(virtio_attach(&edev[1].base, VIRTIO_ID_RNG, &ew) == 0);
    cslot = 3;
    bar = (cfg(PCIR_BAR(4), 4) & ~0xFULL) | (uint64_t)cfg(PCIR_BAR(5), 4) << 32;
    home = bar;
    pci_vm_created(NULL);                       /* the bus as the guest's reset puts it back */
    /* The line's irqfd, LEVEL; queue 0's doorbell where the BAR is; the
     * DM loop watches the kick. */
    TEST_ASSERT(irqfds_made == 1 && last_irqfd.vmid == 2 && last_irqfd.virq == 19 &&
                last_irqfd.flags == HV_HSM_IRQFD_FLAG_LEVEL && last_irqfd.fd >= 0);
    TEST_ASSERT(niofd == 1 && doorbell(0, bar + VIRTIO_PCI_CAP_NOTIFY, 1));
    TEST_ASSERT(kick_fd >= 0 && kick_cb != NULL && kick_arg == &edev[1].vq[0] && kick_on == 1);
    /* vhost's kick (vhost_dev_kicks): queue 0's ioeventfd, the one the HSM
     * signals; none past the queues, none for a device off eventfds. */
    TEST_ASSERT(pci_transport_kick(&edev[1].base, 0) == kick_fd &&
                pci_transport_kick(&edev[1].base, 1) == -1 &&
                pci_transport_kick(&edev[1].base, -1) == -1 &&
                pci_transport_kick(&edev[0].base, 0) == -1 &&
                pci_transport_kick(&dev.base, 0) == -1);

    /* Before DRIVER_OK a kick is taken and dropped. */
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    q0 = qnotifies;
    kick_cb(kick_arg);
    TEST_ASSERT(qnotifies == q0 && take(kick_fd) == 0);
    kick_cb(kick_arg);                              /* nothing pending */
    TEST_ASSERT(qnotifies == q0);
    wr(C(STATUS), 1, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(C(GF), 4, 0);
    wr(C(GFSELECT), 4, 1);
    wr(C(GF), 4, 1);
    wr(C(STATUS), 1, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                     VIRTIO_CONFIG_S_FEATURES_OK);
    wr(C(Q_DESCLO), 4, 0x1000);
    wr(C(Q_AVAILLO), 4, 0x2000);
    wr(C(Q_USEDLO), 4, 0x3000);
    wr(C(Q_ENABLE), 2, 1);
    wr(C(STATUS), 1, rd(C(STATUS), 1) | VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(edev[1].vq[0].enabled && (rd(C(STATUS), 1) & VIRTIO_CONFIG_S_DRIVER_OK));

    /* Two signals, one qnotify; the used buffer raises the line through
     * the irqfd, not SET_IRQLINE; a second one before the ISR read does
     * nothing more. */
    n0 = line.n;
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(qnotifies == q0 + 1 && take(last_irqfd.fd) == 1 && line.n == n0);
    TEST_ASSERT(cfg(PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE);
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(qnotifies == q0 + 2 && take(last_irqfd.fd) == 0 && line.n == n0);
    /* The ISR read lowers it as before. */
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_ISR, 1) == VIRTIO_ISR_QUEUE);
    TEST_ASSERT(line.n == n0 + 1 && line.gsi == 19 && line.op == HV_HSM_IRQLINE_LOW);
    /* A doorbell that still came as an io_req works and is counted. */
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(qnotifies == q0 + 3 && take(last_irqfd.fd) == 1);
    (void)rd(VIRTIO_PCI_CAP_ISR, 1);

    /* The guest moves the BAR: dropped at the old address, then assigned
     * at the new one; the doorbell works there. */
    cfg_wr(PCIR_BAR(4), 4, 0xD0000000U);
    TEST_ASSERT(niofd == 3 && doorbell(1, bar + VIRTIO_PCI_CAP_NOTIFY, 0) &&
                doorbell(2, 0xD0000000ULL + VIRTIO_PCI_CAP_NOTIFY, 1));
    bar = 0xD0000000ULL;
    TEST_ASSERT(rd(C(Q_ENABLE), 2) == 1);
    /* Decoding off drops them, on puts them back. */
    cfg_wr(PCIR_COMMAND, 2, cfg(PCIR_COMMAND, 2) & ~PCIM_CMD_MEMEN);
    TEST_ASSERT(niofd == 4 && doorbell(3, bar + VIRTIO_PCI_CAP_NOTIFY, 0));
    cfg_wr(PCIR_COMMAND, 2, cfg(PCIR_COMMAND, 2) | PCIM_CMD_MEMEN);
    TEST_ASSERT(niofd == 5 && doorbell(4, bar + VIRTIO_PCI_CAP_NOTIFY, 1));
    /* Writing the same address again moves nothing. */
    cfg_wr(PCIR_BAR(4), 4, 0xD0000000U);
    TEST_ASSERT(niofd == 5);
    /* The guest's reset (pci_reset_all): dropped where the guest moved
     * it, assigned back at home, once each. */
    pci_reset_all();
    TEST_ASSERT(niofd == 7 && doorbell(5, bar + VIRTIO_PCI_CAP_NOTIFY, 0) &&
                doorbell(6, home + VIRTIO_PCI_CAP_NOTIFY, 1));
    bar = home;

    /* A reset keeps the registrations; a kick after it is dropped. */
    wr(C(STATUS), 1, 0);
    TEST_ASSERT(niofd == 7 && !edev[1].vq[0].enabled);
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(qnotifies == q0 + 3);

    /* One doorbell as an io_req; 1 + 2 + 1 + 1 signals taken, dropped
     * ones too; two irqfd writes. */
    virtio_pci_eventfd_counts(VIRTIO_ID_RNG, &io, &kicks, &irqs);
    TEST_ASSERT(io == 1 && kicks == 5 && irqs == 2);
    virtio_pci_eventfd_counts(VIRTIO_ID_NET, &io, &kicks, &irqs);   /* another device's */
    TEST_ASSERT(io == 0 && kicks == 0 && irqs == 0);

    /* vhost took the kick: the DM loop stops watching it. Decoding off and
     * on moves the doorbell, never watches the kick again. */
    dm_enable_fd(kick_fd, 0);
    cfg_wr(PCIR_COMMAND, 2, cfg(PCIR_COMMAND, 2) & ~PCIM_CMD_MEMEN);
    cfg_wr(PCIR_COMMAND, 2, cfg(PCIR_COMMAND, 2) | PCIM_CMD_MEMEN);
    TEST_ASSERT(kick_on == 0 && niofd == 9 && doorbell(7, bar + VIRTIO_PCI_CAP_NOTIFY, 0) &&
                doorbell(8, bar + VIRTIO_PCI_CAP_NOTIFY, 1));
    /* vhost's completion as the DM turns it into one (vhost_call): ISR
     * bit 0 and the LEVEL irqfd; the guest's ISR read lowers the line. */
    n0 = line.n;
    vq_interrupt(&edev[1].base, &edev[1].vq[0]);
    TEST_ASSERT(take(last_irqfd.fd) == 1 && line.n == n0);
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_ISR, 1) == VIRTIO_ISR_QUEUE && line.n == n0 + 1 &&
                line.op == HV_HSM_IRQLINE_LOW);
    dm_enable_fd(kick_fd, 1);

    /* DRIVER_OK takes effect only after FEATURES_OK was taken. With
     * FEATURES_OK refused (a feature the device did not offer) or never
     * set, Status does not read it back and neither a doorbell io_req nor
     * a kick reaches the backend; the full handshake after a reset serves. */
    const uint8_t ad = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER;
    q0 = qnotifies;
    for (int pass = 0; pass < 3; pass++) {      /* refused, never set, taken */
        wr(C(STATUS), 1, 0);
        wr(C(STATUS), 1, ad);
        wr(C(GFSELECT), 4, 0);
        wr(C(GF), 4, pass == 0 ? 2 : 0);
        wr(C(GFSELECT), 4, 1);
        wr(C(GF), 4, 1);
        if (pass != 1)
            wr(C(STATUS), 1, ad | VIRTIO_CONFIG_S_FEATURES_OK);
        wr(C(Q_DESCLO), 4, 0x1000);
        wr(C(Q_AVAILLO), 4, 0x2000);
        wr(C(Q_USEDLO), 4, 0x3000);
        wr(C(Q_ENABLE), 2, 1);
        wr(C(STATUS), 1, rd(C(STATUS), 1) | VIRTIO_CONFIG_S_DRIVER_OK);
        TEST_ASSERT(edev[1].vq[0].enabled);
        TEST_ASSERT(rd(C(STATUS), 1) == (pass == 2 ? (ad | VIRTIO_CONFIG_S_FEATURES_OK |
                                                      VIRTIO_CONFIG_S_DRIVER_OK) : ad));
        wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
        TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
        kick_cb(kick_arg);
        TEST_ASSERT(take(kick_fd) == 0 && qnotifies == q0 + (pass == 2 ? 2 : 0));
    }
    /* An accepted FEATURES_OK stays until a reset, as NEEDS_RESET does, and
     * the features it checked with it. A Status write without it keeps the
     * device live; driver features written after (an unoffered bit) are
     * ignored. A write that drops DRIVER_OK as well stops the notifies. */
    const uint8_t live = ad | VIRTIO_CONFIG_S_FEATURES_OK | VIRTIO_CONFIG_S_DRIVER_OK;
    wr(C(STATUS), 1, ad | VIRTIO_CONFIG_S_DRIVER_OK);
    TEST_ASSERT(rd(C(STATUS), 1) == live);
    wr(C(GFSELECT), 4, 0);
    wr(C(GF), 4, 2);
    TEST_ASSERT(edev[1].base.negotiated_caps == v1);
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(take(kick_fd) == 0 && qnotifies == q0 + 4);
    wr(C(STATUS), 1, ad);
    TEST_ASSERT(rd(C(STATUS), 1) == (ad | VIRTIO_CONFIG_S_FEATURES_OK));
    wr(C(GF), 4, 2);
    TEST_ASSERT(edev[1].base.negotiated_caps == v1);
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
    kick_cb(kick_arg);
    TEST_ASSERT(take(kick_fd) == 0 && qnotifies == q0 + 4);

    /* A chain the ring code refuses (its head past the 8-entry ring) puts
     * the device in NEEDS_RESET (2.1.2): Status reads it, the ISR the
     * configuration change, the line goes up once, and a good chain after
     * it is served neither by a doorbell io_req nor by a kick. After a
     * reset and a new handshake the good chain is served. */
    struct vring_desc *bd = (struct vring_desc *)(gmem + 0x1000);
    struct vring_avail *ba = (struct vring_avail *)(gmem + 0x2000);
    struct vring_used *bu = (struct vring_used *)(gmem + 0x3000);

    drain = 1;
    for (int pass = 0; pass < 2; pass++) {      /* a broken chain, then after the reset */
        memset(gmem + 0x1000, 0, 0x2100);
        wr(C(STATUS), 1, 0);
        wr(C(STATUS), 1, ad);
        wr(C(GFSELECT), 4, 0);
        wr(C(GF), 4, 0);
        wr(C(GFSELECT), 4, 1);
        wr(C(GF), 4, 1);
        wr(C(STATUS), 1, ad | VIRTIO_CONFIG_S_FEATURES_OK);
        wr(C(Q_DESCLO), 4, 0x1000);
        wr(C(Q_AVAILLO), 4, 0x2000);
        wr(C(Q_USEDLO), 4, 0x3000);
        wr(C(Q_ENABLE), 2, 1);
        wr(C(STATUS), 1, live);
        (void)take(last_irqfd.fd);
        bd[0] = (struct vring_desc){ .addr = 0x3800, .len = 8 };
        ba->ring[0] = pass == 0 ? 8 : 0;
        ba->idx = 1;
        wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
        if (pass == 1) {
            TEST_ASSERT(rd(C(STATUS), 1) == live && bu->idx == 1 && bu->ring[0].id == 0);
            break;
        }
        TEST_ASSERT(rd(C(STATUS), 1) == (live | VIRTIO_CONFIG_S_NEEDS_RESET));
        TEST_ASSERT(take(last_irqfd.fd) == 1);
        TEST_ASSERT(rd(VIRTIO_PCI_CAP_ISR, 1) == VIRTIO_ISR_CONFIG);
        ba->ring[1] = 0;
        ba->idx = 2;
        wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
        TEST_ASSERT(write(kick_fd, &one, sizeof(one)) == (ssize_t)sizeof(one));
        kick_cb(kick_arg);
        TEST_ASSERT(bu->idx == 0 && take(last_irqfd.fd) == 0 && rd(VIRTIO_PCI_CAP_ISR, 1) == 0);
    }
    drain = 0;
}

/* a 2-queue device on eventfds: vhost gets each queue's own ioeventfd,
 * the one registered at that queue's doorbell (NOTIFY + 4q, data q). */
static void kick_fds(void)
{
    static struct vmctx kctx = { .fd = -1, .vmid = 2, .abi_minor = 6 };
    static struct { struct virtio_base base; struct virtio_vq_info vq[2]; } kdev;
    static struct virtio_ops kops = { .name = "vpkick", .nvq = 2, .qnotify = b_qnotify };
    int n0 = niofd;

    virtio_linkup(&kdev.base, &kops, NULL, &kctx, kdev.vq);
    kdev.base.device_caps = 1ULL << VIRTIO_F_VERSION_1;
    kdev.vq[0].qsize = kdev.vq[1].qsize = 8;
    TEST_ASSERT(virtio_attach(&kdev.base, VIRTIO_ID_NET,
                              &(struct virtio_where){ .slot = 4, .eventfds = 1 }) == 0);
    TEST_ASSERT(niofd == n0 + 2 && iofd[n0].data == 0 && iofd[n0 + 1].data == 1 &&
                iofd[n0].fd != iofd[n0 + 1].fd);
    TEST_ASSERT(pci_transport_kick(&kdev.base, 0) == iofd[n0].fd &&
                pci_transport_kick(&kdev.base, 1) == iofd[n0 + 1].fd &&
                pci_transport_kick(&kdev.base, 2) == -1);
}

/* The MSI-X capability of the device on cslot: its offset, or 0. */
static int msix_cap(void)
{
    int ptr = (int)cfg(PCIR_CAP_PTR, 1);

    for (int n = 0; ptr != 0 && n < 8; n++, ptr = (int)cfg(ptr + 1, 1))
        if (cfg(ptr, 1) == PCIY_MSIX)
            return ptr;
    return 0;
}

/* an MSI-X table access at `off` in BAR 1 of the device on cslot */
static void tbl_wr(uint64_t off, uint32_t v)
{
    uint64_t b4 = bar;

    bar = cfg(PCIR_BAR(1), 4) & ~0xFULL;
    wr(off, 4, v);
    bar = b4;
}

static uint32_t tbl_rd(uint64_t off)
{
    uint64_t b4 = bar, v;

    bar = cfg(PCIR_BAR(1), 4) & ~0xFULL;
    v = rd(off, 4);
    bar = b4;
    return (uint32_t)v;
}

/* MSI-X behind the DM's switch (ACRN virtio_intr_init: nvq + 1 vectors,
 * the table in BAR 1): msix_config and queue_msix_vector take a vector
 * of the table or NO_VECTOR, and read anything else back as NO_VECTOR
 * (virtio 1.x 4.1.5.1.2); a reset unmaps them all. Enabled, a used
 * buffer is one MSI through its queue's vector and INTx stays low; an
 * unmapped event sends nothing; MSI-X off, INTx as before. Only with
 * nvq + 1 vectors in the table; a device on eventfds too, its irqfd
 * kept for INTx. */
static void msix(void)
{
    static struct vmctx ectx = { .fd = -1, .vmid = 2, .abi_minor = 6 };
    static struct { struct virtio_base base; struct virtio_vq_info vq[2]; } m, e;
    static struct { struct virtio_base base; struct virtio_vq_info vq[8]; } g;
    static struct virtio_ops gops, eops = { .name = "vpmsixe", .nvq = 2, .qnotify = b_qnotify };
    const uint64_t v1 = 1ULL << VIRTIO_F_VERSION_1;
    int cap, n0, l0;

    /* Off: the console of the cases above has none. */
    cslot = SLOT;
    TEST_ASSERT(msix_cap() == 0);

    use_msix(1);
    virtio_linkup(&m.base, &ops, NULL, NULL, m.vq);
    m.base.device_caps = v1;
    m.vq[0].qsize = m.vq[1].qsize = 8;
    TEST_ASSERT(virtio_attach(&m.base, VIRTIO_ID_BLOCK, &(struct virtio_where){ .slot = 6 }) == 0);
    cslot = 6;
    bar = (cfg(PCIR_BAR(4), 4) & ~0xFULL) | (uint64_t)cfg(PCIR_BAR(5), 4) << 32;
    cap = msix_cap();
    /* 3 vectors, table at BAR 1 + 0, PBA at BAR 1 + 0x800, off; a 32-bit
     * memory BAR 1 placed; INTx still offered. */
    TEST_ASSERT(cap != 0 && (cfg(cap + 2, 2) & 0x7FF) == 2 && cfg(cap + 4, 4) == 1 &&
                cfg(cap + 8, 4) == 0x801 && (cfg(cap + 2, 2) & PCIM_MSIXCTRL_MSIX_ENABLE) == 0);
    TEST_ASSERT((cfg(PCIR_BAR(1), 4) & 0xF) == 0 && (cfg(PCIR_BAR(1), 4) & ~0xFU) != 0);
    TEST_ASSERT(cfg(PCIR_INTPIN, 1) == 1);

    /* Read-back: a vector of the table, NO_VECTOR, or NO_VECTOR for
     * anything else; a queue that does not exist has none. */
    TEST_ASSERT(rd(C(MSIX), 2) == VIRTIO_MSI_NO_VECTOR && rd(C(Q_MSIX), 2) == VIRTIO_MSI_NO_VECTOR);
    wr(C(MSIX), 2, 2);
    TEST_ASSERT(rd(C(MSIX), 2) == 2);
    wr(C(MSIX), 2, 3);
    TEST_ASSERT(rd(C(MSIX), 2) == VIRTIO_MSI_NO_VECTOR);
    wr(C(MSIX), 2, 0);
    TEST_ASSERT(rd(C(MSIX), 2) == 0);
    wr(C(Q_SELECT), 2, 1);
    wr(C(Q_MSIX), 2, 2);
    TEST_ASSERT(rd(C(Q_MSIX), 2) == 2);
    wr(C(Q_MSIX), 2, 0x8000);
    TEST_ASSERT(rd(C(Q_MSIX), 2) == VIRTIO_MSI_NO_VECTOR);
    wr(C(Q_MSIX), 2, 1);
    wr(C(Q_SELECT), 2, 5);
    wr(C(Q_MSIX), 2, 1);
    TEST_ASSERT(rd(C(Q_MSIX), 2) == VIRTIO_MSI_NO_VECTOR);
    wr(C(Q_SELECT), 2, 1);
    TEST_ASSERT(rd(C(Q_MSIX), 2) == 1);
    /* A reset unmaps every event. */
    wr(C(STATUS), 1, 0);
    TEST_ASSERT(rd(C(MSIX), 2) == VIRTIO_MSI_NO_VECTOR && rd(C(Q_MSIX), 2) == VIRTIO_MSI_NO_VECTOR);
    wr(C(Q_SELECT), 2, 0);
    TEST_ASSERT(rd(C(Q_MSIX), 2) == VIRTIO_MSI_NO_VECTOR);

    /* Linux's order: MSI-X on (INTx left enabled here, to see the
     * transport keep it low), entries 0 and 1 unmasked, config on 0,
     * queue 0 on 1, queue 1 unmapped. */
    if (cap != 0)
        cfg_wr(cap + 2, 2, PCIM_MSIXCTRL_MSIX_ENABLE);
    tbl_wr(0x00, 0xFEE00000U);
    tbl_wr(0x08, 0x4041U);
    tbl_wr(0x0C, 0);
    tbl_wr(0x10, 0xFEE01000U);
    tbl_wr(0x18, 0x4042U);
    tbl_wr(0x1C, 0);
    /* BAR 1 reads are the table's and the PBA's, not the common config's. */
    TEST_ASSERT(tbl_rd(0x08) == 0x4041U && tbl_rd(0x10) == 0xFEE01000U && tbl_rd(0x2C) == 1U &&
                tbl_rd(0x800) == 0U);
    wr(C(STATUS), 1, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(C(GFSELECT), 4, 1);
    wr(C(GF), 4, 1);
    wr(C(STATUS), 1, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                     VIRTIO_CONFIG_S_FEATURES_OK);
    wr(C(MSIX), 2, 0);
    for (int q = 0; q < 2; q++) {
        wr(C(Q_SELECT), 2, (uint64_t)q);
        wr(C(Q_DESCLO), 4, 0x3000U + 0x400U * (uint32_t)q);
        wr(C(Q_AVAILLO), 4, 0x3100U + 0x400U * (uint32_t)q);
        wr(C(Q_USEDLO), 4, 0x3200U + 0x400U * (uint32_t)q);
        if (q == 0)
            wr(C(Q_MSIX), 2, 1);
        wr(C(Q_ENABLE), 2, 1);
    }
    wr(C(STATUS), 1, rd(C(STATUS), 1) | VIRTIO_CONFIG_S_DRIVER_OK);
    n0 = msi.n;
    l0 = line.n;
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(msi.n == n0 + 1 && msi.addr == 0xFEE01000U && msi.data == 0x4042U &&
                msi.devid == (6U << 3));
    TEST_ASSERT(line.n == l0 && (cfg(PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0);
    /* The configuration change goes out on vector 0. */
    needs_reset(&m.base);
    TEST_ASSERT(msi.n == n0 + 2 && msi.addr == 0xFEE00000U && msi.data == 0x4041U && line.n == l0);
    /* Queue 1 is unmapped: nothing at all. */
    wr(VIRTIO_PCI_CAP_NOTIFY + VIRTIO_PCI_NOTIFY_MULT, 2, 1);
    TEST_ASSERT(qnotifies > 0 && msi.n == n0 + 2 && line.n == l0);
    /* MSI-X off again: INTx, on slot 6's line, as before. */
    if (cap != 0)
        cfg_wr(cap + 2, 2, 0);
    wr(VIRTIO_PCI_CAP_NOTIFY, 2, 0);
    TEST_ASSERT(msi.n == n0 + 2 && line.n == l0 + 1 && line.gsi == 18 &&
                line.op == HV_HSM_IRQLINE_HIGH);
    TEST_ASSERT(rd(VIRTIO_PCI_CAP_ISR, 1) & VIRTIO_ISR_QUEUE);
    TEST_ASSERT(line.n == l0 + 2 && line.op == HV_HSM_IRQLINE_LOW);
    wr(C(STATUS), 1, 0);

    /* No room for nvq + 1 vectors in the table: INTx only. */
    gops = ops;
    gops.nvq = 8;
    virtio_linkup(&g.base, &gops, NULL, NULL, g.vq);
    for (int q = 0; q < 8; q++)
        g.vq[q].qsize = 8;
    TEST_ASSERT(virtio_attach(&g.base, VIRTIO_ID_BLOCK, &(struct virtio_where){ .slot = 7 }) == 0);
    cslot = 7;
    TEST_ASSERT(msix_cap() == 0 && cfg(PCIR_INTPIN, 1) == 1);
    /* A device on eventfds: 3 vectors as any other, its irqfd still made
     * for INTx. */
    virtio_linkup(&e.base, &eops, NULL, &ectx, e.vq);
    e.vq[0].qsize = e.vq[1].qsize = 8;
    n0 = irqfds_made;
    TEST_ASSERT(virtio_attach(&e.base, VIRTIO_ID_NET,
                              &(struct virtio_where){ .slot = 8, .eventfds = 1 }) == 0);
    cslot = 8;
    cap = msix_cap();
    TEST_ASSERT(cap != 0 && (cfg(cap + 2, 2) & 0x7FF) == 2 && cfg(PCIR_INTPIN, 1) == 1);
    TEST_ASSERT(irqfds_made == n0 + 1);
    use_msix(0);
}

/* Every device main.c can give an x86 VM: the console, two disks, the NIC,
 * vsock, rng, input, I2C and GPIO. Seven are on the bus by now. */
static void every_device(void)
{
    static struct virtio_vq_info vq[3][2];
    static struct virtio_base b[3];

    for (int i = 0; i < 3; i++) {
        virtio_linkup(&b[i], &ops, NULL, NULL, vq[i]);
        TEST_ASSERT(virtio_attach(&b[i], VIRTIO_ID_BLOCK, &(struct virtio_where){ .slot = 20 + i }) ==
                    (i < 2 ? 0 : -EINVAL));
    }
}

int main(void)
{
    struct virtio_ops big = ops;
    struct virtio_base other;

    init_pci(NULL, 0xC0000000U, 0xFEC00000U);
    virtio_linkup(&dev.base, &ops, NULL, NULL, dev.vq);
    dev.base.device_caps = (1ULL << VIRTIO_F_VERSION_1) | 2ULL;
    dev.vq[0].qsize = dev.vq[1].qsize = 8;
    TEST_ASSERT(virtio_attach(&dev.base, VIRTIO_ID_CONSOLE, &(struct virtio_where){ .slot = SLOT }) == 0);
    TEST_ASSERT(dev.base.transport_dev != NULL);
    /* A taken slot, a bad slot, too many queues, too much configuration. */
    virtio_linkup(&other, &ops, NULL, NULL, (struct virtio_vq_info[2]){ 0 });
    TEST_ASSERT(virtio_attach(&other, VIRTIO_ID_BLOCK, &(struct virtio_where){ .slot = SLOT }) == -EEXIST);
    TEST_ASSERT(virtio_attach(&other, VIRTIO_ID_BLOCK, &(struct virtio_where){ .slot = 32 }) == -EINVAL);
    TEST_ASSERT(other.transport == NULL);
    big.nvq = VIRTIO_PCI_MAX_QUEUES + 1;
    other.vops = &big;
    TEST_ASSERT(virtio_attach(&other, VIRTIO_ID_BLOCK, &(struct virtio_where){ .slot = 2 }) == -EINVAL);
    big.nvq = 1;
    big.cfgsize = VIRTIO_PCI_CAP_SIZE + 1;
    TEST_ASSERT(virtio_attach(&other, VIRTIO_ID_BLOCK, &(struct virtio_where){ .slot = 2 }) == -EINVAL);
    /* Slot 5 shares slot 1's INTx line (pci_core_test's shared_line). */
    big.cfgsize = 0;
    TEST_ASSERT(cfg(PCIR_VENDOR, 4) == (0x1043U << 16 | 0x1AF4U));

    config_space();
    common_cfg();
    notify_isr_device();
    eventfds();
    kick_fds();
    msix();
    every_device();
    printf("virtio_pci %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
