// SPDX-License-Identifier: GPL-2.0
/*
 * HSM-001: acrn_hsm-style character device skeleton. The DM reaches EL2 only
 * through this module; this slice exposes one ioctl (ABI version) and proves
 * the HVC path end to end.
 */
#include <linux/arm-smccc.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/uaccess.h>

#include "hsm_uapi.h"

#define HSM_NAME "acrn_hsm"

static int hsm_hvc_version(u32 *out)
{
    struct arm_smccc_res res;

    /* The helper pins r0-r3 and clobbers them; a naive "r" constraint could
     * put the function id in the wrong register and silently break the call. */
    arm_smccc_1_1_hvc(HV_HSM_HC_VERSION, 0, &res);
    if (res.a0 == ~0UL)
        return -ENOSYS;
    if (res.a0 != 0)
        return -EIO;
    *out = (u32)res.a1;
    return 0;
}

static long hsm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    u32 ver;
    int rc;

    (void)file;

    switch (cmd) {
    case HV_HSM_IOCTL_VERSION:
        rc = hsm_hvc_version(&ver);
        if (rc)
            return rc;
        if (copy_to_user((u32 __user *)arg, &ver, sizeof(ver)))
            return -EFAULT;
        return 0;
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
