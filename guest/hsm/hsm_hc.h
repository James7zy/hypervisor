/* SPDX-License-Identifier: GPL-2.0-only OR BSD-3-Clause */
#ifndef HV_HSM_HC_H
#define HV_HSM_HC_H

/*
 * The module's side of the hypervisor call ABI (hypervisor/include/
 * hypercall.h, ADR-0034). Kernel-internal: userspace sees only the ioctls in
 * hsm_uapi.h. Call numbers are arch-neutral; how they go on the wire is the
 * arch's (hsm_main.c): arm64 0x86000000 | number in x0, x86 the number in RAX. The module drives ABI
 * HV_HSM_ABI_MAJOR.HV_HSM_ABI_MINOR: it refuses to load against another
 * major and reports min(hypervisor minor, its own) to userspace, since a
 * newer minor's ioctls are not in this module (ADR-0035).
 */
#define HV_HSM_ABI_MAJOR         1U
#define HV_HSM_ABI_MINOR         10U  /* 1.1: VM_RAM + mmap (ADR-0036); 1.2: VM lifecycle (ADR-0037);
                                         1.3: port I/O io_reqs, io_req type;
                                         1.4: nothing for userspace; 1.5: trace/log devices;
                                         1.6: IOEVENTFD / IRQFD ioctls;
                                         1.7: ASSIGN / DEASSIGN_DEVICE;
                                         1.8: VM_SET_AFFINITY, the query's real-time bit;
                                         1.9: UNSET_MEMSEG, several regions per VM,
                                              VM_SET_MMIO_WINDOW (ADR-0038 amendment);
                                         1.10: INJECT_MSI */
#define HV_HSM_HC(nr)            (nr)
#define HV_HSM_HC_VERSION        HV_HSM_HC(0x0000U)
#define HV_HSM_HC_VM_QUERY       HV_HSM_HC(0x0100U)
#define HV_HSM_HC_VM_PAUSE       HV_HSM_HC(0x0101U)
#define HV_HSM_HC_VM_RESUME      HV_HSM_HC(0x0102U)
#define HV_HSM_HC_VM_CREATE      HV_HSM_HC(0x0103U)   /* ABI 1.2 */
#define HV_HSM_HC_VM_START       HV_HSM_HC(0x0104U)
#define HV_HSM_HC_VM_RESET       HV_HSM_HC(0x0105U)
#define HV_HSM_HC_VM_DESTROY     HV_HSM_HC(0x0106U)
#define HV_HSM_HC_VM_SET_AFFINITY HV_HSM_HC(0x0107U)  /* ABI 1.8 */
#define HV_HSM_HC_VM_SET_MMIO_WINDOW HV_HSM_HC(0x0108U)  /* ABI 1.9 */
#define HV_HSM_HC_IO_REQ_PAGE    HV_HSM_HC(0x0200U)
#define HV_HSM_HC_IO_REQ_DONE    HV_HSM_HC(0x0201U)
#define HV_HSM_HC_VM_MEM_REGION  HV_HSM_HC(0x0300U)
#define HV_HSM_HC_VM_GPA2HPA     HV_HSM_HC(0x0301U)
#define HV_HSM_HC_SETUP_SBUF     HV_HSM_HC(0x0302U)   /* ABI 1.5, debug builds */
#define HV_HSM_HC_SBUF_STOPPED   (1ULL << 32)
#define HV_HSM_HC_IRQ_OWNER      HV_HSM_HC(0x0401U)
#define HV_HSM_HC_VM_IRQLINE     HV_HSM_HC(0x0402U)
#define HV_HSM_HC_VM_INJECT_MSI  HV_HSM_HC(0x0403U)   /* ABI 1.10 */
#define HV_HSM_HC_PTDEV_ASSIGN   HV_HSM_HC(0x0404U)
#define HV_HSM_HC_PTDEV_RELEASE  HV_HSM_HC(0x0405U)
#define HV_HSM_HC_DEV_ASSIGN     HV_HSM_HC(0x0500U)   /* ABI 1.7 */
#define HV_HSM_HC_DEV_DEASSIGN   HV_HSM_HC(0x0501U)

/* HC_VM_MEM_REGION a2 attribute bits (ADR-0034): R/W/X, memtype WB = 0. */
#define HV_HSM_HC_MEM_R        (1U << 2)
#define HV_HSM_HC_MEM_W        (1U << 3)
#define HV_HSM_HC_MEM_X        (1U << 4)

/* HC_* error codes (hypercall.h). */
#define HV_HSM_HC_EINVAL       (-1)
#define HV_HSM_HC_EPERM        (-2)
#define HV_HSM_HC_ENOSYS       (-3)
#define HV_HSM_HC_ENODEV       (-4)
#define HV_HSM_HC_EBUSY        (-5)
#define HV_HSM_HC_ENOSPC       (-6)   /* hypervisor ABI 1.14 */

/* hsm_main.c: the call itself (x0/RAX status, the value word in *ret) and
 * its status as an errno; hsm_trace.c: the trace/log devices. */
s64 hsm_hvc5(u64 id, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 *ret);
int hsm_errno(s64 rc);
void hsm_trace_init(void);
void hsm_trace_exit(void);

/* hsm_eventfd.c: the two ioctls; whether a request is an
 * ioeventfd's (true: signalled, the caller completes it); and dropping the
 * registrations `file` made (NULL: anyone's) for VM `vmid` (< 0: all). */
struct file;
struct hv_hsm_ioeventfd;
struct hv_hsm_irqfd;
long hsm_ioeventfd_config(const struct hv_hsm_ioeventfd *a, struct file *file);
long hsm_irqfd_config(const struct hv_hsm_irqfd *a, struct file *file);
bool hsm_ioeventfd_io(unsigned int vmid, u32 type, u32 dir, u64 addr, u64 size,
                      u64 value);
void hsm_fds_release(const struct file *file, int vmid);

#endif /* HV_HSM_HC_H */
