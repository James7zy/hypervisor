/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * ivshmem-plain (QEMU docs/specs/ivshmem-spec.rst), the dm-land
 * half of ACRN's devicemodel/hw/pci/ivshmem.c: 1af4:1110, class 0500,
 * BAR0 the 256-byte register block, BAR2 (64-bit) the shared memory -- a
 * POSIX shared memory object any Service VM process can map too.
 * IntrMask, IntrStatus and IVPosition read 0 as in ACRN, the rest of BAR0
 * all ones, writes to it are dropped -- but for the doorbell: where
 * the arch delivers MSIs (pci_msix_supported: both do) the device is
 * ivshmem-doorbell with one MSI-X vector in BAR1, and a Doorbell write
 * (BAR0 0x0C: peer << 16 | vector) naming this peer, IVPosition 0, sends
 * that vector -- a loopback, the only peer there is.
 * ponytail: one peer; ringing another VM needs the peers' doorbells
 * (ACRN's ivshmem-server or its hv-land doorbell) -- the next ivshmem user.
 *
 * BAR2 is not trapped -- our mapping of the object is mapped into
 * the guest (HSM SET_MEMSEG) where the guest decodes BAR2, inside the PCI
 * window the core declared (ADR-0038 amendment), and follows the BAR when
 * the guest moves it or turns decoding off. Unlike ACRN's dm-land
 * ivshmem, which maps once at init and does not follow a move.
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
#define IVSHMEM_MSIX_BAR   1
#define IVSHMEM_MEM_BAR    2
#define IVSHMEM_REG_SIZE   0x100
#define IVSHMEM_IRQ_MASK   0x00
#define IVSHMEM_IRQ_STATUS 0x04
#define IVSHMEM_IV_POS     0x08
#define IVSHMEM_DOORBELL   0x0C

struct ivshmem {
    void *mem;
    uint64_t size;
    uint64_t want;      /* where the guest decodes BAR2; 0: nowhere */
    uint64_t at;        /* where the VM has it mapped; 0: nowhere */
    int live;           /* the VM exists and may run (vdev_vm_created to vdev_reset) */
    unsigned long long maps, unmaps, trapped;
};

/* A BAR2 access reached us: its mapping failed (logged then). */
static void trapped(struct pci_vdev *d, struct ivshmem *s, uint64_t off)
{
    if (s->trapped++ == 0)
        fprintf(stderr, "dm: %s BAR2 + 0x%llx trapped: not mapped\n", d->name,
                (unsigned long long)off);
}

/* Make the VM's mapping follow BAR2: out where it was, in where the guest
 * decodes it now. Before the VM exists there is nothing to edit; a
 * running VM is paused and quiesced around the edit (ADR-0038 rule 4).
 * ponytail: one VM per DM run -- `at` is not reset by a destroy, so a
 * second vm_create in this process needs that first. */
static void bar2_sync(struct vmctx *ctx, struct pci_vdev *d, struct ivshmem *s, int running)
{
    int rc = 0;

    if (!s->live || s->at == s->want)
        return;
    if (running)
        rc = vm_pause_quiesced(ctx);
    if (rc == 0 && s->at != 0 && (rc = vm_unmap_memseg(ctx, s->at, s->size)) == 0) {
        s->at = 0;
        s->unmaps++;
    }
    if (rc == 0 && s->want != 0 &&
        (rc = vm_map_memseg_vma(ctx, s->size, s->want, s->mem)) == 0) {
        s->at = s->want;
        s->maps++;
    }
    if (running)
        (void)vm_resume(ctx);
    if (rc != 0)
        fprintf(stderr, "dm: %s BAR2 0x%llx -> 0x%llx: %s\n", d->name, (unsigned long long)s->at,
                (unsigned long long)s->want, strerror(-rc));
}

static uint64_t ivshmem_barread(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int baridx,
                                uint64_t off, int size)
{
    (void)ctx; (void)vcpu; (void)size;
    if (baridx == IVSHMEM_REG_BAR)
        return off == IVSHMEM_IRQ_MASK || off == IVSHMEM_IRQ_STATUS || off == IVSHMEM_IV_POS ?
               0 : ~0ULL;
    if (baridx == IVSHMEM_MSIX_BAR)
        return pci_emul_msix_tread(d, off, size);
    if (baridx == IVSHMEM_MEM_BAR)
        trapped(d, d->arg, off);
    return ~0ULL;
}

static void ivshmem_barwrite(struct vmctx *ctx, int vcpu, struct pci_vdev *d, int baridx,
                             uint64_t off, int size, uint64_t value)
{
    (void)ctx; (void)vcpu;
    if (baridx == IVSHMEM_REG_BAR && off == IVSHMEM_DOORBELL && size == 4 && (value >> 16) == 0)
        pci_generate_msix(d, (int)(value & 0xFFFF));
    else if (baridx == IVSHMEM_MSIX_BAR)
        pci_emul_msix_twrite(d, off, size, value);
    else if (baridx == IVSHMEM_MEM_BAR)
        trapped(d, d->arg, off);
}

/* The guest decodes BAR2 somewhere else, or nowhere: once the VM is live
 * only guest config writes get here, so it is running. */
static void ivshmem_baraddr(struct vmctx *ctx, struct pci_vdev *d, int baridx, int enabled,
                            uint64_t address)
{
    struct ivshmem *s = d->arg;

    if (baridx != IVSHMEM_MEM_BAR || s == NULL)    /* NULL: a failed init's undo */
        return;
    s->want = enabled ? address : 0;
    bar2_sync(ctx, d, s, 1);
    if (enabled)
        printf("dm: %s BAR2 at 0x%llx\n", d->name, (unsigned long long)address);
}

/* CREATED, not yet started: map BAR2 where it decodes, no pause needed. */
static void ivshmem_vm_created(struct vmctx *ctx, struct pci_vdev *d)
{
    struct ivshmem *s = d->arg;

    s->live = 1;
    bar2_sync(ctx, d, s, 0);
}

/* The guest's reset, the VM CREATED again: BAR2's moves back home only
 * mark where it decodes, and vdev_vm_created maps it there unpaused. */
static void ivshmem_reset(struct vmctx *ctx, struct pci_vdev *d)
{
    struct ivshmem *s = d->arg;

    (void)ctx;
    s->live = 0;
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
        (pci_msix_supported() && (rc = pci_emul_add_msixcap(d, 1, IVSHMEM_MSIX_BAR)) != 0) ||
        (rc = pci_emul_alloc_bar(d, IVSHMEM_MEM_BAR, PCIBAR_MEM64, size)) != 0 ||
        (rc = shm_attach(s, path, size)) != 0) {
        free(s);
        d->arg = NULL;
    }
    return rc;
}

void ivshmem_counts(const struct pci_vdev *dev, unsigned long long *maps,
                    unsigned long long *unmaps, unsigned long long *trapped)
{
    const struct ivshmem *s = dev->arg;

    *maps = s->maps;
    *unmaps = s->unmaps;
    *trapped = s->trapped;
}

struct pci_vdev_ops pci_ops_ivshmem = {
    .class_name    = "ivshmem",
    .vdev_init     = ivshmem_init,
    .vdev_barwrite = ivshmem_barwrite,
    .vdev_barread  = ivshmem_barread,
    .vdev_baraddr  = ivshmem_baraddr,
    .vdev_vm_created = ivshmem_vm_created,
    .vdev_reset = ivshmem_reset,
};
