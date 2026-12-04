// SPDX-License-Identifier: GPL-2.0-only
/*
 * HSM-010: ioeventfd and irqfd (ACRN drivers/virt/acrn/ioeventfd.c and
 * irqfd.c). An ioeventfd completes a matching guest write in the kernel
 * and signals its eventfd: the io_req never reaches the DM. An irqfd turns
 * each signal of its eventfd into a pulse on a line of the VM through
 * HC_VM_IRQLINE, the call SET_IRQLINE makes. Static slots per VM, owned by
 * the file that registered them (see hsm_uapi.h for when they go).
 *
 * Races. fd_lock covers both tables. The io_req thread matches and signals
 * under it, so a deassign that unlinked an ioeventfd under it may put the
 * eventfd right after. An irqfd's wakeup runs under its eventfd's
 * wait-queue lock and touches only its own slot; the free path takes that
 * lock to unhook the slot (eventfd_ctx_remove_wait_queue), so no wakeup is
 * running or can start once it returns, and only then is the ctx put and
 * the slot reused. ACRN instead adds the irqfd to its list before hooking
 * it, outside the lock, so a racing deassign can unhook what is not hooked
 * yet; here both happen under fd_lock. No POLLHUP shutdown work (ACRN's,
 * KVM's): the slot holds its own ctx reference, so a closed eventfd only
 * leaves an idle slot until the deassign, close or DESTROY.
 */
#include <linux/err.h>
#include <linux/eventfd.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/printk.h>
#include <linux/wait.h>

#include "hsm_uapi.h"
#include "hsm_hc.h"
#include "hsm_ioeventfd.h"

#define HSM_FD_VMS    8U        /* vmids, as the other per-VM tables */
#define HSM_FD_PER_VM 8U        /* registrations of each kind */

static DEFINE_MUTEX(fd_lock);

static struct hsm_ioeventfd {
    struct eventfd_ctx *ctx;    /* NULL: free */
    struct file *file;          /* the registering fd */
    struct hsm_iofd_key key;
    u64 signalled;              /* io_reqs completed in the kernel */
} iofds[HSM_FD_VMS][HSM_FD_PER_VM];

static struct hsm_irqfd {
    struct eventfd_ctx *ctx;    /* NULL: free */
    struct file *file;
    unsigned int vmid, virq;
    unsigned int op;            /* HV_HSM_IRQLINE_PULSE, or HIGH (LEVEL) */
    u64 injected;               /* written by the wakeup only */
    wait_queue_entry_t wait;
    poll_table pt;
} irqfds[HSM_FD_VMS][HSM_FD_PER_VM];

/* Under fd_lock. */
static void hsm_ioeventfd_free(unsigned int vmid, struct hsm_ioeventfd *p)
{
    if (p->key.datamatch)
        pr_info("hsm: vm%u ioeventfd 0x%llx/%u data 0x%llx signalled %llu\n", vmid,
                p->key.addr, p->key.len, p->key.data, p->signalled);
    else
        pr_info("hsm: vm%u ioeventfd 0x%llx/%u any signalled %llu\n", vmid,
                p->key.addr, p->key.len, p->signalled);
    eventfd_ctx_put(p->ctx);
    *p = (struct hsm_ioeventfd){ 0 };
}

/* Under fd_lock. */
static void hsm_irqfd_free(struct hsm_irqfd *q)
{
    u64 cnt;

    eventfd_ctx_remove_wait_queue(q->ctx, &q->wait, &cnt);
    pr_info("hsm: vm%u irqfd line %u injected %llu\n", q->vmid, q->virq, q->injected);
    eventfd_ctx_put(q->ctx);
    q->ctx = NULL;
    q->file = NULL;
}

long hsm_ioeventfd_config(const struct hv_hsm_ioeventfd *a, struct file *file)
{
    const struct hsm_iofd_key k = {
        .addr = a->addr, .data = a->data, .len = a->len,
        .datamatch = (a->flags & HV_HSM_IOEVENTFD_FLAG_DATAMATCH) != 0U,
    };
    struct hsm_ioeventfd *slot = NULL, *hit = NULL;
    struct eventfd_ctx *ctx;
    long rc = 0;

    if (a->vmid >= HSM_FD_VMS || hsm_ioeventfd_check(a) != 0)
        return -EINVAL;
    ctx = eventfd_ctx_fdget(a->fd);
    if (IS_ERR(ctx))
        return PTR_ERR(ctx);
    mutex_lock(&fd_lock);
    for (unsigned int i = 0; i < HSM_FD_PER_VM; i++) {
        struct hsm_ioeventfd *p = &iofds[a->vmid][i];

        if (p->ctx == NULL)
            slot = slot != NULL ? slot : p;
        else if (hsm_ioeventfd_conflict(&p->key, &k))
            hit = p;            /* at most one: conflicts are refused */
    }
    if (a->flags & HV_HSM_IOEVENTFD_FLAG_DEASSIGN) {
        if (hit == NULL || hit->ctx != ctx || hit->file != file ||
            hit->key.len != k.len || hit->key.datamatch != k.datamatch)
            rc = -ENOENT;
        else
            hsm_ioeventfd_free(a->vmid, hit);
    } else if (hit != NULL) {
        rc = -EEXIST;
    } else if (slot == NULL) {
        rc = -ENOSPC;
    } else {
        *slot = (struct hsm_ioeventfd){ .ctx = ctx, .file = file, .key = k };
        ctx = NULL;             /* the slot's reference now */
    }
    mutex_unlock(&fd_lock);
    if (ctx != NULL)
        eventfd_ctx_put(ctx);
    return rc;
}

