/* SPDX-License-Identifier: GPL-2.0-only OR BSD-3-Clause */
#ifndef HV_HSM_UAPI_H
#define HV_HSM_UAPI_H

/*
 * the userspace <-> acrn_hsm ioctl contract. Included by the
 * guest kernel module and by the userspace test/DM, so it must stay free of
 * kernel and hypervisor headers; the includer supplies _IO* (linux/ioctl.h
 * or sys/ioctl.h).
 */
#define HV_HSM_IOCTL_MAGIC     'H'
#define HV_HSM_IOCTL_VERSION   _IOR(HV_HSM_IOCTL_MAGIC, 0, unsigned int)

struct hv_hsm_vm_query {
    unsigned int       vmid;
    unsigned int       flags;   /* MBZ */
    unsigned long long state;   /* HC_VM_QUERY word */
};

#define HV_HSM_IOCTL_VM_QUERY  _IOWR(HV_HSM_IOCTL_MAGIC, 1, struct hv_hsm_vm_query)
#define HV_HSM_IOCTL_VM_PAUSE  _IOW(HV_HSM_IOCTL_MAGIC, 2, unsigned int)
#define HV_HSM_IOCTL_VM_RESUME _IOW(HV_HSM_IOCTL_MAGIC, 3, unsigned int)
/* ABI 1.2, ADR-0037: the VM lifecycle, argument = vmid. CREATE
 * rebuilds an EMPTY slot from its static configuration (entry and boot
 * registers come from it; there is no vCPU/register ioctl); START runs a
 * CREATED VM; RESET (paused and quiesced) returns it to CREATED; DESTROY
 * empties it. EINVAL: not legal now or the caller itself; EBUSY: not
 * paused/quiesced, no resources, or (RESET/DESTROY) an io_req consumer
 * still serves the VM -- STOP it first; EPERM: not the Service VM;
 * ENODEV: no such VM; ENOSYS: the hypervisor is older than ABI 1.2. Before
 * RESET/DESTROY the device model also releases its passthrough lines
 * (RESET_PTDEV_INTR) and lowers the lines it drives (ADR-0037). */
#define HV_HSM_IOCTL_VM_CREATE  _IOW(HV_HSM_IOCTL_MAGIC, 18, unsigned int)
#define HV_HSM_IOCTL_VM_START   _IOW(HV_HSM_IOCTL_MAGIC, 19, unsigned int)
#define HV_HSM_IOCTL_VM_RESET   _IOW(HV_HSM_IOCTL_MAGIC, 20, unsigned int)
#define HV_HSM_IOCTL_VM_DESTROY _IOW(HV_HSM_IOCTL_MAGIC, 21, unsigned int)

/* Fields of the query word since ABI 1.2: online vCPUs [31:17] (mask it),
 * lifecycle 0 empty / 1 created / 2 started [35:34], the last guest-caused
 * lifeline event 1 off / 2 reset [39:36] and its 8-bit count [47:40]. */
#define HV_HSM_VM_QUERY_ONLINE(s)    (((s) >> 17) & 0x7FFFULL)
#define HV_HSM_VM_QUERY_LC(s)        (((s) >> 34) & 0x3ULL)
#define HV_HSM_VM_QUERY_EVENT(s)     (((s) >> 36) & 0xFULL)
#define HV_HSM_VM_QUERY_EVENT_SEQ(s) (((s) >> 40) & 0xFFULL)
/* ABI 1.8: the VM is real-time (VM_SET_AFFINITY). */
#define HV_HSM_VM_QUERY_RT(s)        (((s) >> 48) & 0x1ULL)
/* Lifeline events (ADR-0037 rule 5): the guest's PSCI SYSTEM_OFF, RESET. */
#define HV_HSM_LIFELINE_GUEST_OFF   1U
#define HV_HSM_LIFELINE_GUEST_RESET 2U

