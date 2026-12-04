/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-016: the ivshmem-plain device on the PCI core, on the arm64 bus
 * window -- options and sizes, identity, BAR sizes, BAR0's registers, BAR2
 * served from the shared memory object (which a peer here maps as the
 * Service VM would), the guest's bad accesses, and a BAR2 move. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "host_test.h"
#include "guest_layout.h"
#include "ivshmem.h"
#include "mem.h"

int tests_run;
int tests_failed;

uint32_t pci_intx_gsi(int slot, int pin) { return (uint32_t)(slot + pin); }
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    return 0;
}

static char name[64], path[64], opts[96];

static uint32_t rd(int slot, int coff)
{
    uint32_t v = 0;

    emulate_pci_cfgrw(NULL, 0, 1, 0, slot, 0, coff, 4, &v);
    return v;
}

static void wr(int slot, int coff, uint32_t v)
{
    emulate_pci_cfgrw(NULL, 0, 0, 0, slot, 0, coff, 4, &v);
}

/* A guest access through the MMIO table: the value, or ~0 if nothing
 * decodes the address. */
static uint64_t gread(uint64_t addr, int size)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = addr, .size = (unsigned)size };

    return emulate_mem(NULL, &r) == 0 ? r.value : ~0ULL;
}

static int gwrite(uint64_t addr, int size, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = addr, .size = (unsigned)size,
                               .value = v };

    return emulate_mem(NULL, &r);
}

static int add(int slot, const char *o, struct pci_vdev **d)
{
    snprintf(opts, sizeof(opts), "%s", o);
    return pci_emul_add(NULL, slot, &pci_ops_ivshmem, opts, d);
}

static void options(void)
{
    char o[96];
    static const char *bad[] = {
        "", ",4096", "a/b,4096", "%s,4095", "%s,0x800", "%s,0x3000", "%s,0x40000000",
        "%s,0", "%s,-4096", "%s,4096x", "%s,", "%s,0x10000000000001000",
    };

    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(o, sizeof(o), bad[i], name);
        TEST_ASSERT(add(1, o, NULL) == -EINVAL);
    }
    /* None of them created the object or kept the slot. */
    TEST_ASSERT(shm_open(path, O_RDONLY, 0) < 0 && errno == ENOENT);
    TEST_ASSERT(rd(1, 0) == 0xFFFFFFFFU);
    /* 512 MiB is a valid size but no 512 MiB-aligned place fits the arm64
     * window: refused before any object exists. */
    snprintf(o, sizeof(o), "%s,0x20000000", name);
    TEST_ASSERT(add(1, o, NULL) == -ENOSPC);
    TEST_ASSERT(shm_open(path, O_RDONLY, 0) < 0 && errno == ENOENT);
}

