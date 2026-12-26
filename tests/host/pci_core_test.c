/* SPDX-License-Identifier: BSD-3-Clause */
/* the PCI core -- configuration reads and writes (read-only
 * and write-1-to-clear bits), BAR sizing, allocation and decoding through
 * the MMIO table, and the host bridge's identity. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "host_test.h"
#include "mem.h"
#include "pci_core.h"

int tests_run;
int tests_failed;

/* the arch's INTx routing (x86's rotation) and the line. */
uint32_t pci_intx_gsi(int slot, int pin) { return 16U + (uint32_t)(slot + pin) % 4U; }

static struct { int n, rc; uint32_t gsi, op; } line;

int vm_inject_msi(struct vmctx *ctx, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)ctx; (void)addr; (void)data; (void)devid;
    return -ENOSYS;
}
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx;
    line.n++; line.gsi = gsi; line.op = op;
    return line.rc;
}
/* pci_vm_created's window call (vmmapi.c, not linked). */
int vm_set_mmio_window(struct vmctx *ctx, uint64_t base, uint64_t size)
{
    (void)ctx; (void)base; (void)size;
    return 0;
}

static uint32_t rd(int slot, int coff, int bytes)
{
    uint32_t v = 0x5A5A5A5A;

    emulate_pci_cfgrw(NULL, 0, 1, 0, slot, 0, coff, bytes, &v);
    return v;
}

static void wr(int slot, int coff, int bytes, uint32_t v)
{
    emulate_pci_cfgrw(NULL, 0, 0, 0, slot, 0, coff, bytes, &v);
}

/* The test device: BAR0 32-bit 0x100 bytes, BAR2 64-bit 0x3000 (0x4000
 * once rounded); a BAR read returns BV(idx, offset) with junk above bit 31,
 * which the core must cut to the access width. */
#define BV(i, off) ((0xB0ULL + (i)) << 24 | (off))
static struct { int n, idx[2], size[2]; uint64_t off[2], val[2]; } bw;
static uint32_t cfgw_44;
static uint64_t late_addr;

static uint64_t t_barread(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int baridx,
                          uint64_t offset, int size)
{
    (void)ctx; (void)vcpu; (void)pi; (void)size;
    return 0xDEAD00000000ULL | BV(baridx, offset);
}

static void t_barwrite(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int baridx,
                       uint64_t offset, int size, uint64_t value)
{
    (void)ctx; (void)vcpu; (void)pi;
    int k = bw.n++ & 1;
    bw.idx[k] = baridx; bw.off[k] = offset; bw.size[k] = size; bw.val[k] = value;
}

static int t_cfgread(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int offset,
                     int bytes, uint32_t *retval)
{
    (void)ctx; (void)vcpu; (void)pi; (void)bytes;
    if (offset != 0x40)
        return 1;
    *retval = 0x12345678;
    return 0;
}

static int t_cfgwrite(struct vmctx *ctx, int vcpu, struct pci_vdev *pi, int offset,
                      int bytes, uint32_t val)
{
    (void)ctx; (void)vcpu; (void)pi; (void)bytes;
    if (offset != 0x44)
        return 1;
    cfgw_44 = val;
    return 0;
}

static int t_init(struct vmctx *ctx, struct pci_vdev *pi, char *opts)
{
    (void)ctx;
    pci_set_cfgdata16(pi, PCIR_VENDOR, 0x1AF4);
    if (opts != NULL && strcmp(opts, "fail") == 0)
        return -EIO;
    if (pci_emul_alloc_bar(pi, 0, PCIBAR_MEM32, 0x100) != 0)
        return -EIO;
    if (opts != NULL && strcmp(opts, "late") == 0) {   /* fails holding a BAR */
        late_addr = pi->bar[0].addr;
        return -EIO;
    }
    if (opts != NULL)                                  /* "one": BAR0 only */
        return 0;
    if (
        pci_emul_alloc_bar(pi, 2, PCIBAR_MEM64, 0x3000) != 0)
        return -EIO;
    return 0;
}

static struct pci_vdev_ops t_ops = {
    .class_name = "t", .vdev_init = t_init, .vdev_cfgread = t_cfgread,
    .vdev_cfgwrite = t_cfgwrite, .vdev_barread = t_barread, .vdev_barwrite = t_barwrite,
};

/* A 4-byte MMIO read at addr: the value, or ~0 when nothing decodes it. */
static uint64_t mmio(uint64_t addr)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = addr, .size = 4 };

    return emulate_mem(NULL, &r) == 0 ? r.value : ~0ULL;
}

