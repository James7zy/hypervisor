/* SPDX-License-Identifier: GPL-2.0 */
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

/* hypervisor/include/hypercall.h ids; x0=rc, x1=payload. */
#define HV_HSM_HC_VERSION      0x87000000U
#define HV_HSM_HC_VM_QUERY     0x87000100U
#define HV_HSM_HC_VM_PAUSE     0x87000101U
#define HV_HSM_HC_VM_RESUME    0x87000102U
#define HV_HSM_HC_IO_REQ_PAGE  0x87000200U
#define HV_HSM_HC_IO_REQ_DONE  0x87000201U

/* HSM-007a test device: fixed IPA and magic values. */
#define HV_HSM_IO_TEST_IPA     0x09010000ULL
#define HV_HSM_IO_READ_MAGIC   0xCAFEF00DU
#define HV_HSM_IO_WRITE_MAGIC  0xA5A5C3C3U

/* HC_VM_QUERY word: paused bit (hypercall.h HC_VM_QUERY_PAUSED). */
#define HV_HSM_VM_QUERY_PAUSED (1ULL << 32)

/* HC_* error codes (hypercall.h). */
#define HV_HSM_HC_EINVAL       (-1)
#define HV_HSM_HC_EPERM        (-2)
#define HV_HSM_HC_ENOSYS       (-3)
#define HV_HSM_HC_ENODEV       (-4)
#define HV_HSM_HC_EBUSY        (-5)

#endif /* HV_HSM_UAPI_H */