static void device(void)
{
    struct pci_vdev *d = NULL, *e = NULL;
    unsigned long long r, w, bad;
    volatile uint32_t *peer;
    uint64_t b0, b2;
    int fd;

    /* The default size, 1 MiB; this DM creates the object. */
    TEST_ASSERT(add(1, name, &d) == 0 && d != NULL);
    fd = shm_open(path, O_RDWR, 0);
    TEST_ASSERT(fd >= 0 && lseek(fd, 0, SEEK_END) == 0x100000);
    peer = mmap(NULL, 0x100000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    TEST_ASSERT(peer != MAP_FAILED);
    close(fd);

    /* Identity: 1af4:1110, revision 1, class 05 / 00, header type 0, no
     * interrupt pin, no capabilities. */
    TEST_ASSERT(rd(1, 0x00) == 0x11101AF4U && rd(1, 0x08) == 0x05000001U);
    TEST_ASSERT(rd(1, 0x0c) == 0 && rd(1, PCIR_INTLINE) == 0 && rd(1, 0x04) == PCIM_CMD_MEMEN);

    /* BARs: 0 is 256 bytes (32-bit), 1 none, 2/3 the 1 MiB 64-bit memory. */
    b0 = rd(1, PCIR_BAR(0));
    b2 = rd(1, PCIR_BAR(2)) & ~0xFULL;
    TEST_ASSERT(b0 == GUEST_PCI_MMIO && b2 == GUEST_PCI_MMIO + 0x100000 && rd(1, PCIR_BAR(3)) == 0);
    for (int i = 0; i < 6; i++)
        wr(1, PCIR_BAR(i), 0xFFFFFFFF);
    TEST_ASSERT(rd(1, PCIR_BAR(0)) == 0xFFFFFF00U && rd(1, PCIR_BAR(1)) == 0 &&
                rd(1, PCIR_BAR(2)) == 0xFFF00004U && rd(1, PCIR_BAR(3)) == 0xFFFFFFFFU &&
                rd(1, PCIR_BAR(4)) == 0 && rd(1, PCIR_BAR(5)) == 0);
    wr(1, PCIR_BAR(0), (uint32_t)b0);
    wr(1, PCIR_BAR(2), (uint32_t)b2);
    wr(1, PCIR_BAR(3), 0);

    /* BAR0: IntrMask, IntrStatus and IVPosition read 0, the doorbell and
     * the rest all ones; writes change nothing. */
    TEST_ASSERT(gread(b0, 4) == 0 && gread(b0 + 4, 4) == 0 && gread(b0 + 8, 4) == 0);
    TEST_ASSERT(gread(b0 + 0xc, 4) == 0xFFFFFFFFU && gread(b0 + 0xfc, 4) == 0xFFFFFFFFU);
    TEST_ASSERT(gwrite(b0, 4, 0xFFFFFFFF) == 0 && gwrite(b0 + 0xc, 4, 0x10001) == 0);
    TEST_ASSERT(gread(b0, 4) == 0 && gread(b0 + 0x100, 4) == ~0ULL);

    /* BAR2 is the object: the peer's words read through it at every
     * width, its first and last word included, and the guest's writes land
     * in the peer's view. */
    peer[0] = 0x45505948;                       /* "HYPE" */
    peer[1] = 0x4D485352;
    peer[0x3FFFF] = 0xCAFEF00D;
    TEST_ASSERT(gread(b2, 4) == 0x45505948U && gread(b2 + 0xFFFFC, 4) == 0xCAFEF00DU);
    TEST_ASSERT(gread(b2, 8) == 0x4D48535245505948ULL && gread(b2 + 1, 1) == 0x59 &&
                gread(b2 + 2, 2) == 0x4550);
    TEST_ASSERT(gwrite(b2 + 0x80000, 4, 0x12345678) == 0 && peer[0x20000] == 0x12345678U);
    TEST_ASSERT(gwrite(b2 + 0xFFFF8, 8, 0x1122334455667788ULL) == 0 &&
                peer[0x3FFFE] == 0x55667788U && peer[0x3FFFF] == 0x11223344U);
    TEST_ASSERT(gwrite(b2 + 0x80001, 1, 0xAB) == 0 && peer[0x20000] == 0x1234AB78U);
    TEST_ASSERT(gread(b2 + 0x100000, 4) == ~0ULL);  /* past BAR2: nothing decodes it */
    ivshmem_counts(d, &r, &w, &bad);
    TEST_ASSERT(r == 6 && w == 4 && bad == 0);   /* the 8-byte ones as two halves */

    /* The guest is untrusted: a misaligned access, a bad width or one
     * outside the memory reads all ones and writes nothing. The core keeps
     * guest accesses inside the BAR; the device checks again. */
    TEST_ASSERT(gread(b2 + 2, 4) == 0xFFFFFFFFU && gwrite(b2 + 2, 4, 0) == 0 &&
                peer[0] == 0x45505948U && peer[1] == 0x4D485352U);
    TEST_ASSERT(gread(b2 + 1, 2) == 0xFFFFU);
    TEST_ASSERT(pci_ops_ivshmem.vdev_barread(NULL, 0, d, 2, 0x100000, 4) == ~0ULL);
    TEST_ASSERT(pci_ops_ivshmem.vdev_barread(NULL, 0, d, 2, 0xFFFFE, 4) == ~0ULL);
    TEST_ASSERT(pci_ops_ivshmem.vdev_barread(NULL, 0, d, 2, ~0ULL - 3, 4) == ~0ULL);
    TEST_ASSERT(pci_ops_ivshmem.vdev_barread(NULL, 0, d, 2, 0, 3) == ~0ULL);
    TEST_ASSERT(pci_ops_ivshmem.vdev_barread(NULL, 0, d, 2, 0, 16) == ~0ULL);
    pci_ops_ivshmem.vdev_barwrite(NULL, 0, d, 2, 0x100000, 4, 0);
    pci_ops_ivshmem.vdev_barwrite(NULL, 0, d, 2, ~0ULL - 3, 4, 0);
    pci_ops_ivshmem.vdev_barwrite(NULL, 0, d, 2, 0xFFFFC, 8, 0);
    TEST_ASSERT(peer[0x3FFFF] == 0x11223344U);
    ivshmem_counts(d, &r, &w, &bad);
    TEST_ASSERT(r == 6 && w == 4 && bad == 11);

    /* Linux's reassignment at boot (pci_std_update_resource): BAR2 to
     * where BAR0 is -- decoding off around the 64-bit write -- then BAR0
     * away. BAR2 lost the clash at first and decodes once BAR0 leaves. */
    wr(1, PCIR_COMMAND, 0);
    wr(1, PCIR_BAR(2), (uint32_t)b0);
    wr(1, PCIR_BAR(3), 0);
    wr(1, PCIR_COMMAND, PCIM_CMD_MEMEN);
    TEST_ASSERT(!d->bar[2].decoded && gread(b0, 4) == 0);
    wr(1, PCIR_BAR(0), (uint32_t)b2);
    TEST_ASSERT(d->bar[2].decoded && gread(b0, 4) == 0x45505948U && gread(b2 + 0xc, 4) == 0xFFFFFFFFU);
    b0 = b2;
    b2 = GUEST_PCI_MMIO;

    /* The guest moves BAR2: the memory answers at the new place only. */
    wr(1, PCIR_BAR(2), 0x20000000);
    TEST_ASSERT(d->bar[2].addr == 0x20000000U && gread(b2, 4) == ~0ULL &&
                gread(0x20000000, 4) == 0x45505948U && gread(0x200FFFFC, 4) == 0x11223344U);
    wr(1, PCIR_COMMAND, 0);                     /* decoding off: nowhere */
    TEST_ASSERT(gread(0x20000000, 4) == ~0ULL && gread(b0, 4) == ~0ULL);
    wr(1, PCIR_COMMAND, PCIM_CMD_MEMEN);
    TEST_ASSERT(gread(0x20000000, 4) == 0x45505948U && gread(b0 + 0xc, 4) == 0xFFFFFFFFU);

    /* A second device on the same object shares the memory; one asking
     * for another size is refused. */
    snprintf(opts, sizeof(opts), "%s,0x2000", name);
    TEST_ASSERT(pci_emul_add(NULL, 2, &pci_ops_ivshmem, opts, NULL) == -EINVAL);
    snprintf(opts, sizeof(opts), "%s,1048576", name);
    TEST_ASSERT(pci_emul_add(NULL, 2, &pci_ops_ivshmem, opts, &e) == 0);
    TEST_ASSERT(gwrite(e->bar[2].addr + 0x40, 4, 0x600DF00D) == 0 &&
                gread(0x20000040, 4) == 0x600DF00DU && peer[0x10] == 0x600DF00DU);
    munmap((void *)peer, 0x100000);
}

int main(void)
{
    snprintf(name, sizeof(name), "ivshmem-test-%d", (int)getpid());
    snprintf(path, sizeof(path), "/%s", name);
    init_pci(NULL, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    options();
    init_pci(NULL, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    device();
    shm_unlink(path);
    printf("ivshmem %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