static void hostbridge(void)
{
    struct pci_vdev *hb = NULL;

    TEST_ASSERT(pci_emul_add(NULL, 0, &pci_ops_hostbridge, NULL, &hb) == 0 && hb != NULL);
    TEST_ASSERT(pci_emul_add(NULL, 0, &pci_ops_hostbridge, NULL, NULL) == -EEXIST);
    TEST_ASSERT(pci_emul_add(NULL, 32, &pci_ops_hostbridge, NULL, NULL) == -EINVAL);
    /* Identity: NetApp 0x1275:0x1275, class 06 (bridge) / 00 (host). */
    TEST_ASSERT(rd(0, 0, 4) == 0x12751275U && rd(0, 0, 2) == 0x1275U && rd(0, 2, 2) == 0x1275U);
    TEST_ASSERT(rd(0, 0x08, 4) == 0x06000000U && rd(0, 0x0b, 1) == 0x06U && rd(0, 0x0a, 1) == 0);
    TEST_ASSERT(rd(0, 0x0c, 4) == 0);                          /* header type 0 */
    TEST_ASSERT(strcmp(hb->name, "hostbridge-pci-0") == 0);

    /* Read-only header: IDs, class, subsystem, BARs of nothing. */
    wr(0, 0, 4, 0xDEADBEEF);
    wr(0, 0x08, 4, 0xFFFFFFFF);
    wr(0, 0x2c, 4, 0xFFFFFFFF);
    wr(0, 0x0e, 1, 0x80);
    TEST_ASSERT(rd(0, 0, 4) == 0x12751275U && rd(0, 0x08, 4) == 0x06000000U);
    TEST_ASSERT(rd(0, 0x2c, 4) == 0 && rd(0, 0x0e, 1) == 0);
    wr(0, PCIR_BAR(0), 4, 0xFFFFFFFF);
    TEST_ASSERT(rd(0, PCIR_BAR(0), 4) == 0);                  /* no BAR: nothing to size */
    /* Writable: cache line, latency, interrupt line, device-specific area. */
    wr(0, 0x0c, 2, 0x4010);
    wr(0, PCIR_INTLINE, 1, 0x0b);
    wr(0, 0x40, 4, 0xCAFEF00D);
    TEST_ASSERT(rd(0, 0x0c, 2) == 0x4010U && rd(0, PCIR_INTLINE, 1) == 0x0bU);
    TEST_ASSERT(rd(0, PCIR_INTPIN, 1) == 0 && rd(0, 0x40, 4) == 0xCAFEF00DU);

    /* Command: only bits 0-6 and 8-10 are writable. */
    wr(0, PCIR_COMMAND, 2, 0xFFFF);
    TEST_ASSERT(rd(0, PCIR_COMMAND, 2) == 0x077FU);
    wr(0, PCIR_COMMAND, 2, 0);
    /* Status: bits 8 and 11-15 clear when written with 1, the rest is
     * read-only (capabilities present, here). */
    pci_set_cfgdata16(hb, PCIR_STATUS, 0x0600);                /* DEVSEL: read-only */
    wr(0, PCIR_STATUS, 2, 0x0600);
    TEST_ASSERT(rd(0, PCIR_STATUS, 2) == 0x0600U);
    pci_set_cfgdata16(hb, PCIR_STATUS, 0x8000 | 0x0100 | 0x0800 | PCIM_STATUS_CAPPRESENT);
    wr(0, PCIR_STATUS, 2, 0x8000);
    TEST_ASSERT(rd(0, PCIR_STATUS, 2) == 0x0910U);
    wr(0, PCIR_STATUS, 2, PCIM_STATUS_CAPPRESENT | 0x0200);   /* RO: no change */
    TEST_ASSERT(rd(0, PCIR_STATUS, 2) == 0x0910U);
    wr(0, PCIR_STATUS, 2, 0);
    TEST_ASSERT(rd(0, PCIR_STATUS, 2) == 0x0910U);
    wr(0, PCIR_COMMAND, 4, 0x01000000U | 0x0002U);             /* dword: command + status */
    TEST_ASSERT(rd(0, PCIR_COMMAND, 4) == 0x08100002U);
    wr(0, PCIR_STATUS + 1, 1, 0x08);
    TEST_ASSERT(rd(0, PCIR_STATUS, 2) == 0x0010U);
    wr(0, PCIR_COMMAND, 2, 0);
}

static void no_device(void)
{
    TEST_ASSERT(rd(5, 0, 4) == 0xFFFFFFFFU && rd(5, 0, 1) == 0xFFFFFFFFU);
    uint32_t v = 0;
    emulate_pci_cfgrw(NULL, 0, 1, 1, 0, 0, 0, 4, &v);           /* bus 1 */
    TEST_ASSERT(v == 0xFFFFFFFFU);
    v = 0;
    emulate_pci_cfgrw(NULL, 0, 1, 0, 0, 1, 0, 4, &v);           /* function 1 */
    TEST_ASSERT(v == 0xFFFFFFFFU);
    v = 0;
    emulate_pci_cfgrw(NULL, 0, 1, 0, 33, 0, 0, 4, &v);
    TEST_ASSERT(v == 0xFFFFFFFFU);
    /* Misaligned or odd-sized: all ones; past 255: no extended capability. */
    TEST_ASSERT(rd(0, 2, 4) == 0xFFFFFFFFU && rd(0, 1, 2) == 0xFFFFFFFFU && rd(0, 0, 3) == 0xFFFFFFFFU);
    TEST_ASSERT(rd(0, 256, 4) == 0 && rd(0, 260, 4) == 0xFFFFFFFFU && rd(0, 4096, 4) == 0xFFFFFFFFU);
    TEST_ASSERT(rd(0, 256, 3) == 0xFFFFFFFFU && rd(0, -4, 4) == 0xFFFFFFFFU);
    wr(5, 0, 4, 0);                                            /* nobody: nothing happens */
    wr(0, 2, 4, 0);                                            /* misaligned: ignored */
    TEST_ASSERT(rd(0, 0, 4) == 0x12751275U);
}

