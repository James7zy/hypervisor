/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * DM-016: ivshmem-plain (QEMU docs/specs/ivshmem-spec.rst), the dm-land
 * half of ACRN's devicemodel/hw/pci/ivshmem.c: 1af4:1110, class 0500,
 * BAR0 the 256-byte register block, BAR2 (64-bit) the shared memory -- a
 * POSIX shared memory object any Service VM process can map too. No
 * doorbell, interrupts or MSI-X (no BAR1): IntrMask, IntrStatus and
 * IVPosition read 0 as in ACRN, the rest of BAR0 all ones, writes to it
 * are dropped.
 *
 * ponytail: BAR2 is trapped, not mapped into the guest -- every guest
 * access is an io_req round trip served from our mapping (an 8-byte one
 * as two 4-byte halves, the core's split), and guest atomics (LDXR/STXR,
 * LSE) on BAR2 do not work across the trap. Mapping it needs a MAP window
 * outside the guest's RAM and several HSM regions per VM (ADR-0038 rule
 * 4; H-284): on a throughput or atomics need, map and unmap in
 * ivshmem_baraddr.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "ivshmem.h"

#define IVSHMEM_VENDOR_ID  0x1af4
#define IVSHMEM_DEVICE_ID  0x1110
#define IVSHMEM_CLASS      0x05     /* memory controller; subclass 0, RAM */
#define IVSHMEM_REV        0x01
#define IVSHMEM_REG_BAR    0
#define IVSHMEM_MEM_BAR    2
#define IVSHMEM_REG_SIZE   0x100
#define IVSHMEM_IRQ_MASK   0x00
#define IVSHMEM_IRQ_STATUS 0x04
#define IVSHMEM_IV_POS     0x08

struct ivshmem {
    volatile uint8_t *mem;
    uint64_t size;
    unsigned long long reads, writes, refused;
};

/* An access the guest may make to the memory: 1, 2, 4 or 8 bytes,
 * aligned, inside it. The guest is untrusted; the core already keeps an
 * access inside the BAR, this keeps it inside our mapping. */
static int mem_ok(struct pci_vdev *d, struct ivshmem *s, uint64_t off, int size)
{
    if ((size == 1 || size == 2 || size == 4 || size == 8) && off % (uint64_t)size == 0 &&
        off < s->size && (uint64_t)size <= s->size - off)
        return 1;
    if (s->refused++ == 0)
        fprintf(stderr, "dm: %s refused a %d-byte access at BAR2 + 0x%llx\n", d->name, size,
                (unsigned long long)off);
    return 0;
}

static uint64_t ivshmem_barread(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int baridx,
                                uint64_t off, int size)
{
    struct ivshmem *s = d->arg;
    volatile uint8_t *p;

    (void)ctx; (void)vcpu;
    if (baridx == IVSHMEM_REG_BAR)
        return off == IVSHMEM_IRQ_MASK || off == IVSHMEM_IRQ_STATUS || off == IVSHMEM_IV_POS ?
               0 : ~0ULL;
    if (baridx != IVSHMEM_MEM_BAR || !mem_ok(d, s, off, size))
        return ~0ULL;
    s->reads++;
    p = s->mem + off;
    switch (size) {
    case 1: return *p;
    case 2: return *(volatile uint16_t *)p;
    case 4: return *(volatile uint32_t *)p;
    default: return *(volatile uint64_t *)p;
    }
}

static void ivshmem_barwrite(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int baridx,
                             uint64_t off, int size, uint64_t value)
{
    struct ivshmem *s = d->arg;
    volatile uint8_t *p;

    (void)ctx; (void)vcpu;
    if (baridx != IVSHMEM_MEM_BAR || !mem_ok(d, s, off, size))
        return;
    s->writes++;
    p = s->mem + off;
    switch (size) {
    case 1: *p = (uint8_t)value; break;
    case 2: *(volatile uint16_t *)p = (uint16_t)value; break;
    case 4: *(volatile uint32_t *)p = (uint32_t)value; break;
    default: *(volatile uint64_t *)p = value; break;
    }
}

