/* SPDX-License-Identifier: BSD-3-Clause */
/* the ivshmem-plain device on the PCI core, on the arm64 bus
 * window -- options and sizes, identity, BAR sizes, BAR0's registers.
 * BAR2 is the shared memory object (which a peer here maps as the
 * Service VM would) mapped into the VM: the window and the first mapping
 * at creation, then pause / unmap / map / resume as the guest moves BAR2
 * or turns decoding off, and failures that leave it trapped.
 * where the arch takes MSIs, the doorbell's MSI-X -- capability,
 * table, masking, the PBA, and what goes to the hypervisor. */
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

static bool msix_on;
static int msi_rc, msis;
static uint64_t msi_addr;
static uint32_t msi_data, msi_devid;

bool pci_msix_supported(void) { return msix_on; }
int vm_inject_msi(struct vmctx *ctx, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)ctx;
    msis++;
    msi_addr = addr;
    msi_data = data;
    msi_devid = devid;
    return msi_rc;
}
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    return 0;
}

static char name[64], path[64], opts[96];

/* the HSM calls ivshmem and the core make, in order: P pause, R
 * resume, W window, M map, U unmap (address in hex); the next answers. */
static char calls[512];
static int pause_rc, map_rc;
static void *mapped_vma;

static void call(const char *fmt, unsigned long long a)
{
    size_t n = strlen(calls);

    snprintf(calls + n, sizeof(calls) - n, fmt, a);
}
int vm_pause_quiesced(struct vmctx *ctx) { (void)ctx; call("P ", 0); return pause_rc; }
int vm_resume(struct vmctx *ctx) { (void)ctx; call("R ", 0); return 0; }
int vm_set_mmio_window(struct vmctx *ctx, uint64_t base, uint64_t size)
{
    (void)ctx;
    call("W%llx", base);
    call("+%llx ", size);
    return 0;
}
int vm_map_memseg_vma(struct vmctx *ctx, size_t len, uint64_t gpa, void *vma)
{
    (void)ctx;
    call("M%llx", gpa);
    call("+%llx ", len);
    mapped_vma = vma;
    return map_rc;
}
int vm_unmap_memseg(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    call("U%llx", gpa);
    call("+%llx ", len);
    return 0;
}

/* calls[] is `want`; then empty it. */
static int called(const char *want)
{
    int ok = strcmp(calls, want) == 0;

    if (!ok)
        printf("calls \"%s\", want \"%s\"\n", calls, want);
    calls[0] = '\0';
    return ok;
}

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

/* The DM has no device deinit: a device's state lives until exit, though
 * init_pci frees its vdev between the cases here (volatile: kept stores). */
static void *volatile state[PCI_SLOTMAX + 1];