bool hsm_ioeventfd_io(unsigned int vmid, u32 type, u32 dir, u64 addr, u64 size,
                      u64 value)
{
    bool hit = false;

    if (vmid >= HSM_FD_VMS || type != HV_HSM_IO_TYPE_MMIO ||
        dir != HV_HSM_IO_DIR_WRITE)
        return false;           /* a read still goes to the DM */
    mutex_lock(&fd_lock);
    for (unsigned int i = 0; i < HSM_FD_PER_VM && !hit; i++) {
        struct hsm_ioeventfd *p = &iofds[vmid][i];

        if (p->ctx != NULL && hsm_ioeventfd_match(&p->key, addr, size, value)) {
            eventfd_signal(p->ctx);
            p->signalled++;
            hit = true;
        }
    }
    mutex_unlock(&fd_lock);
    return hit;
}

/* Called with the eventfd's wait-queue lock held and interrupts off: one
 * pulse per signal, as ACRN's irqfd injects one MSI -- or, LEVEL, one
 * HIGH: the hypervisor refuses a pulse on a level line, and lowering it is
 * the DM's (x86 INTx: the driver's ISR read). The count is consumed (KVM's
 * way), so it never fills up. */
static int hsm_irqfd_wakeup(wait_queue_entry_t *wait, unsigned int mode, int sync,
                            void *key)
{
    struct hsm_irqfd *q = container_of(wait, struct hsm_irqfd, wait);
    u64 cnt;

    (void)mode;
    (void)sync;
    if (key_to_poll(key) & EPOLLIN) {
        eventfd_ctx_do_read(q->ctx, &cnt);
        if (hsm_hvc5(HV_HSM_HC_VM_IRQLINE, q->vmid, q->virq, q->op, 0, 0, NULL) == 0)
            q->injected++;
    }
    return 0;
}

static void hsm_irqfd_poll_func(struct file *file, wait_queue_head_t *wqh,
                                poll_table *pt)
{
    (void)file;
    add_wait_queue(wqh, &container_of(pt, struct hsm_irqfd, pt)->wait);
}

long hsm_irqfd_config(const struct hv_hsm_irqfd *a, struct file *file)
{
    struct hsm_irqfd *slot = NULL, *hit = NULL;
    struct eventfd_ctx *ctx;
    struct file *ef;
    long rc = 0;

    if (a->vmid >= HSM_FD_VMS ||
        (a->flags & ~(HV_HSM_IRQFD_FLAG_DEASSIGN | HV_HSM_IRQFD_FLAG_LEVEL)) != 0U)
        return -EINVAL;
    ef = eventfd_fget(a->fd);
    if (IS_ERR(ef))
        return PTR_ERR(ef);
    ctx = eventfd_ctx_fileget(ef);
    mutex_lock(&fd_lock);
    for (unsigned int i = 0; i < HSM_FD_PER_VM; i++) {
        struct hsm_irqfd *q = &irqfds[a->vmid][i];

        if (q->ctx == NULL)
            slot = slot != NULL ? slot : q;
        else if (q->ctx == ctx)
            hit = q;
    }
    if (a->flags & HV_HSM_IRQFD_FLAG_DEASSIGN) {
        if (hit == NULL || hit->file != file)
            rc = -ENOENT;
        else
            hsm_irqfd_free(hit);
    } else if (hit != NULL) {
        rc = -EBUSY;
    } else if (slot == NULL) {
        rc = -ENOSPC;
    } else {
        slot->ctx = ctx;
        slot->file = file;
        slot->vmid = a->vmid;
        slot->virq = a->virq;
        slot->op = a->flags & HV_HSM_IRQFD_FLAG_LEVEL ? HV_HSM_IRQLINE_HIGH
                                                      : HV_HSM_IRQLINE_PULSE;
        slot->injected = 0;
        init_waitqueue_func_entry(&slot->wait, hsm_irqfd_wakeup);
        init_poll_funcptr(&slot->pt, hsm_irqfd_poll_func);
        /* Hooks the wakeup. A count already pending is not injected:
         * the DM registers a fresh eventfd. */
        (void)vfs_poll(ef, &slot->pt);
        ctx = NULL;
    }
    mutex_unlock(&fd_lock);
    if (ctx != NULL)
        eventfd_ctx_put(ctx);
    fput(ef);
    return rc;
}

void hsm_fds_release(const struct file *file, int vmid)
{
    mutex_lock(&fd_lock);
    for (unsigned int v = 0; v < HSM_FD_VMS; v++) {
        if (vmid >= 0 && v != (unsigned int)vmid)
            continue;
        for (unsigned int i = 0; i < HSM_FD_PER_VM; i++) {
            if (iofds[v][i].ctx != NULL && (file == NULL || iofds[v][i].file == file))
                hsm_ioeventfd_free(v, &iofds[v][i]);
            if (irqfds[v][i].ctx != NULL && (file == NULL || irqfds[v][i].file == file))
                hsm_irqfd_free(&irqfds[v][i]);
        }
    }
    mutex_unlock(&fd_lock);
}
