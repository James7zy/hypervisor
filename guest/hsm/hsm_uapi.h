/* SPDX-License-Identifier: GPL-2.0 */
#ifndef HV_HSM_UAPI_H
#define HV_HSM_UAPI_H

/*
 * HSM-001: the userspace <-> acrn_hsm ioctl contract. Included by the guest
 * kernel module and by the userspace test/DM, so it must stay free of kernel
 * and hypervisor headers; the includer supplies _IOR (linux/ioctl.h or
 * sys/ioctl.h).
 */
#define HV_HSM_IOCTL_MAGIC     'H'
#define HV_HSM_IOCTL_VERSION   _IOR(HV_HSM_IOCTL_MAGIC, 0, unsigned int)

/* hypervisor/include/hypercall.h: HC_ID(HC_MOD_GENERIC, 0); x0=rc, x1=ver. */
#define HV_HSM_HC_VERSION      0x87000000U

#endif /* HV_HSM_UAPI_H */
