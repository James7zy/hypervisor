/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef DM_IVSHMEM_H
#define DM_IVSHMEM_H

/* DM-016: inter-VM shared memory, an ivshmem-plain PCI device (ACRN's
 * pci_ops_ivshmem, dm-land only): put it on the bus with
 * pci_emul_add(ctx, slot, &pci_ops_ivshmem, "name[,size]", &dev). `name`
 * is a POSIX shared memory object (/dev/shm/name; no '/'), opened if it
 * exists -- its size must then match -- or created; `size` in bytes
 * (strtoull base 0), a power of two from 4 KiB to 512 MiB, default 1 MiB.
 * vdev_init fails with -EINVAL for bad options or a size mismatch,
 * -ENOSPC when BAR2 does not fit the PCI window, or the -errno of the
 * shared memory calls. */
#include "pci_core.h"

#define IVSHMEM_SIZE_DEFAULT  0x100000ULL
#define IVSHMEM_SIZE_MIN      0x1000ULL
#define IVSHMEM_SIZE_MAX      0x20000000ULL

extern struct pci_vdev_ops pci_ops_ivshmem;

/* H-284: BAR2 is the object itself, mapped into the guest wherever it
 * decodes BAR2: how many times it was mapped and unmapped, and BAR2
 * accesses that reached us anyway (a mapping failed: they read all ones
 * and write nothing -- the first is logged). */
void ivshmem_counts(const struct pci_vdev *dev, unsigned long long *maps,
                    unsigned long long *unmaps, unsigned long long *trapped);

#endif /* DM_IVSHMEM_H */