/* ADR-0038 (ACRN ACRN_IOCTL_SET_MEMSEG): give a post-launched VM its RAM.
 * The HSM pins the caller's [vma_base, vma_base + len) and maps it at the
 * VM's guest-physical user_vm_pa (RWX, write-back); all or nothing. The VM
 * must be CREATED (or paused and quiesced); page-aligned, len <= 1 GB, attr
 * MBZ. ABI 1.9: up to 4 regions per VM -- EBUSY for a fifth, or for one
 * overlapping another's guest-physical range. The pages stay pinned -- even
 * if the caller exits -- until UNSET_MEMSEG of that region or VM_DESTROY of
 * that VM succeeds. The HSM does not tell VM kinds apart: a static VM is
 * accepted too, and keeps the pages until it is destroyed (the window
 * checks bind post-launched VMs). */
struct hv_hsm_memseg {
    unsigned int       vmid;
    unsigned int       attr;       /* MBZ */
    unsigned long long user_vm_pa; /* guest-physical base */
    unsigned long long vma_base;   /* the caller's buffer */
    unsigned long long len;
};
#define HV_HSM_IOCTL_SET_MEMSEG _IOW(HV_HSM_IOCTL_MAGIC, 22, struct hv_hsm_memseg)
/* ABI 1.9 (ACRN ACRN_IOCTL_UNSET_MEMSEG; ADR-0038 amendment): unmap the
 * region SET_MEMSEG made at exactly [user_vm_pa, user_vm_pa + len), then
 * unpin its pages -- only once the unmap succeeded. vma_base and attr MBZ;
 * the VM must be CREATED or paused and quiesced (EBUSY). EINVAL: no such
 * region. */
#define HV_HSM_IOCTL_UNSET_MEMSEG _IOW(HV_HSM_IOCTL_MAGIC, 29, struct hv_hsm_memseg)

/* ABI 1.9 (ADR-0038 amendment): the guest-physical window, besides its RAM
 * window, where SET_MEMSEG may map for a CREATED post-launched VM -- the
 * PCI MMIO window its device model gives the guest, for the memory BARs it
 * backs (ivshmem). Page-aligned; size 0 drops it; its next VM_CREATE drops
 * it too. EPERM: a static VM; EINVAL: not CREATED, or malformed. */
struct hv_hsm_mmio_window {
    unsigned int       vmid;
    unsigned int       flags;   /* MBZ */
    unsigned long long base;
    unsigned long long size;
};
#define HV_HSM_IOCTL_VM_SET_MMIO_WINDOW \
    _IOW(HV_HSM_IOCTL_MAGIC, 30, struct hv_hsm_mmio_window)

/* ABI 1.10 (ACRN ACRN_IOCTL_INJECT_MSI plus a device): an MSI --
 * `data` written to `addr` -- from VM `vmid`'s emulated device `devid`
 * (arm64: the ITS DeviceID, the PCI BDF; x86: MBZ). ENODEV: no vCPU on, or
 * the guest's interrupt translation tables do not take it (dropped);
 * EINVAL: not the VM's MSI address, or malformed; ENOSYS: the arch has no
 * MSI delivery (x86). */
struct hv_hsm_msi {
    unsigned int       vmid;
    unsigned int       devid;
    unsigned long long addr;
    unsigned long long data;
};
#define HV_HSM_IOCTL_INJECT_MSI _IOW(HV_HSM_IOCTL_MAGIC, 31, struct hv_hsm_msi)

/* ADR-0040, ACRN SETUP_VM_EVENT_FD: signal eventfd `fd` whenever
 * VM `vmid` posts a lifeline event (the guest powered off or reset); read
 * which with VM_QUERY. One registration per VM, owned by this file: it
 * goes when the file is closed, or with fd = -1 from the same file, or
 * with the VM's successful VM_DESTROY by anyone, which signals it once
 * (not VM_RESET). So fd = -1 tells its holder whether the VM is still the
 * one it registered for: 0 (registration dropped: register again), or
 * EINVAL / EPERM, destroyed meanwhile (the vmid may be another's now).
 * EBUSY: already registered; EPERM: another file's; ENODEV: no upcall
 * line (events are interrupt-driven only). Also new: poll() on the file
 * is readable when IO_REQ_WAIT would not block. */
struct hv_hsm_vm_event_fd {
    unsigned int vmid;
    int fd;
};
#define HV_HSM_IOCTL_SETUP_VM_EVENT_FD \
    _IOW(HV_HSM_IOCTL_MAGIC, 23, struct hv_hsm_vm_event_fd)
