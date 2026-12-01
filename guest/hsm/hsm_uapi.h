/* SPDX-License-Identifier: GPL-2.0-only OR BSD-3-Clause */
#ifndef HV_HSM_UAPI_H
#define HV_HSM_UAPI_H

/*
 * HSM-001/002: the userspace <-> acrn_hsm ioctl contract. Included by the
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
#define HV_HSM_IOCTL_IO_REQ_START _IOW(HV_HSM_IOCTL_MAGIC, 4, unsigned int)
#define HV_HSM_IOCTL_IO_REQ_STOP  _IOR(HV_HSM_IOCTL_MAGIC, 5, unsigned long)
#define HV_HSM_IOCTL_IO_PROBE     _IOR(HV_HSM_IOCTL_MAGIC, 6, unsigned int)

/* HSM-004: dynamic Stage-2 maintenance. MEM_REGION maps/unmaps one 4 KB page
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

/* Test-only: read a GPA through the caller's own Stage-2. */
struct hv_hsm_mem_check {
    unsigned long long gpa;
    unsigned int       expect;
    unsigned int       got;
};
#define HV_HSM_IOCTL_MEM_CHECK _IOWR(HV_HSM_IOCTL_MAGIC, 9, struct hv_hsm_mem_check)

/* HSM-005: inject a virtual SPI (32..1019) into the target's vCPU0. */
struct hv_hsm_inject_irq {
    unsigned int vmid;
    unsigned int intid;
};
#define HV_HSM_IOCTL_INJECT_IRQ _IOW(HV_HSM_IOCTL_MAGIC, 10, struct hv_hsm_inject_irq)

/* XL-004: who owns a physical INTID (0 = unassigned, 1 = EL2, 2 = Service,
 * 3 = user VM with `vmid` valid). */
struct hv_hsm_intid_query {
    unsigned int       intid;
    unsigned int       owner;
    unsigned int       vmid;
    unsigned int       pad;
};
#define HV_HSM_IOCTL_INTID_QUERY _IOWR(HV_HSM_IOCTL_MAGIC, 11, struct hv_hsm_intid_query)

/* hypervisor/include/hypercall.h ids; x0=rc, x1=payload. */
#define HV_HSM_HC_VERSION      0x87000000U
#define HV_HSM_HC_VM_QUERY     0x87000100U
#define HV_HSM_HC_VM_PAUSE     0x87000101U
#define HV_HSM_HC_VM_RESUME    0x87000102U
#define HV_HSM_HC_IO_REQ_PAGE  0x87000200U
#define HV_HSM_HC_IO_REQ_DONE  0x87000201U
#define HV_HSM_HC_VM_MEM_REGION 0x87000300U
#define HV_HSM_HC_VM_GPA2HPA    0x87000301U
#define HV_HSM_HC_VM_INJECT_IRQ 0x87000400U
#define HV_HSM_HC_INTID_QUERY   0x87000401U
#define HV_HSM_MEM_OP_MAP       0U
#define HV_HSM_MEM_OP_UNMAP     1U
/* Gate scratch address in the target VM (board.h BOARD_MEM_SCRATCH_IPA). */
#define HV_HSM_MEM_IPA          0x50000000ULL

/* HSM-007a test device: fixed IPA and magic values. */
#define HV_HSM_IO_TEST_IPA     0x09010000ULL
#define HV_HSM_IO_READ_MAGIC   0xCAFEF00DU
#define HV_HSM_IO_WRITE_MAGIC  0xA5A5C3C3U

/* HC_VM_QUERY word: paused bit (hypercall.h HC_VM_QUERY_PAUSED). */
#define HV_HSM_VM_QUERY_PAUSED (1ULL << 32)
#define HV_HSM_VM_QUERY_QUIESCED (1ULL << 33)

/* HC_* error codes (hypercall.h). */
#define HV_HSM_HC_EINVAL       (-1)
#define HV_HSM_HC_EPERM        (-2)
#define HV_HSM_HC_ENOSYS       (-3)
#define HV_HSM_HC_ENODEV       (-4)
#define HV_HSM_HC_EBUSY        (-5)

#endif /* HV_HSM_UAPI_H */
