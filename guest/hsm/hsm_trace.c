// SPDX-License-Identifier: GPL-2.0-only
/*
 * HSM-011: the Service VM's side of the hypervisor's trace and log buffers
 * (ACRN acrn_trace.c / acrn_hvlog.c). At load, for each pCPU and type, one
 * buffer from this VM's RAM is registered with HC_SETUP_SBUF and exposed as
 * an mmap-only misc device; the reader in userspace moves head. Design:
 * docs/superpowers/specs/2026-12-03-hsm011-trace-log-collector-design.md.
 */
#include <linux/bitops.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/reboot.h>

#include "hsm_uapi.h"
#include "hsm_hc.h"

_Static_assert(sizeof(struct hv_hsm_sbuf) == HV_HSM_SBUF_HEAD, "ACRN SBUF_HEAD_SIZE");
_Static_assert(sizeof(struct hv_hsm_trace_entry) == HV_HSM_SBUF_TRACE_ELE, "trace entry");

#define SBUF_IDS   2U       /* HC_SETUP_SBUF a2: 0 trace, 1 log */
#define SBUF_PCPUS 64U      /* probe bound: the hypervisor answers EINVAL past its last */

static const unsigned int ele_of[SBUF_IDS] = { HV_HSM_SBUF_TRACE_ELE, HV_HSM_SBUF_LOG_ELE };
static const char *const type_of[SBUF_IDS] = { "trace", "hvlog" };

static struct hsm_sbuf {
    struct miscdevice misc;
    char name[24];
    struct hv_hsm_sbuf *sb;     /* NULL: none on this pCPU */
    unsigned long open;         /* bit 0: the one reader */
} sbufs[SBUF_PCPUS][SBUF_IDS];

static int hsm_sbuf_setup(unsigned int cpu, unsigned int id, void *buf, u64 *word)
{
    return hsm_errno(hsm_hvc5(HV_HSM_HC_SETUP_SBUF, cpu, id,
                              buf != NULL ? virt_to_phys(buf) : 0, 0, 0, word));
}

static int hsm_sbuf_open(struct inode *inode, struct file *file)
{
    struct hsm_sbuf *b = container_of(file->private_data, struct hsm_sbuf, misc);

    (void)inode;
    /* One consumer: two would race on head. */
    return test_and_set_bit(0, &b->open) ? -EBUSY : 0;
}

static int hsm_sbuf_release(struct inode *inode, struct file *file)
{
    struct hsm_sbuf *b = container_of(file->private_data, struct hsm_sbuf, misc);

    (void)inode;
    clear_bit(0, &b->open);
    return 0;
}

/* The pages are inserted, so a mapping holds a reference: one that outlives
 * the module keeps its pages after the free, never someone else's. */
static int hsm_sbuf_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct hsm_sbuf *b = container_of(file->private_data, struct hsm_sbuf, misc);
    unsigned long len = vma->vm_end - vma->vm_start;

    if (vma->vm_pgoff != 0 || len > HV_HSM_SBUF_MAX)
        return -EINVAL;
    /* Data, never code; and shared: a private copy's head would not reach
     * the hypervisor. */
    if ((vma->vm_flags & VM_EXEC) || !(vma->vm_flags & VM_SHARED))
        return -EPERM;
    vm_flags_clear(vma, VM_MAYEXEC);
    vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
    for (unsigned long off = 0; off < len; off += PAGE_SIZE) {
        int rc = vm_insert_page(vma, vma->vm_start + off,
                                virt_to_page((char *)b->sb + off));

        if (rc != 0)
            return rc;
    }
    return 0;
}

static const struct file_operations hsm_sbuf_fops = {
    .owner   = THIS_MODULE,
    .open    = hsm_sbuf_open,
    .release = hsm_sbuf_release,
    .mmap    = hsm_sbuf_mmap,
    .llseek  = noop_llseek,
};

/* Unregister, then free: until the hypervisor lets go it writes there. */
static void hsm_sbuf_drop(unsigned int cpu, unsigned int id)
{
    struct hsm_sbuf *b = &sbufs[cpu][id];
    u64 w = 0;
    int rc = hsm_sbuf_setup(cpu, id, NULL, &w);

    if (rc != 0) {
        pr_warn("hsm: pCPU%u %s unregister failed (%d); buffer kept\n",
                cpu, type_of[id], rc);
    } else {
        pr_info("hsm: pCPU%u %s unregistered, %u dropped%s\n", cpu, type_of[id],
                (u32)w, (w & HV_HSM_HC_SBUF_STOPPED) ? ", stopped: corrupt head/tail" : "");
        free_pages_exact(b->sb, HV_HSM_SBUF_MAX);
    }
    b->sb = NULL;
}