/* ABI 1.6, ACRN ACRN_IOCTL_IOEVENTFD / IRQFD (flag values as
 * ACRN's). IOEVENTFD: a guest MMIO write of at most `len` bytes at `addr`
 * of VM `vmid` -- and with DATAMATCH only of value `data` -- is completed
 * in the HSM, which signals eventfd `fd`; the DM never sees it. len is
 * 1/2/4/8, addr aligned to it, data fits in it; no port I/O. Two
 * registrations of a VM at one address collide (EEXIST) unless both
 * match data and the data differ; DEASSIGN takes the same fields, from
 * the file that registered (ENOENT otherwise). IRQFD: every signal of
 * eventfd `fd` pulses line `virq` of VM `vmid` (SET_IRQLINE's PULSE) --
 * with LEVEL raises it (HIGH) instead, for a level line its DM lowers
 * (SET_IRQLINE LOW); EBUSY for an eventfd the VM already has; DEASSIGN by
 * vmid and fd.
 * Each kind: 8 per VM (ENOSPC), vmid < 8. A registration goes with its
 * deassign, the close of the file that made it, or the VM's DESTROY --
 * not with RESET. The VM need not exist yet. */
struct hv_hsm_ioeventfd {
    unsigned int       vmid;
    int                fd;
    unsigned int       flags;   /* HV_HSM_IOEVENTFD_FLAG_* */
    unsigned int       len;
    unsigned long long addr;
    unsigned long long data;
};
#define HV_HSM_IOEVENTFD_FLAG_DATAMATCH 0x2U
#define HV_HSM_IOEVENTFD_FLAG_DEASSIGN  0x4U
#define HV_HSM_IOCTL_IOEVENTFD _IOW(HV_HSM_IOCTL_MAGIC, 24, struct hv_hsm_ioeventfd)

struct hv_hsm_irqfd {
    unsigned int vmid;
    int          fd;
    unsigned int flags;         /* HV_HSM_IRQFD_FLAG_* */
    unsigned int virq;          /* the VM's line, as SET_IRQLINE's */
};
#define HV_HSM_IRQFD_FLAG_DEASSIGN 0x1U
#define HV_HSM_IRQFD_FLAG_LEVEL    0x2U
#define HV_HSM_IOCTL_IRQFD _IOW(HV_HSM_IOCTL_MAGIC, 25, struct hv_hsm_irqfd)

/* ABI 1.7, ACRN ASSIGN_PCIDEV / ASSIGN_MMIODEV: give device `dev`
 * to VM `vmid`, or take it back -- arm64: the physical MMIO base of a
 * platform device the board lists; x86: the PCI BDF (bus << 8 | dev << 3 |
 * fn). The VM must be CREATED (before START); its registers appear at the
 * same guest-physical address. Interrupts are SET_PTDEV_INTR's; VM_DESTROY
 * takes every device back. EPERM: not the Service VM, or the hypervisor's
 * own device; ENODEV: no such VM or device (deassign: the VM does not hold
 * it); EBUSY: a VM holds it (static configuration or assignment), or no
 * room; EINVAL: flags not 0, the caller itself, not CREATED, or the VM
 * cannot take it (x86: a DM-launched VM). */
struct hv_hsm_dev {
    unsigned int       vmid;
    unsigned int       flags;   /* MBZ */
    unsigned long long dev;
};
#define HV_HSM_IOCTL_ASSIGN_DEVICE   _IOW(HV_HSM_IOCTL_MAGIC, 26, struct hv_hsm_dev)
#define HV_HSM_IOCTL_DEASSIGN_DEVICE _IOW(HV_HSM_IOCTL_MAGIC, 27, struct hv_hsm_dev)