static void bars(void)
{
    struct pci_vdev *d = NULL;
    struct hv_hsm_io_req w = { .dir = HV_HSM_IO_DIR_WRITE, .addr = 0xC0004008, .size = 8,
                               .value = 0x1122334455667788ULL };

    TEST_ASSERT(pci_emul_add(NULL, 3, &t_ops, NULL, &d) == 0);
    /* Allocation: aligned to the size, rounded up to a power of two;
     * firmware's way: written to the BARs, memory decoding on. */
    TEST_ASSERT(d->bar[0].addr == 0xC0000000U && d->bar[0].size == 0x100);
    TEST_ASSERT(d->bar[2].addr == 0xC0004000U && d->bar[2].size == 0x4000);
    TEST_ASSERT(d->bar[3].type == PCIBAR_MEMHI64 && d->bar[1].type == PCIBAR_NONE);
    TEST_ASSERT(rd(3, PCIR_BAR(0), 4) == 0xC0000000U && rd(3, PCIR_BAR(1), 4) == 0);
    TEST_ASSERT(rd(3, PCIR_BAR(2), 4) == 0xC0004004U && rd(3, PCIR_BAR(3), 4) == 0);
    TEST_ASSERT(rd(3, PCIR_COMMAND, 2) == PCIM_CMD_MEMEN);

    /* Decoded: an access inside a BAR reaches the device at its offset,
     * cut to the access width; 8 bytes go as two 4-byte halves, low first
     * (ACRN pci_emul_mem_handler). */
    TEST_ASSERT(mmio(0xC0000010) == BV(0, 0x10) && mmio(0xC00040FC) == BV(2, 0xFC));
    TEST_ASSERT(mmio(0xC0000100) == ~0ULL && mmio(0xC0008000) == ~0ULL);
    struct hv_hsm_io_req q = { .dir = HV_HSM_IO_DIR_READ, .addr = 0xC0004010, .size = 8 };
    TEST_ASSERT(emulate_mem(NULL, &q) == 0 && q.value == (BV(2, 0x14) << 32 | BV(2, 0x10)));
    q = (struct hv_hsm_io_req){ .dir = HV_HSM_IO_DIR_READ, .addr = 0xC0004011, .size = 1 };
    TEST_ASSERT(emulate_mem(NULL, &q) == 0 && q.value == 0x11);
    TEST_ASSERT(emulate_mem(NULL, &w) == 0);
    TEST_ASSERT(bw.n == 2 && bw.idx[0] == 2 && bw.off[0] == 8 && bw.size[0] == 4 &&
                bw.val[0] == 0x55667788U && bw.idx[1] == 2 && bw.off[1] == 0xC &&
                bw.size[1] == 4 && bw.val[1] == 0x11223344U);
    w.size = 2;
    TEST_ASSERT(emulate_mem(NULL, &w) == 0 && bw.n == 3 && bw.size[0] == 2 && bw.val[0] == 0x7788U);

    /* Sizing with decoding on: the mask reads back, the BAR stays put. */
    wr(3, PCIR_BAR(0), 4, 0xFFFFFFFF);
    TEST_ASSERT(rd(3, PCIR_BAR(0), 4) == 0xFFFFFF00U && mmio(0xC0000010) == BV(0, 0x10));
    wr(3, PCIR_BAR(0), 4, 0xC0000000);
    TEST_ASSERT(rd(3, PCIR_BAR(0), 4) == 0xC0000000U);
    wr(3, PCIR_BAR(2), 4, 0xFFFFFFFF);
    wr(3, PCIR_BAR(3), 4, 0xFFFFFFFF);
    TEST_ASSERT(rd(3, PCIR_BAR(2), 4) == 0xFFFFC004U && rd(3, PCIR_BAR(3), 4) == 0xFFFFFFFFU);
    TEST_ASSERT(mmio(0xC0004000) == BV(2, 0));
    wr(3, PCIR_BAR(2), 4, 0xC0004000);
    wr(3, PCIR_BAR(3), 4, 0);
    TEST_ASSERT(rd(3, PCIR_BAR(2), 4) == 0xC0004004U && rd(3, PCIR_BAR(3), 4) == 0);
    TEST_ASSERT(d->bar[2].addr == 0xC0004000U && mmio(0xC0004000) == BV(2, 0));
    wr(3, PCIR_BAR(0), 2, 0xFFFF);                             /* not a dword: ignored */
    TEST_ASSERT(rd(3, PCIR_BAR(0), 4) == 0xC0000000U);

    /* Moving: the low bits below the size are dropped; the old place
     * decodes nothing. */
    wr(3, PCIR_BAR(0), 4, 0xD0000080);
    TEST_ASSERT(rd(3, PCIR_BAR(0), 4) == 0xD0000000U && d->bar[0].addr == 0xD0000000U);
    TEST_ASSERT(mmio(0xC0000010) == ~0ULL && mmio(0xD0000010) == BV(0, 0x10));

    /* Memory decoding off: no BAR answers; a move meanwhile is followed. */
    wr(3, PCIR_COMMAND, 2, 0);
    TEST_ASSERT(mmio(0xD0000010) == ~0ULL && mmio(0xC0004000) == ~0ULL);
    wr(3, PCIR_BAR(0), 4, 0xE0000000);
    TEST_ASSERT(mmio(0xE0000010) == ~0ULL);
    wr(3, PCIR_COMMAND, 2, PCIM_CMD_MEMEN);
    TEST_ASSERT(mmio(0xE0000010) == BV(0, 0x10) && mmio(0xC0004000) == BV(2, 0));

    /* Moved over another BAR: not decoded, and the other BAR keeps its
     * range when this one moves away again. */
    wr(3, PCIR_BAR(0), 4, 0xC0004000);
    TEST_ASSERT(!d->bar[0].decoded && mmio(0xC0004000) == BV(2, 0));
    wr(3, PCIR_BAR(0), 4, 0xE0000000);
    TEST_ASSERT(d->bar[0].decoded && mmio(0xE0000010) == BV(0, 0x10) && mmio(0xC0004000) == BV(2, 0));

    /* A 64-bit BAR moved above 4 GB low half first, and back high half
     * first: each step decodes where the halves say, the end place only. */
    wr(3, PCIR_BAR(2), 4, 0x00010000);
    wr(3, PCIR_BAR(3), 4, 0x1);
    TEST_ASSERT(d->bar[2].addr == 0x100010000ULL && rd(3, PCIR_BAR(2), 4) == 0x00010004U &&
                rd(3, PCIR_BAR(3), 4) == 1);
    TEST_ASSERT(mmio(0x100010000ULL) == BV(2, 0) && mmio(0xC0004000) == ~0ULL && mmio(0x10000) == ~0ULL);
    wr(3, PCIR_BAR(2), 4, 0x00020000);                         /* the low half alone */
    TEST_ASSERT(d->bar[2].addr == 0x100020000ULL && mmio(0x100020000ULL) == BV(2, 0) &&
                mmio(0x100010000ULL) == ~0ULL);
    wr(3, PCIR_BAR(3), 4, 0);
    wr(3, PCIR_BAR(2), 4, 0xC0004000);
    TEST_ASSERT(d->bar[2].addr == 0xC0004000U && mmio(0xC0004000) == BV(2, 0));
    TEST_ASSERT(mmio(0x100010000ULL) == ~0ULL && mmio(0x10000) == ~0ULL);

    /* A same-sized BAR moved onto this one is not decoded, and moving it
     * away again leaves this one's range alone (the `decoded` guard). */
    struct pci_vdev *e = NULL;
    TEST_ASSERT(pci_emul_add(NULL, 5, &t_ops, "one", &e) == 0 && e->bar[0].size == 0x100);
    wr(5, PCIR_BAR(0), 4, 0xE0000000);
    TEST_ASSERT(!e->bar[0].decoded && mmio(0xE0000010) == BV(0, 0x10) && d->bar[0].decoded);
    wr(5, PCIR_BAR(0), 4, 0xE0001000);
    TEST_ASSERT(e->bar[0].decoded && mmio(0xE0000010) == BV(0, 0x10) && mmio(0xE0001010) == BV(0, 0x10));

    /* The device's own configuration handlers come first. */
    TEST_ASSERT(rd(3, 0x40, 4) == 0x12345678U && rd(3, 0, 2) == 0x1AF4U);
    wr(3, 0x44, 4, 0xABCD);
    TEST_ASSERT(cfgw_44 == 0xABCD && rd(3, 0x44, 4) == 0);

    /* Bad requests. */
    TEST_ASSERT(pci_emul_alloc_bar(d, 6, PCIBAR_MEM32, 0x100) == -EINVAL);
    TEST_ASSERT(pci_emul_alloc_bar(d, -1, PCIBAR_MEM32, 0x100) == -EINVAL);
    TEST_ASSERT(pci_emul_alloc_bar(d, 5, PCIBAR_MEM64, 0x100) == -EINVAL);
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_MEM64, 0x100) == -EINVAL);   /* 2 is taken */
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_IO, 0x100) == -EINVAL);      /* no I/O BARs */
    TEST_ASSERT(pci_emul_alloc_bar(d, 0, PCIBAR_MEM32, 0x100) == -EINVAL);   /* taken */
    TEST_ASSERT(pci_emul_alloc_bar(d, 3, PCIBAR_MEM32, 0x100) == -EINVAL);   /* BAR2's top */
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_MEM32, 0) == -EINVAL);
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_MEM32, 0x100000001ULL) == -EINVAL);
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_MEM32, 0x80000001ULL) == -EINVAL);   /* > 2 GB */
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_MEM32, 1) == 0 && d->bar[1].size == 16 &&
                d->bar[1].addr == 0xC0008100U);              /* at least 16, after e's BAR0 */

    /* A failing vdev_init leaves the slot free, and the BARs it took
     * decode nothing (the MMIO table must not keep the freed device). */
    TEST_ASSERT(pci_emul_add(NULL, 4, &t_ops, "fail", NULL) == -EIO);
    TEST_ASSERT(rd(4, 0, 4) == 0xFFFFFFFFU);
    TEST_ASSERT(pci_emul_add(NULL, 4, &t_ops, "late", NULL) == -EIO);
    TEST_ASSERT(late_addr != 0 && rd(4, 0, 4) == 0xFFFFFFFFU && mmio(late_addr) == ~0ULL);
}