static int add(int slot, const char *o, struct pci_vdev **d)
{
    int rc;

    snprintf(opts, sizeof(opts), "%s", o);
    rc = pci_emul_add(NULL, slot, &pci_ops_ivshmem, opts, d);
    if (rc == 0 && d != NULL)
        state[slot] = (*d)->arg;
    return rc;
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
    unsigned long long maps, unmaps, traps;
    char o[96];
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

    /* Before the VM exists nothing is mapped: BAR2 accesses reach us,
     * read all ones, write nothing, and are counted. */
    peer[0] = 0x45505948;                       /* "HYPE" */
    TEST_ASSERT(called("") && gread(b2, 4) == 0xFFFFFFFFU && gread(b2, 8) == ~0ULL &&
                gwrite(b2 + 0x80000, 4, 0x12345678) == 0 && peer[0x20000] == 0);
    TEST_ASSERT(gread(b2 + 0x100000, 4) == ~0ULL);  /* past BAR2: nothing decodes it */
    ivshmem_counts(d, &maps, &unmaps, &traps);
    TEST_ASSERT(maps == 0 && unmaps == 0 && traps == 4);   /* the 8-byte one as two halves */

    /* The VM is created: the bus's window, then BAR2 where it decodes, no
     * pause (it has not run). What is mapped is the object itself. */
    pci_vm_created(NULL);
    TEST_ASSERT(called("W10000000+2f000000 M10100000+100000 "));
    TEST_ASSERT(mapped_vma != NULL && ((volatile uint32_t *)mapped_vma)[0] == 0x45505948U);
    ((volatile uint32_t *)mapped_vma)[0x3FFFF] = 0xCAFEF00D;
    TEST_ASSERT(peer[0x3FFFF] == 0xCAFEF00DU);

    /* Linux's reassignment at boot (pci_std_update_resource): BAR2 to
     * where BAR0 is -- decoding off around the 64-bit write -- then BAR0
     * away. Decoding off unmaps BAR2 (paused); it lost the clash at first,
     * and is mapped once BAR0 leaves. */
    wr(1, PCIR_COMMAND, 0);
    TEST_ASSERT(called("P U10100000+100000 R "));
    wr(1, PCIR_BAR(2), (uint32_t)b0);
    wr(1, PCIR_BAR(3), 0);
    wr(1, PCIR_COMMAND, PCIM_CMD_MEMEN);
    TEST_ASSERT(!d->bar[2].decoded && gread(b0, 4) == 0 && called(""));
    wr(1, PCIR_BAR(0), (uint32_t)b2);
    TEST_ASSERT(d->bar[2].decoded && gread(b2 + 0xc, 4) == 0xFFFFFFFFU &&
                called("P M10000000+100000 R "));
    b0 = b2;
    b2 = GUEST_PCI_MMIO;

    /* The guest moves BAR2: out at the old place, in at the new, each
     * paused; the same place again changes nothing. */
    wr(1, PCIR_BAR(2), 0x20000000);
    TEST_ASSERT(d->bar[2].addr == 0x20000000U &&
                called("P U10000000+100000 R P M20000000+100000 R "));
    wr(1, PCIR_BAR(2), 0x20000000);
    TEST_ASSERT(called(""));

    /* A refused map leaves BAR2 unmapped -- its accesses trap and are
     * counted -- and the next decode tries again. */
    map_rc = -EINVAL;
    wr(1, PCIR_COMMAND, 0);
    wr(1, PCIR_COMMAND, PCIM_CMD_MEMEN);
    TEST_ASSERT(called("P U20000000+100000 R P M20000000+100000 R "));
    TEST_ASSERT(gread(0x20000000, 4) == 0xFFFFFFFFU && gwrite(0x20000000, 4, 0) == 0 &&
                peer[0] == 0x45505948U);
    map_rc = 0;
    wr(1, PCIR_COMMAND, 0);
    TEST_ASSERT(called(""));                     /* nothing mapped, nothing to undo */
    wr(1, PCIR_COMMAND, PCIM_CMD_MEMEN);
    TEST_ASSERT(called("P M20000000+100000 R "));
    /* A VM that does not quiesce is not edited, only resumed. */
    pause_rc = -ETIMEDOUT;
    wr(1, PCIR_COMMAND, 0);
    TEST_ASSERT(called("P R "));
    pause_rc = 0;
    wr(1, PCIR_COMMAND, PCIM_CMD_MEMEN);
    TEST_ASSERT(called(""));                     /* still mapped there */
    ivshmem_counts(d, &maps, &unmaps, &traps);
    TEST_ASSERT(maps == 4 && unmaps == 3 && traps == 6);

    /* A second device on the same object shares the memory; one asking
     * for another size is refused. */
    snprintf(o, sizeof(o), "%s,0x2000", name);
    TEST_ASSERT(add(2, o, NULL) == -EINVAL);
    snprintf(o, sizeof(o), "%s,1048576", name);
    TEST_ASSERT(add(2, o, &e) == 0);
    pci_vm_created(NULL);
    snprintf(o, sizeof(o), "W10000000+2f000000 M%llx+100000 ", (unsigned long long)e->bar[2].addr);
    TEST_ASSERT(called(o));
    ((volatile uint32_t *)mapped_vma)[0x10] = 0x600DF00D;
    TEST_ASSERT(peer[0x10] == 0x600DF00DU);
    munmap((void *)peer, 0x100000);
}