/* ABI 1.8, ACRN's cpu_affinity and RTVM: where a CREATED VM the
 * device model launched runs, before VM_START -- vCPU i on logical pCPU
 * byte i of `pcpus` (not a firmware CPU id), `nr_vcpus` the VM's vCPU
 * count, other bytes 0 -- and with HV_HSM_AFFINITY_RT whether it is
 * real-time: each vCPU then owns its pCPU and is never time-sliced. Its
 * next VM_CREATE puts back the configured affinity. VM_QUERY reports the
 * flag (HV_HSM_VM_QUERY_RT). EPERM: not the Service VM, or a VM the
 * device model did not launch; EINVAL: not CREATED, the caller itself,
 * a malformed request, a pCPU that does not exist, or real-time with two
 * vCPUs on one pCPU; EBUSY: a pCPU of the Service VM or of a real-time
 * VM, or (real-time) one any other VM holds: a static VM always, one a
 * device model launched from this call or VM_START to VM_DESTROY. VM_START
 * without this call answers EBUSY too, for the configured pCPUs. */
struct hv_hsm_vm_affinity {
    unsigned int       vmid;
    unsigned int       flags;      /* HV_HSM_AFFINITY_* */
    unsigned int       nr_vcpus;
    unsigned int       pad;        /* MBZ */
    unsigned long long pcpus;
};
#define HV_HSM_AFFINITY_RT 0x1U
/* hypervisor ABI 1.12, with HV_HSM_AFFINITY_RT only: the PMU passed
 * through (EINVAL on a CPU without one, or on an older hypervisor) */
#define HV_HSM_AFFINITY_PMU 0x2U
/* hypervisor ABI 1.13: an OP-TEE client (EINVAL without OP-TEE, or on an
 * older hypervisor; ENOSPC when OP-TEE has no room, EBUSY before 1.14) */
#define HV_HSM_AFFINITY_TEE 0x4U
#define HV_HSM_IOCTL_VM_SET_AFFINITY \
    _IOW(HV_HSM_IOCTL_MAGIC, 28, struct hv_hsm_vm_affinity)

#define HV_HSM_IOCTL_IO_REQ_START _IOW(HV_HSM_IOCTL_MAGIC, 4, unsigned int)
#define HV_HSM_IOCTL_IO_REQ_STOP  _IOR(HV_HSM_IOCTL_MAGIC, 5, unsigned long long)
/* Test-only: a read and a write of HV_HSM_IO_TEST_IPA; EPERM in the
 * Service VM. */
#define HV_HSM_IOCTL_IO_PROBE     _IOR(HV_HSM_IOCTL_MAGIC, 6, unsigned int)

/* the userspace device model's side of io_req (ACRN ioreq
 * client). ATTACH starts the consumer for `vmid` in DM mode; WAIT blocks
 * until a request is ready and hands it out (ENODEV once stopped); COMPLETE
 * returns it, with `value` for a read. STOP (above) refuses with EBUSY while
 * a handed-out or ready request is outstanding. Each VM has its own consumer:
 * WAIT, COMPLETE, poll and STOP act on the one this fd attached (one VM per
 * fd at a time). */
struct hv_hsm_io_req {
    unsigned int       slot;
    unsigned int       dir;     /* HV_HSM_IO_DIR_* */
    unsigned long long addr;    /* a guest-physical address, or a port */
    unsigned long long size;
    unsigned long long value;
    /* ABI 1.3: appended, so WAIT / COMPLETE grew. */
    unsigned int       type;    /* HV_HSM_IO_TYPE_* */
    unsigned int       reserved;
};
#define HV_HSM_IO_DIR_READ        0U
#define HV_HSM_IO_DIR_WRITE       1U
#define HV_HSM_IO_TYPE_PORTIO     0U   /* ACRN_IOREQ_TYPE_* */
#define HV_HSM_IO_TYPE_MMIO       1U
#define HV_HSM_IOCTL_IO_REQ_ATTACH   _IOW(HV_HSM_IOCTL_MAGIC, 12, unsigned int)
#define HV_HSM_IOCTL_IO_REQ_WAIT     _IOR(HV_HSM_IOCTL_MAGIC, 13, struct hv_hsm_io_req)
#define HV_HSM_IOCTL_IO_REQ_COMPLETE _IOW(HV_HSM_IOCTL_MAGIC, 14, struct hv_hsm_io_req)
/* ABI 1.0-1.2: the same calls with the 32-byte request (no type), still
 * served; such a DM sees a port as an MMIO address below 64 KB, which no
 * DM maps, so it answers as an empty bus. */