static int other_mmio(struct vmctx *ctx, int vcpu, int dir, uint64_t addr, int size,
                      uint64_t *val, void *arg1, long arg2)
{
    (void)ctx; (void)vcpu; (void)dir; (void)addr; (void)size; (void)arg1; (void)arg2;
    *val = 0;
    return 0;
}

static void window(void)
{
    struct pci_vdev *d = NULL;

    /* A new bus drops the old devices and their BARs. */
    init_pci(NULL, 0x1000, 0x2000);
    TEST_ASSERT(rd(0, 0, 4) == 0xFFFFFFFFU && mmio(0xE0000010) == ~0ULL && mmio(0xC0004000) == ~0ULL);
    TEST_ASSERT(pci_emul_add(NULL, 1, &pci_ops_hostbridge, NULL, &d) == 0);
    TEST_ASSERT(pci_emul_alloc_bar(d, 0, PCIBAR_MEM32, 0x800) == 0 && d->bar[0].addr == 0x1000);
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_MEM32, 0x800) == 0 && d->bar[1].addr == 0x1800);
    TEST_ASSERT(pci_emul_alloc_bar(d, 2, PCIBAR_MEM32, 0x10) == -ENOSPC);

    /* A range already in the MMIO table: the BAR is refused, not left
     * silently dead. */
    static struct mem_range other = { "other", MEM_F_RW, NULL, NULL, 0, 0x3000, 0x1000 };
    init_pci(NULL, 0x3000, 0x5000);
    TEST_ASSERT(pci_emul_add(NULL, 1, &pci_ops_hostbridge, NULL, &d) == 0);
    other.handler = other_mmio;
    TEST_ASSERT(register_mem(&other) == 0);
    TEST_ASSERT(pci_emul_alloc_bar(d, 0, PCIBAR_MEM32, 0x1000) == -EEXIST && !d->bar[0].decoded);
    TEST_ASSERT(pci_emul_alloc_bar(d, 1, PCIBAR_MEM32, 0x1000) == 0 && d->bar[1].addr == 0x4000);
    TEST_ASSERT(unregister_mem(&other) == 0);

    /* A window above 4 GB takes 64-bit BARs only. */
    init_pci(NULL, 0x100000000ULL, 0x200000000ULL);
    TEST_ASSERT(pci_emul_add(NULL, 1, &pci_ops_hostbridge, NULL, &d) == 0);
    TEST_ASSERT(pci_emul_alloc_bar(d, 0, PCIBAR_MEM32, 0x1000) == -ENOSPC);
    TEST_ASSERT(pci_emul_alloc_bar(d, 0, PCIBAR_MEM64, 0x1000) == 0 &&
                rd(1, PCIR_BAR(0), 4) == 0x4U && rd(1, PCIR_BAR(1), 4) == 1);
    init_pci(NULL, 0, 0);
}