static int hsm_sbuf_add(unsigned int cpu, unsigned int id)
{
    struct hsm_sbuf *b = &sbufs[cpu][id];
    struct hv_hsm_sbuf *sb = alloc_pages_exact(HV_HSM_SBUF_MAX, GFP_KERNEL | __GFP_ZERO);
    u64 prev = 0;
    int rc;

    if (sb == NULL)
        return -ENOMEM;
    /* What the hypervisor checks: magic, its entry size, size = num * size,
     * header + ring within its cap; head = tail = 0, no flag (drop mode). */
    sb->magic = HV_HSM_SBUF_MAGIC;
    sb->ele_size = ele_of[id];
    sb->ele_num = (HV_HSM_SBUF_MAX - HV_HSM_SBUF_HEAD) / ele_of[id];
    sb->size = sb->ele_num * sb->ele_size;
    rc = hsm_sbuf_setup(cpu, id, sb, &prev);
    if (rc != 0) {
        free_pages_exact(sb, HV_HSM_SBUF_MAX);
        return rc;
    }
    if (prev != 0)          /* an earlier module that never unregistered */
        pr_info("hsm: pCPU%u %s replaced a registration (%u dropped)\n",
                cpu, type_of[id], (u32)prev);
    b->sb = sb;
    snprintf(b->name, sizeof(b->name), "acrn_%s_%u", type_of[id], cpu);
    b->misc = (struct miscdevice){
        .minor = MISC_DYNAMIC_MINOR, .name = b->name, .fops = &hsm_sbuf_fops, .mode = 0600,
    };
    rc = misc_register(&b->misc);
    if (rc != 0)
        hsm_sbuf_drop(cpu, id);
    return rc;
}

/* Shutdown, reboot, kexec: the next owner of this RAM must not get trace
 * entries. The memory is not freed; unload still unregisters (a no-op). */
static int hsm_trace_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
    u64 w;

    (void)nb;
    (void)action;
    (void)data;
    for (unsigned int cpu = 0; cpu < SBUF_PCPUS; cpu++)
        for (unsigned int id = 0; id < SBUF_IDS; id++)
            if (sbufs[cpu][id].sb != NULL)
                (void)hsm_sbuf_setup(cpu, id, NULL, &w);
    return NOTIFY_DONE;
}

static struct notifier_block hsm_trace_nb = { .notifier_call = hsm_trace_reboot };
static bool hsm_trace_on;

void hsm_trace_init(void)
{
    unsigned int cpu, id = 0;
    int rc = 0;

    for (cpu = 0; cpu < SBUF_PCPUS; cpu++)
        for (id = 0; id < SBUF_IDS; id++)
            if ((rc = hsm_sbuf_add(cpu, id)) != 0)
                goto out;
out:
    if (cpu == 0 && id == 0 && (rc == -ENOSYS || rc == -EPERM)) {
        /* A release hypervisor (no such call), or not the Service VM. */
        pr_info("hsm: no hypervisor trace/log buffers (%d)\n", rc);
        return;
    }
    /* EINVAL for pCPU n's trace buffer: the hypervisor has n pCPUs. */
    if (rc != 0 && !(rc == -EINVAL && cpu > 0 && id == 0))
        pr_warn("hsm: pCPU%u %s buffer: %d; trace stops there\n", cpu, type_of[id], rc);
    if (cpu == 0 && id == 0)
        return;
    pr_info("hsm: trace/log buffers on %u pCPUs\n", cpu);
    register_reboot_notifier(&hsm_trace_nb);
    hsm_trace_on = true;
}

void hsm_trace_exit(void)
{
    if (!hsm_trace_on)
        return;
    unregister_reboot_notifier(&hsm_trace_nb);
    for (unsigned int cpu = 0; cpu < SBUF_PCPUS; cpu++) {
        for (unsigned int id = 0; id < SBUF_IDS; id++) {
            if (sbufs[cpu][id].sb == NULL)
                continue;
            misc_deregister(&sbufs[cpu][id].misc);
            hsm_sbuf_drop(cpu, id);
        }
    }
}