#define HV_HSM_IO_REQ_SIZE_V10       32U
#define HV_HSM_IOCTL_IO_REQ_WAIT_V10 \
    _IOC(_IOC_READ, HV_HSM_IOCTL_MAGIC, 13, HV_HSM_IO_REQ_SIZE_V10)
#define HV_HSM_IOCTL_IO_REQ_COMPLETE_V10 \
    _IOC(_IOC_WRITE, HV_HSM_IOCTL_MAGIC, 14, HV_HSM_IO_REQ_SIZE_V10)

/* dynamic second-stage mapping maintenance. MEM_REGION maps/unmaps one 4 KB page
 * the module owns (MAP fills it with `pattern` first); the hypervisor
 * translates the module's page to a PA, so userspace never handles one. */
struct hv_hsm_mem_region {
    unsigned int       vmid;
    unsigned int       op;        /* HV_HSM_MEM_OP_* */
    unsigned long long ipa;       /* target VM address */
    unsigned long long len;       /* must be one page */
    unsigned long long pattern;   /* MAP: fill the source page with this */
};
#define HV_HSM_IOCTL_MEM_REGION _IOWR(HV_HSM_IOCTL_MAGIC, 7, struct hv_hsm_mem_region)

struct hv_hsm_gpa2hpa {
    unsigned int       vmid;
    unsigned int       pad;
    unsigned long long gpa;
    unsigned long long hpa;
};
#define HV_HSM_IOCTL_GPA2HPA _IOWR(HV_HSM_IOCTL_MAGIC, 8, struct hv_hsm_gpa2hpa)

/* Test-only: read HV_HSM_MEM_IPA through the caller's own second-stage
 * mapping; EPERM for any other gpa, and in the Service VM. */
struct hv_hsm_mem_check {
    unsigned long long gpa;
    unsigned int       expect;
    unsigned int       got;
};
#define HV_HSM_IOCTL_MEM_CHECK _IOWR(HV_HSM_IOCTL_MAGIC, 9, struct hv_hsm_mem_check)

/* drive virq line `virq` of `vmid` (the target's line number; the
 * hypervisor maps it to its interrupt controller) -- ACRN set_irqline.
 * Replaces the 0.4 INJECT_IRQ, which took a platform interrupt number. */
struct hv_hsm_irqline {
    unsigned int vmid;
    unsigned int virq;
    unsigned int op;        /* HV_HSM_IRQLINE_* */
    unsigned int pad;
};
#define HV_HSM_IRQLINE_LOW   0U
#define HV_HSM_IRQLINE_HIGH  1U
#define HV_HSM_IRQLINE_PULSE 2U
#define HV_HSM_IOCTL_SET_IRQLINE _IOW(HV_HSM_IOCTL_MAGIC, 10, struct hv_hsm_irqline)

/* who owns a physical interrupt (0 = unassigned, 1 = hypervisor,
 * 2 = Service, 3 = user VM with `vmid` valid). */
struct hv_hsm_irq_owner {
    unsigned int       irq;
    unsigned int       owner;
    unsigned int       vmid;
    unsigned int       pad;
};
#define HV_HSM_IOCTL_IRQ_OWNER _IOWR(HV_HSM_IOCTL_MAGIC, 11, struct hv_hsm_irq_owner)

/* bind (SET) / unbind (RESET, flags and virq ignored) a physical
 * interrupt to line `virq` of VM `vmid` (ACRN set/reset_ptdev_intr_info). */
struct hv_hsm_ptdev_intr {
    unsigned int vmid;
    unsigned int phys;
    unsigned int virq;
    unsigned int flags;     /* HV_HSM_PTDEV_* */
};
#define HV_HSM_PTDEV_LEVEL 1U
/* with LEVEL: phys is a PCI function the VM holds (its BDF), virq 0 --
 * the hypervisor picks both lines (its INTx as the board wires it);
 * ENODEV: it has none. An older hypervisor: EINVAL. */