/* the capability chain -- linked from 0x34 then from each
 * header, dword aligned, read-only; and INTx as a level line. */
static void caps(void)
{
    struct pci_vdev *d, *e;
    uint8_t a[5] = { PCIY_VENDOR, 0xEE, 5, 1, 2 }, b[16] = { PCIY_VENDOR, 0, 16 };

    init_pci(NULL, 0xC0000000U, 0xFEC00000U);
    TEST_ASSERT(pci_emul_add(NULL, 1, &pci_ops_hostbridge, NULL, &d) == 0);
    TEST_ASSERT(rd(1, PCIR_CAP_PTR, 1) == 0 && (rd(1, PCIR_STATUS, 2) & PCIM_STATUS_CAPPRESENT) == 0);
    TEST_ASSERT(pci_emul_add_capability(d, a, sizeof(a)) == 0);
    TEST_ASSERT(rd(1, PCIR_CAP_PTR, 1) == 0x40 && (rd(1, PCIR_STATUS, 2) & PCIM_STATUS_CAPPRESENT));
    TEST_ASSERT(rd(1, 0x40, 4) == 0x01050009U);            /* next forced to 0 */
    TEST_ASSERT(pci_emul_add_capability(d, b, sizeof(b)) == 0);
    TEST_ASSERT(rd(1, 0x41, 1) == 0x48 && rd(1, 0x48, 2) == 0x0009);   /* 0x45 up to 0x48 */
    /* The chain and the pointer to it keep their values; past it is free. */
    wr(1, 0x41, 1, 0x80);
    wr(1, 0x54, 4, 0xFFFFFFFFU);
    wr(1, PCIR_CAP_PTR, 1, 0x60);
    TEST_ASSERT(rd(1, 0x41, 1) == 0x48 && rd(1, 0x54, 4) == 0 && rd(1, PCIR_CAP_PTR, 1) == 0x40);
    wr(1, 0x58, 4, 0x11223344U);
    TEST_ASSERT(rd(1, 0x58, 4) == 0x11223344U);
    TEST_ASSERT(pci_emul_add_capability(d, b, 200) == -ENOSPC);  /* past 255 */
    TEST_ASSERT(pci_emul_add_capability(d, b, 1) == -ENOSPC);

    /* INTx: nothing before the request. */
    pci_lintr_assert(d);
    TEST_ASSERT(line.n == 0 && (rd(1, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0);
    TEST_ASSERT(pci_lintr_request(d) == 0);
    TEST_ASSERT(rd(1, PCIR_INTPIN, 1) == 1 && rd(1, PCIR_INTLINE, 1) == 17);
    /* Slot 5 rotates onto slot 1's line and shares it (shared_line);
     * slot 2 has its own. */
    TEST_ASSERT(pci_emul_add(NULL, 5, &pci_ops_hostbridge, NULL, &e) == 0);
    TEST_ASSERT(pci_lintr_request(e) == 0 && rd(5, PCIR_INTPIN, 1) == 1 && rd(5, PCIR_INTLINE, 1) == 17);
    TEST_ASSERT(pci_emul_add(NULL, 2, &pci_ops_hostbridge, NULL, &e) == 0);
    TEST_ASSERT(pci_lintr_request(e) == 0 && rd(2, PCIR_INTLINE, 1) == 18);
    /* A level: high once, Interrupt Status follows the device. */
    pci_lintr_assert(d);
    pci_lintr_assert(d);
    TEST_ASSERT(line.n == 1 && line.gsi == 17 && line.op == HV_HSM_IRQLINE_HIGH);
    TEST_ASSERT(rd(1, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE);
    wr(1, PCIR_STATUS, 2, PCIM_STATUS_INTxSTATE);           /* read-only */
    TEST_ASSERT(rd(1, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE);
    /* Interrupt Disable drops the line, not the status; clearing it while
     * the device still asserts raises the line again. */
    wr(1, PCIR_COMMAND, 2, rd(1, PCIR_COMMAND, 2) | PCIM_CMD_INTxDIS);
    TEST_ASSERT(line.n == 2 && line.op == HV_HSM_IRQLINE_LOW);
    TEST_ASSERT(rd(1, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE);
    wr(1, PCIR_COMMAND, 2, rd(1, PCIR_COMMAND, 2) & ~PCIM_CMD_INTxDIS);
    TEST_ASSERT(line.n == 3 && line.op == HV_HSM_IRQLINE_HIGH);
    pci_lintr_deassert(d);
    TEST_ASSERT(line.n == 4 && line.op == HV_HSM_IRQLINE_LOW &&
                (rd(1, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0);
    /* Disabled and quiet: nothing to send either way. */
    wr(1, PCIR_COMMAND, 2, rd(1, PCIR_COMMAND, 2) | PCIM_CMD_INTxDIS);
    pci_lintr_assert(d);
    TEST_ASSERT(line.n == 4);
    pci_lintr_deassert(d);
    wr(1, PCIR_COMMAND, 2, rd(1, PCIR_COMMAND, 2) & ~PCIM_CMD_INTxDIS);
    TEST_ASSERT(line.n == 4);
    /* A refused LOW (the guest's vCPUs off across a reset) is not taken
     * for done: the next deassert sends it again. */
    pci_lintr_assert(d);
    line.rc = -19;
    pci_lintr_deassert(d);
    TEST_ASSERT(line.n == 6 && line.op == HV_HSM_IRQLINE_LOW);
    line.rc = 0;
    pci_lintr_deassert(d);
    TEST_ASSERT(line.n == 7 && line.op == HV_HSM_IRQLINE_LOW);
    pci_lintr_deassert(d);
    TEST_ASSERT(line.n == 7);
    init_pci(NULL, 0, 0);
}

/* Two INTx devices on one line, slots 1 and 5 on GSI 17: the line is the
 * OR of their levels (asserted, Interrupt Disable clear). HIGH or LOW goes
 * out only when the OR changes, a refused one again at the next change;
 * with irqfds a HIGH is a write to the irqfd of the device that raised the
 * line, only on its 0 -> 1, and LOW is still the ioctl. */
enum { A_ON, A_OFF, B_ON, B_OFF, B_DIS, B_EN, REFUSE, ACCEPT, FDS };

static void line_ev(struct pci_vdev *a, struct pci_vdev *b, int ev)
{
    switch (ev) {
    case A_ON:   pci_lintr_assert(a); break;
    case A_OFF:  pci_lintr_deassert(a); break;
    case B_ON:   pci_lintr_assert(b); break;
    case B_OFF:  pci_lintr_deassert(b); break;
    case B_DIS:  wr(5, PCIR_COMMAND, 2, rd(5, PCIR_COMMAND, 2) | PCIM_CMD_INTxDIS); break;
    case B_EN:   wr(5, PCIR_COMMAND, 2, rd(5, PCIR_COMMAND, 2) & ~PCIM_CMD_INTxDIS); break;
    case REFUSE: line.rc = -19; break;      /* the guest's vCPUs all off */
    case ACCEPT: line.rc = 0; break;
    default:
        a->lintr.irqfd = eventfd(0, EFD_NONBLOCK);
        b->lintr.irqfd = eventfd(0, EFD_NONBLOCK);
        break;
    }
}

static void shared_line(void)
{
    static const struct {
        int ev, n;                  /* the event; ioctls sent so far */
        uint32_t op;                /* the last one */
        unsigned int fa, fb;        /* irqfd writes so far, a's and b's */
    } t[] = {
        { A_ON,   1, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_ON,   1, HV_HSM_IRQLINE_HIGH, 0, 0 },   /* already high */
        { A_OFF,  1, HV_HSM_IRQLINE_HIGH, 0, 0 },   /* b holds it */
        { B_OFF,  2, HV_HSM_IRQLINE_LOW,  0, 0 },
        { B_ON,   3, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_ON,   3, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_DIS,  4, HV_HSM_IRQLINE_LOW,  0, 0 },   /* b was the only one */
        { A_ON,   5, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_EN,   5, HV_HSM_IRQLINE_HIGH, 0, 0 },   /* b back under a: nothing */
        { A_OFF,  5, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_DIS,  6, HV_HSM_IRQLINE_LOW,  0, 0 },
        { B_EN,   7, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { REFUSE, 7, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_OFF,  8, HV_HSM_IRQLINE_LOW,  0, 0 },   /* refused: still high */
        { ACCEPT, 8, HV_HSM_IRQLINE_LOW,  0, 0 },
        { A_OFF,  9, HV_HSM_IRQLINE_LOW,  0, 0 },   /* the next change resends it */
        { A_OFF,  9, HV_HSM_IRQLINE_LOW,  0, 0 },
        { REFUSE, 9, HV_HSM_IRQLINE_LOW,  0, 0 },
        { A_ON,  10, HV_HSM_IRQLINE_HIGH, 0, 0 },   /* refused: still low */
        { ACCEPT, 10, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_ON,  11, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { A_OFF, 11, HV_HSM_IRQLINE_HIGH, 0, 0 },
        { B_OFF, 12, HV_HSM_IRQLINE_LOW,  0, 0 },
        { FDS,   12, HV_HSM_IRQLINE_LOW,  0, 0 },
        { A_ON,  12, HV_HSM_IRQLINE_LOW,  1, 0 },   /* a's irqfd, no ioctl */
        { B_ON,  12, HV_HSM_IRQLINE_LOW,  1, 0 },   /* the line was high */
        { A_OFF, 12, HV_HSM_IRQLINE_LOW,  1, 0 },
        { B_OFF, 13, HV_HSM_IRQLINE_LOW,  1, 0 },
        { B_ON,  13, HV_HSM_IRQLINE_LOW,  1, 1 },   /* b's own */
        { B_ON,  13, HV_HSM_IRQLINE_LOW,  1, 1 },
        { A_ON,  13, HV_HSM_IRQLINE_LOW,  1, 1 },
        { B_OFF, 13, HV_HSM_IRQLINE_LOW,  1, 1 },
        { A_OFF, 14, HV_HSM_IRQLINE_LOW,  1, 1 },
    };
    struct pci_vdev *a, *b;
    uint64_t v = 0;

    init_pci(NULL, 0xC0000000U, 0xFEC00000U);
    memset(&line, 0, sizeof(line));
    TEST_ASSERT(pci_emul_add(NULL, 1, &pci_ops_hostbridge, NULL, &a) == 0 && pci_lintr_request(a) == 0);
    TEST_ASSERT(pci_emul_add(NULL, 5, &pci_ops_hostbridge, NULL, &b) == 0 && pci_lintr_request(b) == 0);
    TEST_ASSERT(rd(1, PCIR_INTLINE, 1) == 17 && rd(5, PCIR_INTLINE, 1) == 17);
    for (unsigned int i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        line_ev(a, b, t[i].ev);
        bool ok = line.n == t[i].n && (line.n == 0 || (line.op == t[i].op && line.gsi == 17)) &&
                  a->lintr.irqfds == t[i].fa && b->lintr.irqfds == t[i].fb;

        TEST_ASSERT(ok);
        if (!ok)
            printf("  row %u: %d ioctls, op %u, irqfds %llu %llu\n", i, line.n, (unsigned)line.op,
                   a->lintr.irqfds, b->lintr.irqfds);
    }
    /* Interrupt Status is each device's own, whatever the line. */
    TEST_ASSERT((rd(1, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0 &&
                (rd(5, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0);
    TEST_ASSERT(read(a->lintr.irqfd, &v, sizeof(v)) == (ssize_t)sizeof(v) && v == 1);
    TEST_ASSERT(read(b->lintr.irqfd, &v, sizeof(v)) == (ssize_t)sizeof(v) && v == 1);
    close(a->lintr.irqfd);
    close(b->lintr.irqfd);
    init_pci(NULL, 0, 0);
    /* A device joining a high line takes its level: its own assert then
     * sends nothing, its deassert under a's neither. */
    init_pci(NULL, 0xC0000000U, 0xFEC00000U);
    memset(&line, 0, sizeof(line));
    TEST_ASSERT(pci_emul_add(NULL, 1, &pci_ops_hostbridge, NULL, &a) == 0 && pci_lintr_request(a) == 0);
    pci_lintr_assert(a);
    TEST_ASSERT(pci_emul_add(NULL, 9, &pci_ops_hostbridge, NULL, &b) == 0 && pci_lintr_request(b) == 0);
    TEST_ASSERT(rd(9, PCIR_INTLINE, 1) == 17 && line.n == 1);
    pci_lintr_assert(b);
    pci_lintr_deassert(b);
    TEST_ASSERT(line.n == 1);
    pci_lintr_deassert(a);
    TEST_ASSERT(line.n == 2 && line.op == HV_HSM_IRQLINE_LOW);
    init_pci(NULL, 0, 0);
}

/* vdev_baraddr follows every decode change of a memory BAR --
 * out at the old place, then in at the new one -- and skips a move the
 * MMIO table refused. */
static struct { int n, idx[8], on[8]; uint64_t addr[8]; } ba;

static void t_baraddr(struct vmctx *ctx, struct pci_vdev *pi, int baridx, int enabled,
                      uint64_t address)
{
    (void)ctx; (void)pi;
    if (ba.n < 8) {
        ba.idx[ba.n] = baridx; ba.on[ba.n] = enabled; ba.addr[ba.n] = address;
    }
    ba.n++;
}

static int ba_is(int i, int idx, int on, uint64_t addr)
{
    return ba.idx[i] == idx && ba.on[i] == on && ba.addr[i] == addr;
}

static void baraddr(void)
{
    static struct pci_vdev_ops h_ops = {
        .class_name = "h", .vdev_init = t_init, .vdev_baraddr = t_baraddr,
    };
    struct pci_vdev *d = NULL;

    init_pci(NULL, 0xC0000000U, 0xFEC00000U);
    TEST_ASSERT(pci_emul_add(NULL, 2, &h_ops, NULL, &d) == 0);
    /* Allocation decodes each BAR at once (BAR0, then BAR0 and BAR2). */
    TEST_ASSERT(ba.n == 2 && ba_is(0, 0, 1, 0xC0000000U) && ba_is(1, 2, 1, 0xC0004000U));
    ba.n = 0;
    wr(2, PCIR_BAR(2), 4, 0xFFFFFFFF);                         /* sizing: no move */
    wr(2, PCIR_BAR(2), 4, 0xC0004000);
    TEST_ASSERT(ba.n == 0);
    wr(2, PCIR_BAR(2), 4, 0xD0000000);
    TEST_ASSERT(ba.n == 2 && ba_is(0, 2, 0, 0xC0004000U) && ba_is(1, 2, 1, 0xD0000000U));
    ba.n = 0;
    wr(2, PCIR_COMMAND, 2, 0);
    TEST_ASSERT(ba.n == 2 && ba_is(0, 0, 0, 0xC0000000U) && ba_is(1, 2, 0, 0xD0000000U));
    wr(2, PCIR_BAR(2), 4, 0xE0000000);                         /* moved while off: silent */
    TEST_ASSERT(ba.n == 2);
    wr(2, PCIR_COMMAND, 2, PCIM_CMD_MEMEN);
    TEST_ASSERT(ba.n == 4 && ba_is(2, 0, 1, 0xC0000000U) && ba_is(3, 2, 1, 0xE0000000U));
    ba.n = 0;
    wr(2, PCIR_BAR(0), 4, 0xE0000000);                         /* onto BAR2: refused */
    TEST_ASSERT(ba.n == 1 && ba_is(0, 0, 0, 0xC0000000U) && !d->bar[0].decoded);
    /* The clash is over once BAR2 moves away: BAR0 decodes where it is
     * (Linux moves BARs one register at a time, so two overlap for a while). */
    ba.n = 0;
    wr(2, PCIR_BAR(2), 4, 0xF0000000);
    TEST_ASSERT(ba.n == 3 && ba_is(0, 2, 0, 0xE0000000U) && ba_is(1, 2, 1, 0xF0000000U) &&
                ba_is(2, 0, 1, 0xE0000000U) && d->bar[0].decoded);
    /* Likewise when the device in the way stops decoding. */
    struct pci_vdev *e = NULL;
    TEST_ASSERT(pci_emul_add(NULL, 3, &h_ops, "one", &e) == 0);
    wr(3, PCIR_BAR(0), 4, 0xF0000000);
    TEST_ASSERT(!e->bar[0].decoded);
    ba.n = 0;
    wr(2, PCIR_COMMAND, 2, 0);
    TEST_ASSERT(e->bar[0].decoded && ba.n == 3 && ba_is(2, 0, 1, 0xF0000000U));
    init_pci(NULL, 0, 0);                                      /* a new bus drops them */
    TEST_ASSERT(ba.n == 4 && ba_is(3, 0, 0, 0xF0000000U));
}

/* The guest's reset (pci_reset_all): each device's vdev_reset, then its
 * configuration space, BARs, MSI-X and INTx as pci_vm_created found them,
 * then vdev_vm_created again. A BAR the old guest moved onto another's
 * home comes back with it; a line left high, its LOW refused by the reset
 * VM, is sent HIGH again at the next assert. */
static int r_resets, r_created, r_order;

static void r_reset(struct vmctx *ctx, struct pci_vdev *pi)
{
    (void)ctx; (void)pi;
    r_resets++;
    r_order = r_order * 10 + 1;
}

static void r_vm_created(struct vmctx *ctx, struct pci_vdev *pi)
{
    (void)ctx; (void)pi;
    r_created++;
    r_order = r_order * 10 + 2;
}

static int r_init(struct vmctx *ctx, struct pci_vdev *pi, char *opts)
{
    (void)ctx; (void)opts;
    return pci_emul_alloc_bar(pi, 0, PCIBAR_MEM32, 0x100) != 0 || pci_emul_add_msixcap(pi, 2, 4) != 0 ||
           pci_lintr_request(pi) != 0 ? -EIO : 0;
}

static void bus_reset(void)
{
    static struct pci_vdev_ops r_ops = {
        .class_name = "r", .vdev_init = r_init, .vdev_barread = t_barread,
        .vdev_vm_created = r_vm_created, .vdev_reset = r_reset,
    };
    static uint8_t home[2][PCI_REGMAX + 1];
    struct pci_vdev *d = NULL, *e = NULL;
    uint64_t h0, h1;
    int mc;

    init_pci(NULL, 0xC0000000U, 0xFEC00000U);
    memset(&line, 0, sizeof(line));
    TEST_ASSERT(pci_emul_add(NULL, 1, &r_ops, NULL, &d) == 0 && pci_emul_add(NULL, 2, &r_ops, NULL, &e) == 0);
    if (d == NULL || e == NULL)
        return;
    pci_vm_created(NULL);
    TEST_ASSERT(r_created == 2 && r_resets == 0);
    memcpy(home[0], d->cfgdata, sizeof(home[0]));
    memcpy(home[1], e->cfgdata, sizeof(home[1]));
    h0 = d->bar[0].addr;
    h1 = e->bar[0].addr;
    mc = d->msix.capoff;
    /* the old guest: d's BAR0 away and e's onto its home, d's MSI-X on
     * with vector 0 aimed and unmasked, one pending under the function
     * mask, d's line high and the interrupt line register rewritten */
    wr(1, PCIR_BAR(0), 4, 0xD0000000U);
    wr(2, PCIR_BAR(0), 4, (uint32_t)h0);
    TEST_ASSERT(e->bar[0].decoded && mmio(h0) == (uint32_t)BV(0, 0));
    wr(1, mc + 2, 2, PCIM_MSIXCTRL_MSIX_ENABLE | PCIM_MSIXCTRL_FUNCTION_MASK);
    pci_emul_msix_twrite(d, 0, 4, 0x08020040);
    pci_emul_msix_twrite(d, 12, 4, 0);
    pci_generate_msix(d, 0);
    TEST_ASSERT(d->msix.enabled && d->msix.pba == 1);
    wr(1, PCIR_INTLINE, 1, 3);
    pci_lintr_assert(d);
    TEST_ASSERT(line.n == 1 && line.op == HV_HSM_IRQLINE_HIGH);
    /* the reset: the VM's vCPUs off, its DM lines released */
    line.rc = -19;
    pci_lintr_deassert(d);
    r_order = 0;
    pci_reset_all();
    line.rc = 0;
    TEST_ASSERT(r_resets == 2 && r_created == 4 && r_order == 1122);
    TEST_ASSERT(memcmp(d->cfgdata, home[0], sizeof(home[0])) == 0 &&
                memcmp(e->cfgdata, home[1], sizeof(home[1])) == 0);
    TEST_ASSERT(d->bar[0].addr == h0 && d->bar[0].decoded && e->bar[0].addr == h1 && e->bar[0].decoded &&
                mmio(0xD0000000U) == ~0ULL && mmio(h0) == (uint32_t)BV(0, 0));
    TEST_ASSERT(!d->msix.enabled && !d->msix.function_mask && d->msix.pba == 0 && d->msix.table[0].addr == 0 &&
                d->msix.table[0].vector_control == PCIM_MSIX_VCTRL_MASK);
    TEST_ASSERT(rd(1, PCIR_INTLINE, 1) == 17 && (rd(1, PCIR_STATUS, 2) & PCIM_STATUS_INTxSTATE) == 0);
    pci_lintr_assert(d);
    TEST_ASSERT(line.n == 3 && line.op == HV_HSM_IRQLINE_HIGH);
    init_pci(NULL, 0, 0);
}

int main(void)
{
    init_pci(NULL, 0xC0000000U, 0xFEC00000U);
    hostbridge();
    no_device();
    bars();
    window();
    caps();
    shared_line();
    baraddr();
    bus_reset();
    printf("pci_core %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