/* ivshmem-doorbell's one MSI-X vector in BAR1 (arm64). */
static void msix(void)
{
    struct pci_vdev *d = NULL;
    uint64_t b0, b1;

    msix_on = true;
    TEST_ASSERT(add(3, name, &d) == 0);
    b0 = rd(3, PCIR_BAR(0));
    b1 = rd(3, PCIR_BAR(1));
    /* BAR1 4 KiB after BAR0; BAR2 where it was; the capability at 0x40:
     * one vector, table BAR1 + 0, PBA BAR1 + 0x800, MSI-X off. */
    TEST_ASSERT(b1 == b0 + 0x1000 && (rd(3, PCIR_BAR(2)) & ~0xFU) == b0 + 0x100000);
    TEST_ASSERT((rd(3, 0x04) >> 16 & PCIM_STATUS_CAPPRESENT) && rd(3, PCIR_CAP_PTR) == 0x40);
    TEST_ASSERT(rd(3, 0x40) == 0x11 && rd(3, 0x44) == 1 && rd(3, 0x48) == 0x801);
    TEST_ASSERT(d->msix.capoff == 0x40 && gread(b1 + 12, 4) == 1);    /* masked */

    /* Off: a doorbell to ourselves sends nothing and is not remembered. */
    msis = 0;
    TEST_ASSERT(gwrite(b0 + 0xc, 4, 0) == 0 && msis == 0 && gread(b1 + 0x800, 4) == 0);
    /* Linux's order: entry, enable, unmask. */
    gwrite(b1, 4, 0x08090040);
    gwrite(b1 + 4, 4, 0);
    gwrite(b1 + 8, 4, 7);
    TEST_ASSERT(gread(b1, 8) == 0x08090040ULL && gread(b1 + 8, 4) == 7);
    wr(3, 0x40, 0x8000U << 16);                     /* Enable; the ID bytes are read-only */
    TEST_ASSERT(d->msix.enabled && rd(3, 0x40) == (0x8000U << 16 | 0x11));
    gwrite(b0 + 0xc, 4, 0);                          /* masked: pending */
    TEST_ASSERT(msis == 0 && gread(b1 + 0x800, 4) == 1);
    gwrite(b1 + 12, 4, 0);                           /* unmask: sent */
    TEST_ASSERT(msis == 1 && msi_addr == 0x08090040ULL && msi_data == 7 &&
                msi_devid == 3 << 3 && gread(b1 + 0x800, 4) == 0);
    gwrite(b0 + 0xc, 4, 0);
    TEST_ASSERT(msis == 2);
    /* Another peer, a vector it does not have, a short write: nothing. */
    gwrite(b0 + 0xc, 4, 1U << 16);
    gwrite(b0 + 0xc, 4, 1);
    gwrite(b0 + 0xc, 2, 0);
    TEST_ASSERT(msis == 2);
    /* Function Mask holds it; clearing it sends it. */
    wr(3, 0x40, 0xC000U << 16);
    gwrite(b0 + 0xc, 4, 0);
    TEST_ASSERT(msis == 2 && d->msix.pba == 1);
    wr(3, 0x40, 0x8000U << 16);
    TEST_ASSERT(msis == 3 && d->msix.pba == 0);
    /* The hypervisor drops one (its tables do not translate it): counted. */
    msi_rc = -ENODEV;
    gwrite(b0 + 0xc, 4, 0);
    msi_rc = 0;
    TEST_ASSERT(msis == 4 && d->msix.sent == 3 && d->msix.refused == 1);
    msix_on = false;
}

int main(void)
{
    snprintf(name, sizeof(name), "ivshmem-test-%d", (int)getpid());
    snprintf(path, sizeof(path), "/%s", name);
    init_pci(NULL, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    options();
    init_pci(NULL, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    device();
    init_pci(NULL, GUEST_PCI_MMIO, GUEST_PCI_MMIO_END);
    msix();
    shm_unlink(path);
    printf("ivshmem %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