#define HV_HSM_PTDEV_PCI   2U
#define HV_HSM_IOCTL_SET_PTDEV_INTR   _IOW(HV_HSM_IOCTL_MAGIC, 15, struct hv_hsm_ptdev_intr)
#define HV_HSM_IOCTL_RESET_PTDEV_INTR _IOW(HV_HSM_IOCTL_MAGIC, 16, struct hv_hsm_ptdev_intr)

/* ABI 1.1, ADR-0036: the RAM of VM `vmid` that this Service VM can
 * map -- its guest-physical base and length. ENODEV when there is none.
 * mmap() on the device then maps it: file offset = gpa - base. */
struct hv_hsm_vm_ram {
    unsigned int       vmid;
    unsigned int       pad;
    unsigned long long gpa;
    unsigned long long size;
};
#define HV_HSM_IOCTL_VM_RAM _IOWR(HV_HSM_IOCTL_MAGIC, 17, struct hv_hsm_vm_ram)

#define HV_HSM_MEM_OP_MAP       0U
#define HV_HSM_MEM_OP_UNMAP     1U
/* Test-only: gate scratch address in the target VM (board.h). */
#define HV_HSM_MEM_IPA          0x50000000ULL

/* I/O request test device (test-only): fixed guest address and magic values. */
#define HV_HSM_IO_TEST_IPA     0x09010000ULL
#define HV_HSM_IO_READ_MAGIC   0xCAFEF00DU
#define HV_HSM_IO_WRITE_MAGIC  0xA5A5C3C3U

/* ABI 1.5: the hypervisor's per-pCPU trace and log buffers. On a
 * debug hypervisor the module registers one of each per pCPU at load and
 * exposes it as /dev/acrn_trace_<pCPU> and /dev/acrn_hvlog_<pCPU> (one
 * opener each); mmap() at offset 0 maps the whole buffer, header first.
 * Layout: ACRN shared_buf (hypervisor/include/sbuf.h). The hypervisor
 * writes entries at tail and moves tail; the reader takes them at head and
 * moves head, nothing else. The module sets no flag: a full buffer drops
 * the new entry (the hypervisor counts it; the module logs the count when
 * it unregisters). No devices: a release hypervisor or not the Service VM. */
struct hv_hsm_sbuf {
    unsigned long long magic;       /* HV_HSM_SBUF_MAGIC */
    unsigned int       ele_num;     /* entries; one always stays free */
    unsigned int       ele_size;    /* HV_HSM_SBUF_TRACE_ELE or _LOG_ELE */
    unsigned int       head;        /* byte offset past the header: next to read */
    unsigned int       tail;        /* byte offset past the header: next to write */
    unsigned int       flags;       /* HV_HSM_SBUF_OVERWRITE_EN | _OVERRUN_CNT_EN */
    unsigned int       reserved;
    unsigned int       overrun_cnt;
    unsigned int       size;        /* ele_num * ele_size */
    unsigned int       padding[6];
};
#define HV_HSM_SBUF_MAGIC          0x5aa57aa71aa13aa3ULL
#define HV_HSM_SBUF_HEAD           64U
#define HV_HSM_SBUF_MAX            0x20000U    /* header + ring, the hypervisor's cap */
#define HV_HSM_SBUF_OVERRUN_CNT_EN (1U << 0)
#define HV_HSM_SBUF_OVERWRITE_EN   (1U << 1)
#define HV_HSM_SBUF_TRACE_ELE      32U
#define HV_HSM_SBUF_LOG_ELE        80U         /* text, the last entry of a message has a NUL */

/* A trace entry (ACRN TRACE_2L): hdr = event id [47:0], payload words in
 * use [55:48], pCPU [63:56]; tsc is the hypervisor's counter. */
struct hv_hsm_trace_entry {
    unsigned long long tsc;
    unsigned long long hdr;
    unsigned long long e, f;
};

/* HC_VM_QUERY word: paused bit (hypercall.h HC_VM_QUERY_PAUSED). */
#define HV_HSM_VM_QUERY_PAUSED (1ULL << 32)
#define HV_HSM_VM_QUERY_QUIESCED (1ULL << 33)

#endif /* HV_HSM_UAPI_H */
