// SPDX-License-Identifier: GPL-2.0
/*
 * HSM-001/002: acrn_hsm-style character device. The DM reaches EL2 only
 * through this module; it exposes the ABI version and the static-model VM
 * lifecycle (query/pause/resume) as ioctls over vendor hypercalls.
 */
#include <linux/arm-smccc.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/uaccess.h>

#include "hsm_uapi.h"

#define HSM_NAME "acrn_hsm"

/* Vendor HVC: x0 = return code, x1 = payload. The helper pins r0-r3. */
static s64 hsm_hvc(u64 id, u64 a1, u64 *ret)
{
    struct arm_smccc_res res;

    arm_smccc_1_1_hvc(id, a1, &res);
    /* HC error codes are 64-bit two's complement: HC_EINVAL(-1) IS ~0UL, so
     * there is no safe "SMCCC NOT_SUPPORTED" sentinel here. An unknown vendor
     * id comes back as HC_ENOSYS(-3) from the hypercall table instead. */
    if (ret != NULL)
        *ret = res.a1;
    return (s64)res.a0;
}

static int hsm_errno(s64 rc)
{
    switch (rc) {
    case 0:
        return 0;
    case HV_HSM_HC_EINVAL:
        return -EINVAL;
    case HV_HSM_HC_EPERM:
        return -EPERM;
    case HV_HSM_HC_ENOSYS:
        return -ENOSYS;
    case HV_HSM_HC_ENODEV:
        return -ENODEV;
    case HV_HSM_HC_EBUSY:
        return -EBUSY;
    default:
        return -EIO;
    }
}

static long hsm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    (void)file;

    switch (cmd) {
    case HV_HSM_IOCTL_VERSION: {
        u64 ver = 0;
        u32 out;
        s64 rc = hsm_hvc(HV_HSM_HC_VERSION, 0, &ver);

        if (rc != 0)
            return hsm_errno(rc);
        out = (u32)ver;
        if (copy_to_user((u32 __user *)arg, &out, sizeof(out)))
            return -EFAULT;
        return 0;
    }
    case HV_HSM_IOCTL_VM_QUERY: {
        struct hv_hsm_vm_query q;
        u64 state = 0;
        s64 rc;

        if (copy_from_user(&q, (void __user *)arg, sizeof(q)))
            return -EFAULT;
        if (q.flags != 0)
            return -EINVAL;
        rc = hsm_hvc(HV_HSM_HC_VM_QUERY, q.vmid, &state);
        if (rc != 0)
            return hsm_errno(rc);
        q.state = state;
        if (copy_to_user((void __user *)arg, &q, sizeof(q)))
            return -EFAULT;
        return 0;
    }
    case HV_HSM_IOCTL_VM_PAUSE:
    case HV_HSM_IOCTL_VM_RESUME: {
        unsigned int vmid;
        u64 unused = 0;
        u64 id = (cmd == HV_HSM_IOCTL_VM_PAUSE) ? HV_HSM_HC_VM_PAUSE
                                                : HV_HSM_HC_VM_RESUME;

        if (copy_from_user(&vmid, (void __user *)arg, sizeof(vmid)))
            return -EFAULT;
        return hsm_errno(hsm_hvc(id, vmid, &unused));
    }
    default:
        return -ENOTTY;
    }
}

static const struct file_operations hsm_fops = {
    .owner          = THIS_MODULE,
    .unlocked_ioctl = hsm_ioctl,
    .llseek         = noop_llseek,
};

static struct miscdevice hsm_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = HSM_NAME,
    .fops  = &hsm_fops,
    .mode  = 0600,
};

static int __init hsm_init(void)
{
    return misc_register(&hsm_misc);
}

static void __exit hsm_exit(void)
{
    misc_deregister(&hsm_misc);
}

module_init(hsm_init);
module_exit(hsm_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hypervisor project");
MODULE_DESCRIPTION("acrn_hsm-style hypervisor service module skeleton");