/* Where the guest put the memory: a log line. H-284 maps it here. */
static void ivshmem_baraddr(struct vmctx *ctx, struct pci_vdev *d, int baridx, int enabled,
                            uint64_t address)
{
    (void)ctx;
    if (baridx == IVSHMEM_MEM_BAR && enabled)
        printf("dm: %s BAR2 at 0x%llx\n", d->name, (unsigned long long)address);
}

/* "name[,size]" -> /name and the size; 0 or -EINVAL. */
static int parse(const char *opts, char *path, size_t cap, uint64_t *size)
{
    const char *comma = opts != NULL ? strchr(opts, ',') : NULL;
    size_t len = opts == NULL ? 0 : comma != NULL ? (size_t)(comma - opts) : strlen(opts);
    char *end;

    if (len == 0 || len + 2 > cap || memchr(opts, '/', len) != NULL)
        return -EINVAL;
    path[0] = '/';
    memcpy(path + 1, opts, len);
    path[len + 1] = '\0';
    *size = IVSHMEM_SIZE_DEFAULT;
    if (comma != NULL) {
        errno = 0;
        *size = strtoull(comma + 1, &end, 0);
        if (errno != 0 || end == comma + 1 || *end != '\0' || comma[1] == '-')
            return -EINVAL;
    }
    if (*size < IVSHMEM_SIZE_MIN || *size > IVSHMEM_SIZE_MAX || (*size & (*size - 1)) != 0)
        return -EINVAL;
    return 0;
}

/* Open `path` -- or create it, `size` bytes -- and map it; 0 or -errno.
 * The object stays when we exit, as in ACRN: a peer, or this DM run
 * again, finds the same memory. */
static int shm_attach(struct ivshmem *s, const char *path, uint64_t size)
{
    struct stat st;
    int created = 1, rc = 0;
    int fd = shm_open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    void *p;

    if (fd < 0 && errno == EEXIST) {
        created = 0;
        fd = shm_open(path, O_RDWR, 0600);
    }
    if (fd < 0)
        return -errno;
    if (created ? ftruncate(fd, (off_t)size) != 0 : fstat(fd, &st) != 0)
        rc = -errno;
    else if (!created && (uint64_t)st.st_size != size)
        rc = -EINVAL;
    if (rc == 0) {
        p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            rc = -errno;
        } else {
            s->mem = p;
            s->size = size;
        }
    }
    close(fd);
    if (rc != 0 && created)
        shm_unlink(path);
    return rc;
}

static int ivshmem_init(struct vmctx *ctx, struct pci_vdev *d, char *opts)
{
    char path[256];
    uint64_t size;
    struct ivshmem *s;
    int rc = parse(opts, path, sizeof(path), &size);

    (void)ctx;
    if (rc != 0)
        return rc;
    s = calloc(1, sizeof(*s));
    if (s == NULL)
        return -ENOMEM;
    d->arg = s;
    pci_set_cfgdata16(d, PCIR_VENDOR, IVSHMEM_VENDOR_ID);
    pci_set_cfgdata16(d, PCIR_DEVICE, IVSHMEM_DEVICE_ID);
    pci_set_cfgdata8(d, PCIR_REVID, IVSHMEM_REV);
    pci_set_cfgdata8(d, PCIR_CLASS, IVSHMEM_CLASS);
    /* The BARs first: one that does not fit leaves no object behind. */
    if ((rc = pci_emul_alloc_bar(d, IVSHMEM_REG_BAR, PCIBAR_MEM32, IVSHMEM_REG_SIZE)) != 0 ||
        (rc = pci_emul_alloc_bar(d, IVSHMEM_MEM_BAR, PCIBAR_MEM64, size)) != 0 ||
        (rc = shm_attach(s, path, size)) != 0) {
        free(s);
        d->arg = NULL;
    }
    return rc;
}

void ivshmem_counts(const struct pci_vdev *dev, unsigned long long *reads,
                    unsigned long long *writes, unsigned long long *refused)
{
    const struct ivshmem *s = dev->arg;

    *reads = s->reads;
    *writes = s->writes;
    *refused = s->refused;
}

struct pci_vdev_ops pci_ops_ivshmem = {
    .class_name    = "ivshmem",
    .vdev_init     = ivshmem_init,
    .vdev_barwrite = ivshmem_barwrite,
    .vdev_barread  = ivshmem_barread,
    .vdev_baraddr  = ivshmem_baraddr,
};
