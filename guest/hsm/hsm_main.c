// SPDX-License-Identifier: GPL-2.0-only
/*
 * acrn_hsm-style character device. The DM reaches EL2 only
 * through this module; it exposes the ABI version and the static-model VM
 * lifecycle (query/pause/resume) as ioctls over vendor hypercalls.
 */
#include <linux/acpi.h>
#ifdef CONFIG_ARM64
#include <linux/arm-smccc.h>
#endif
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/eventfd.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ioctl.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "hsm_uapi.h"
#include "hsm_hc.h"

#define HSM_NAME "acrn_hsm"

/* ACRN io_req slot ABI, copied from hypervisor/include/io_req.h. */
#define HSM_IO_SLOT_SIZE     256U
#define HSM_IO_SLOTS         16U
#define HSM_IO_OFF_MMIO      64U
#define HSM_IO_OFF_VALUE     88U
#define HSM_IO_OFF_KERNEL_HANDLED 132U
#define HSM_IO_OFF_PROCESSED 136U
#define HSM_IO_STATE_PENDING    0U
#define HSM_IO_STATE_COMPLETE   1U
#define HSM_IO_STATE_PROCESSING 2U
#define HSM_IO_STATE_FREE       3U

struct hsm_io_mmio {
    u32 direction;
    u32 reserved;
    u64 address;
    u64 size;
    u64 value;
};

struct hsm_io_slot {
    u32 type;
    u32 completion_polling;
    u32 reserved0[14];
    union {
        struct hsm_io_mmio mmio;    /* 32 bytes */
        u64 data[8];                /* the ACRN union is 64 bytes */
    } reqs;
    u32 reserved1;
    s32 kernel_handled;
    u32 processed;
} __attribute__((aligned(HSM_IO_SLOT_SIZE)));

_Static_assert(sizeof(struct hsm_io_slot) == HSM_IO_SLOT_SIZE, "io_req slot size");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, reqs) == HSM_IO_OFF_MMIO,
               "io_req mmio offset");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, processed) ==
               HSM_IO_OFF_PROCESSED, "io_req processed offset");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, reqs.mmio) ==
               HSM_IO_OFF_MMIO, "io_req mmio body offset");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, reqs.mmio.direction) ==
               HSM_IO_OFF_MMIO, "io_req direction offset");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, reqs.mmio.address) ==
               HSM_IO_OFF_MMIO + 8U, "io_req address offset");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, reqs.mmio.size) ==
               HSM_IO_OFF_MMIO + 16U, "io_req size offset");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, reqs.mmio.value) ==
               HSM_IO_OFF_VALUE, "io_req value offset");
_Static_assert(__builtin_offsetof(struct hsm_io_slot, kernel_handled) ==
               HSM_IO_OFF_KERNEL_HANDLED,
               "io_req kernel_handled offset");

/* ABI 1.3: the 1.0-1.2 request is the first 32 bytes of today's. */
_Static_assert(sizeof(struct hv_hsm_io_req) == 40 &&
               __builtin_offsetof(struct hv_hsm_io_req, type) == HV_HSM_IO_REQ_SIZE_V10,
               "io_req: 1.0-1.2 prefix, then type");

struct hsm_consumer {
    struct mutex lock;              /* serializes START/STOP/exit */
    bool running;
    unsigned int vmid;
    void *page;                     /* memremap(MEMREMAP_WB) */
    struct task_struct *task;
    u64 handled;
    bool done_pending[HSM_IO_SLOTS];/* COMPLETE written, DONE not acked */
    /* the hypervisor's io_req upcall wakes the consumer. */
    bool kick;                      /* set by the upcall, cleared per scan */
    wait_queue_head_t wq;
    /* DM mode -- the thread hands requests to userspace. */
    bool user;
    unsigned long ready;            /* PROCESSING, not yet handed out */
    unsigned long in_dm;            /* handed out, COMPLETE not yet seen */
    wait_queue_head_t dm_wq;        /* IO_REQ_WAIT sleepers */
    /* the attached DM's fd (NULL once it closed: detached, the next
     * ATTACH of this VM adopts the consumer) and which fd took each slot. */
    struct file *dm_file;
    struct file *owner[HSM_IO_SLOTS];
};

/* One consumer per VM it serves, so each VM's device model runs on its
 * own; indexed by vmid. The upcall line is one for all of them. */
#define HSM_IO_VMS 8U
static struct hsm_consumer consumers[HSM_IO_VMS];
static int hsm_irq;                 /* 0: no upcall line in the DT */
/* The Service VM: the hypervisor takes its service-only calls. */
static bool hsm_service;
static struct miscdevice hsm_misc;

/* The consumer `file` attached (ATTACH keeps it in private_data, which
 * misc_open set to the misc device), else NULL. */
static struct hsm_consumer *hsm_fd_consumer(struct file *file)
{
    void *p = READ_ONCE(file->private_data);

    return p == (void *)&hsm_misc ? NULL : p;
}

/* The consumer a call from `file` acts on: the one it attached; for an
 * fd that attached none, a running one in DM mode (`user`) or not, else
 * any running one, else an idle one -- with one consumer, the one there is.
 * The call then checks that `file` may act on it (STOP, WAIT, COMPLETE).
 * shortcut: STOP names no VM, so an fd that attached none (the kernel-mode
 * START and STOP of hsm_test) stops the lowest-numbered such consumer; give
 * STOP a vmid if two of those ever run at once. */
static struct hsm_consumer *hsm_pick(struct file *file, bool user)
{
    struct hsm_consumer *c = hsm_fd_consumer(file), *any = NULL;

    if (c != NULL)
        return c;
    for (u32 v = 0; v < HSM_IO_VMS; v++) {
        c = &consumers[v];
        if (!READ_ONCE(c->running))
            continue;
        if (READ_ONCE(c->user) == user)
            return c;
        if (any == NULL)
            any = c;
    }
    return any != NULL ? any : &consumers[0];
}

#ifdef CONFIG_ARM64
/* The SMCCC vendor hypervisor range carries the call number (ADR-0034). */
#define HSM_HVC(id)  (0x86000000U | (id))

/* that range's Call UID, as hypervisor/arch/arm64/include/arch/
 * hypercall.h answers it (HYPER_UID_W0..W3). */
static const u32 hsm_hv_uid[4] = {
    0xc543d5a4U, 0xd54c61ccU, 0x833f6c87U, 0x3b8e9876U,
};

/* This hypervisor is underneath: an SMCCC 1.1 HVC conduit, and its Call
 * UID. Without EL2 the HVC would fault, under another hypervisor the vendor
 * calls would mean something else. */
static bool hsm_hv_present(void)
{
    struct arm_smccc_res res;

    if (arm_smccc_1_1_get_conduit() != SMCCC_CONDUIT_HVC)
        return false;
    arm_smccc_1_1_hvc(0x8600FF01U, &res);
    return (u32)res.a0 == hsm_hv_uid[0] && (u32)res.a1 == hsm_hv_uid[1] &&
           (u32)res.a2 == hsm_hv_uid[2] && (u32)res.a3 == hsm_hv_uid[3];
}

/* Vendor HVC: x0 = return code, x1 = payload. The helper pins r0-r3. */
static s64 hsm_hvc(u64 id, u64 a1, u64 *ret)
{
    struct arm_smccc_res res;

    arm_smccc_1_1_hvc(HSM_HVC(id), a1, &res);
    /* HC error codes are 64-bit two's complement: HC_EINVAL(-1) IS ~0UL, so
     * there is no safe "SMCCC NOT_SUPPORTED" sentinel here. An unknown vendor
     * id comes back as HC_ENOSYS(-3) from the hypercall table instead. */
    if (ret != NULL)
        *ret = res.a1;
    return (s64)res.a0;
}

/* Two-argument vendor HVC (HC_IO_REQ_DONE: a1=vmid, a2=vcpu). */
static s64 hsm_hvc2(u64 id, u64 a1, u64 a2, u64 *ret)
{
    struct arm_smccc_res res;

    arm_smccc_1_1_hvc(HSM_HVC(id), a1, a2, &res);
    if (ret != NULL)
        *ret = res.a1;
    return (s64)res.a0;
}

/* Five-argument vendor HVC (HC_VM_MEM_REGION: x1..x5 are the call's args). */
s64 hsm_hvc5(u64 id, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 *ret)
{
    struct arm_smccc_res res;

    arm_smccc_1_1_hvc(HSM_HVC(id), a1, a2, a3, a4, a5, &res);
    if (ret != NULL)
        *ret = res.a1;
    return (s64)res.a0;
}
#elif defined(CONFIG_X86_64)
/* ADR-0034: RAX = number in, status out; a1..a5 in RDI, RSI,
 * RDX, R10, R8; RDI = the value out. The hypervisor changes no other GPR.
 * shortcut: AMD only (VMMCALL); the Intel backend needs VMCALL here. */
s64 hsm_hvc5(u64 id, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 *ret)
{
    register u64 rdi asm("rdi") = a1;
    register u64 rsi asm("rsi") = a2;
    register u64 rdx asm("rdx") = a3;
    register u64 r10 asm("r10") = a4;
    register u64 r8 asm("r8") = a5;
    u64 rax = id;

    asm volatile("vmmcall" : "+a"(rax), "+r"(rdi)
                 : "r"(rsi), "r"(rdx), "r"(r10), "r"(r8) : "memory");
    if (ret != NULL)
        *ret = rdi;
    return (s64)rax;
}

static s64 hsm_hvc(u64 id, u64 a1, u64 *ret)
{
    return hsm_hvc5(id, a1, 0, 0, 0, 0, ret);
}

static s64 hsm_hvc2(u64 id, u64 a1, u64 a2, u64 *ret)
{
    return hsm_hvc5(id, a1, a2, 0, 0, 0, ret);
}
#else
#error "hsm: no hypercall instruction for this architecture"
#endif

int hsm_errno(s64 rc)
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
    case HV_HSM_HC_ENOSPC:
        return -ENOSPC;
    default:
        return -EIO;
    }
}

static void hsm_io_handle(struct hsm_consumer *c, unsigned int slot)
{
    void __iomem *base = (void __iomem *)c->page +
                         (size_t)slot * HSM_IO_SLOT_SIZE;
    u32 dir = readl(base + HSM_IO_OFF_MMIO);
    u64 addr = readq(base + HSM_IO_OFF_MMIO + 8);
    u64 size = readq(base + HSM_IO_OFF_MMIO + 16);
    u64 value = readq(base + HSM_IO_OFF_VALUE);

    if (addr == HV_HSM_IO_TEST_IPA && size == 4) {
        if (dir == 0) {
            value = HV_HSM_IO_READ_MAGIC;
        } else if ((u32)value != HV_HSM_IO_WRITE_MAGIC) {
            pr_warn("hsm: io_req write value 0x%llx != magic\n",
                    (unsigned long long)value);
        }
    } else {
        pr_warn("hsm: unexpected io_req addr=0x%llx size=%llu dir=%u\n",
                (unsigned long long)addr, (unsigned long long)size, dir);
    }

    if (dir == 0)
        writeq(value, base + HSM_IO_OFF_VALUE);
    /* writel carries the dma_wmb; the state publish is ordered after value. */
    writel(HSM_IO_STATE_COMPLETE, base + HSM_IO_OFF_PROCESSED);
    c->done_pending[slot] = true;
}

/* ADR-0040: lifeline events go to a DM's eventfd. The upcall that
 * announces them is the io_req one; the ISR only schedules the work, which
 * queries every registered VM and signals those whose sequence moved. */
#define HSM_EVENT_VMS 8U
static DEFINE_SPINLOCK(event_lock);
static struct {
    struct eventfd_ctx *ctx;        /* NULL: not registered */
    struct file *file;              /* the registering fd */
    u8 seq;                         /* last lifeline sequence signalled */
} vm_events[HSM_EVENT_VMS];
static unsigned int vm_events_nr;   /* the ISR skips the work at 0 */

static void hsm_event_work_fn(struct work_struct *w)
{
    (void)w;
    for (unsigned int v = 0; v < HSM_EVENT_VMS; v++) {
        struct eventfd_ctx *ctx = READ_ONCE(vm_events[v].ctx);
        u64 s = 0;

        if (ctx == NULL || hsm_hvc2(HV_HSM_HC_VM_QUERY, v, 0, &s) != 0)
            continue;
        /* Only for the registration we queried for: a new one meanwhile
         * took its own baseline, which a stale `s` must not roll back. */
        spin_lock(&event_lock);
        if (vm_events[v].ctx == ctx &&
            vm_events[v].seq != (u8)HV_HSM_VM_QUERY_EVENT_SEQ(s)) {
            vm_events[v].seq = (u8)HV_HSM_VM_QUERY_EVENT_SEQ(s);
            eventfd_signal(vm_events[v].ctx);
        }
        spin_unlock(&event_lock);
    }
}
static DECLARE_WORK(hsm_event_work, hsm_event_work_fn);

static irqreturn_t hsm_upcall_isr(int irq, void *dev)
{
    (void)dev;
    /* one line for every VM: each consumer rescans its own page */
    for (u32 v = 0; v < HSM_IO_VMS; v++) {
        WRITE_ONCE(consumers[v].kick, true);
        wake_up(&consumers[v].wq);
    }
    if (READ_ONCE(vm_events_nr) != 0U)
        schedule_work(&hsm_event_work);   /* no hypercall in the ISR */
    return IRQ_HANDLED;
}

static long hsm_setup_event_fd(const struct hv_hsm_vm_event_fd *e, struct file *file)
{
    struct eventfd_ctx *ctx = NULL, *old = NULL;
    u64 s = 0;
    long rc = 0;

    if (e->vmid >= HSM_EVENT_VMS)
        return -EINVAL;
    if (hsm_irq <= 0)
        return -ENODEV;                 /* interrupt-driven only */
    if (e->fd >= 0) {
        s64 hrc = hsm_hvc2(HV_HSM_HC_VM_QUERY, e->vmid, 0, &s);

        if (hrc != 0)
            return hsm_errno(hrc);
        ctx = eventfd_ctx_fdget(e->fd);
        if (IS_ERR(ctx))
            return PTR_ERR(ctx);
    }
    spin_lock(&event_lock);
    if (ctx != NULL) {
        if (vm_events[e->vmid].ctx != NULL) {
            rc = -EBUSY;
        } else {
            /* The baseline: only events after this are signalled. */
            vm_events[e->vmid].ctx = ctx;
            vm_events[e->vmid].file = file;
            vm_events[e->vmid].seq = (u8)HV_HSM_VM_QUERY_EVENT_SEQ(s);
            WRITE_ONCE(vm_events_nr, vm_events_nr + 1U);
            ctx = NULL;
        }
    } else if (vm_events[e->vmid].ctx == NULL) {
        rc = -EINVAL;
    } else if (vm_events[e->vmid].file != file) {
        rc = -EPERM;
    } else {
        old = vm_events[e->vmid].ctx;
        vm_events[e->vmid].ctx = NULL;
        vm_events[e->vmid].file = NULL;
        WRITE_ONCE(vm_events_nr, vm_events_nr - 1U);
    }
    spin_unlock(&event_lock);
    if (ctx != NULL)
        eventfd_ctx_put(ctx);
    if (old != NULL)
        eventfd_ctx_put(old);
    return rc;
}

/* VM_DESTROY took vmid: its registration ends with it, whoever made it
 * (as its ioeventfds), its holder signalled once to look. Under mem_lock,
 * as SETUP_VM_EVENT_FD: a holder that still finds its registration knows
 * no DESTROY has passed since it registered. */
static void hsm_event_end(unsigned int vmid)
{
    struct eventfd_ctx *gone = NULL;

    if (vmid >= HSM_EVENT_VMS)
        return;
    spin_lock(&event_lock);
    gone = vm_events[vmid].ctx;
    if (gone != NULL) {
        eventfd_signal(gone);
        vm_events[vmid].ctx = NULL;
        vm_events[vmid].file = NULL;
        WRITE_ONCE(vm_events_nr, vm_events_nr - 1U);
    }
    spin_unlock(&event_lock);
    if (gone != NULL)
        eventfd_ctx_put(gone);
}

/* Drop the registrations `file` holds (every one when file is NULL). */
static void hsm_event_release(struct file *file)
{
    struct eventfd_ctx *gone[HSM_EVENT_VMS] = { NULL };

    spin_lock(&event_lock);
    for (unsigned int v = 0; v < HSM_EVENT_VMS; v++) {
        if (vm_events[v].ctx == NULL || (file != NULL && vm_events[v].file != file))
            continue;
        gone[v] = vm_events[v].ctx;
        vm_events[v].ctx = NULL;
        vm_events[v].file = NULL;
        WRITE_ONCE(vm_events_nr, vm_events_nr - 1U);
    }
    spin_unlock(&event_lock);
    for (unsigned int v = 0; v < HSM_EVENT_VMS; v++)
        if (gone[v] != NULL)
            eventfd_ctx_put(gone[v]);
}

/* a write an ioeventfd claims is complete once its eventfd is
 * signalled (ACRN kernel_handled); its DONE goes out like any other. */
static bool hsm_io_ioeventfd(struct hsm_consumer *c, unsigned int slot,
                             void __iomem *base)
{
    if (!hsm_ioeventfd_io(c->vmid, readl(base), readl(base + HSM_IO_OFF_MMIO),
                          readq(base + HSM_IO_OFF_MMIO + 8),
                          readq(base + HSM_IO_OFF_MMIO + 16),
                          readq(base + HSM_IO_OFF_VALUE)))
        return false;
    writel(1, base + HSM_IO_OFF_KERNEL_HANDLED);
    writel(HSM_IO_STATE_COMPLETE, base + HSM_IO_OFF_PROCESSED);
    c->done_pending[slot] = true;
    return true;
}

static int hsm_io_thread(void *arg)
{
    struct hsm_consumer *c = arg;

    while (!kthread_should_stop()) {
        bool busy = false, progress = false;

        /* Cleared before the scan, with a full barrier: the clear must be
         * visible before the slot loads below, or an upcall that lands in
         * between is overwritten and the consumer sleeps on a PENDING slot. */
        smp_store_mb(c->kick, false);

        for (u32 i = 0; i < HSM_IO_SLOTS; i++) {
            void __iomem *base = (void __iomem *)c->page +
                                 (size_t)i * HSM_IO_SLOT_SIZE;

            /* acquire: pairs with COMPLETE's release, so the slot (and the
             * hypervisor's read of it in the DONE) sees COMPLETE */
            if (smp_load_acquire(&c->done_pending[i])) {
                /* Resumable: never give up on EBUSY while the slot is
                 * COMPLETE, or the vCPU stays BLOCKED_IO forever. */
                u64 unused = 0;
                s64 rc = hsm_hvc2(HV_HSM_HC_IO_REQ_DONE, c->vmid, i, &unused);
                u32 st = readl(base + HSM_IO_OFF_PROCESSED);

                if (rc == 0) {
                    c->done_pending[i] = false;
                    c->handled++;
                    progress = true;
                } else if (rc == HV_HSM_HC_EBUSY &&
                           (st == HSM_IO_STATE_FREE ||
                            st == HSM_IO_STATE_PENDING)) {
                    /* Only the hypervisor moves a COMPLETE slot to FREE or
                     * PENDING, by freeing it (a reset): nothing is owed any
                     * more. Never on PROCESSING, a state this slot had
                     * before COMPLETE. A pass more: the restarted vCPU may
                     * have published again, its upcall spent on this pass. */
                    c->done_pending[i] = false;
                    progress = true;
                } else if (rc == HV_HSM_HC_EBUSY) {
                    busy = true;
                } else {
                    /* Deliberate deviation from "retry until OK": a target
                     * that can no longer accept DONE (ENODEV/EINVAL, e.g. the
                     * VM went off) would make this module impossible to stop.
                     * EBUSY is the only resumable error. */
                    pr_warn("hsm: io_req done vmid=%u slot=%u rc=%lld\n",
                            c->vmid, i, (long long)rc);
                    c->done_pending[i] = false;
                }
            } else if (readl(base + HSM_IO_OFF_PROCESSED) ==
                       HSM_IO_STATE_PENDING) {
                writel(HSM_IO_STATE_PROCESSING,
                       base + HSM_IO_OFF_PROCESSED);
                if (hsm_io_ioeventfd(c, i, base)) {
                    progress = true;    /* its DONE goes out next pass */
                } else if (c->user) {
                    /* DM mode: COMPLETE kicks this thread for the DONE. */
                    set_bit(i, &c->ready);
                    wake_up(&c->dm_wq);
                } else {
                    hsm_io_handle(c, i);
                    progress = true;    /* its DONE goes out next pass */
                }
            }
        }

        /* Sleep only when a pass found nothing to do: a handled request
         * still owes its DONE, and no upcall will announce that. */
        if (busy)
            usleep_range(1000, 2000);   /* let the target's pCPU run */
        else if (!progress)
            wait_event_interruptible(c->wq, READ_ONCE(c->kick) ||
                                            kthread_should_stop());
    }
    return 0;
}

static long hsm_io_req_begin(unsigned int vmid, bool user, struct file *file)
{
    struct hsm_consumer *c, *o = hsm_fd_consumer(file);
    u64 ipa = 0;
    s64 rc;

    if (vmid >= HSM_IO_VMS)
        return -ENODEV;
    c = &consumers[vmid];
    /* one VM per fd at a time: its WAIT and COMPLETE name no VM */
    if (user && o != NULL && o != c && READ_ONCE(o->dm_file) == file)
        return -EBUSY;
    if (mutex_lock_interruptible(&c->lock))
        return -ERESTARTSYS;
    if (c->running) {
        /* a DM that died left the consumer running, detached, with
         * its requests back in `ready`; a new DM of the same VM takes over
         * and serves them. */
        if (user && c->user && c->dm_file == NULL) {
            c->dm_file = file;
            WRITE_ONCE(file->private_data, c);
            mutex_unlock(&c->lock);
            return 0;
        }
        mutex_unlock(&c->lock);
        return -EBUSY;
    }
    /* Interrupt-driven only: without the upcall line nothing would wake the
     * consumer (no polling fallback). */
    if (hsm_irq <= 0) {
        mutex_unlock(&c->lock);
        return -ENODEV;
    }

    rc = hsm_hvc(HV_HSM_HC_IO_REQ_PAGE, vmid, &ipa);
    if (rc != 0) {
        mutex_unlock(&c->lock);
        return hsm_errno(rc);
    }
    c->page = memremap((resource_size_t)ipa, HSM_IO_SLOT_SIZE * HSM_IO_SLOTS,
                       MEMREMAP_WB);
    if (c->page == NULL) {
        mutex_unlock(&c->lock);
        return -ENOMEM;
    }

    c->vmid = vmid;
    c->handled = 0;
    c->user = user;
    c->ready = 0;
    c->in_dm = 0;
    c->dm_file = user ? file : NULL;
    memset(c->owner, 0, sizeof(c->owner));
    memset(c->done_pending, 0, sizeof(c->done_pending));
    /* A slot still PROCESSING or COMPLETE was a consumer's that is gone:
     * an unload kept the page with it owed. Only a consumer writes those
     * states, and a STOP leaves none; a reset or destroy frees the slot.
     * So its vCPU still waits on it: serve it again (a write the gone DM
     * already did is done twice, as after a takeover), or send the DONE
     * it never got. Atomic against that free, which needs no lock of
     * ours (a guest's own reset); the thread drops a DONE whose slot a
     * free beat it to. */
    for (u32 i = 0; i < HSM_IO_SLOTS; i++) {
        u32 *st = (u32 *)(c->page + (size_t)i * HSM_IO_SLOT_SIZE +
                          HSM_IO_OFF_PROCESSED);

        if (cmpxchg(st, HSM_IO_STATE_PROCESSING, HSM_IO_STATE_PENDING) ==
            HSM_IO_STATE_COMPLETE)
            c->done_pending[i] = true;
    }
    c->task = kthread_run(hsm_io_thread, c, "hsm-io-req/%u", vmid);
    if (IS_ERR(c->task)) {
        long err = PTR_ERR(c->task);

        c->task = NULL;
        memunmap(c->page);
        c->page = NULL;
        mutex_unlock(&c->lock);
        return err;
    }
    if (user)
        WRITE_ONCE(file->private_data, c);
    WRITE_ONCE(c->running, true);
    mutex_unlock(&c->lock);
    return 0;
}

/* Serializes the ATTACHes: "one VM per fd" is checked and claimed under
 * it, or two ATTACHes on one fd, of two VMs, could both pass the check. */
static DEFINE_MUTEX(hsm_attach_lock);

static long hsm_io_req_start(unsigned int vmid, bool user, struct file *file)
{
    long rc;

    if (!user)
        return hsm_io_req_begin(vmid, false, file);
    if (mutex_lock_interruptible(&hsm_attach_lock))
        return -ERESTARTSYS;
    rc = hsm_io_req_begin(vmid, true, file);
    mutex_unlock(&hsm_attach_lock);
    return rc;
}

/* A request is still owed to a blocked vCPU: ready, handed to the DM, or
 * completed but not yet acknowledged by the hypervisor. */
static bool hsm_io_outstanding(struct hsm_consumer *c)
{
    /* Read in the order slots move (ready -> in_dm -> done_pending, each set
     * before the previous is cleared), so a slot in transit is seen once.
     * release() also moves in_dm -> ready; every caller of this
     * holds the consumer lock, which release() takes too. */
    if (READ_ONCE(c->ready) != 0UL)
        return true;
    smp_rmb();
    if (READ_ONCE(c->in_dm) != 0UL)
        return true;
    smp_rmb();
    for (u32 i = 0; i < HSM_IO_SLOTS; i++)
        if (READ_ONCE(c->done_pending[i]))
            return true;
    return false;
}

static long hsm_io_req_stop(struct file *file, u64 *handled)
{
    struct hsm_consumer *c = hsm_pick(file, false);

    if (mutex_lock_interruptible(&c->lock))
        return -ERESTARTSYS;
    if (!c->running) {
        mutex_unlock(&c->lock);
        return -EINVAL;
    }
    /* A DM consumer only from the fd that attached it, while it holds it
     * or after its DM died (detached). A stale fd -- it stopped the VM's
     * consumer, another fd attached it since, private_data still names it
     * -- is refused while that DM lives, and can stop it once detached,
     * as any fd that attached it once. Any fd stops a kernel-mode one. */
    if (c->user && (hsm_fd_consumer(file) != c ||
                    (c->dm_file != NULL && c->dm_file != file))) {
        mutex_unlock(&c->lock);
        return -EPERM;
    }
    if (hsm_io_outstanding(c)) {
        mutex_unlock(&c->lock);
        return -EBUSY;   /* a vCPU is still blocked; keep the page */
    }

    if (c->task != NULL)
        kthread_stop(c->task);
    c->task = NULL;

    if (hsm_io_outstanding(c)) {
        /* A request raced the stop. Nobody else can retire its DONE once
         * the thread is gone, so restart the consumer and keep the page; a
         * later STOP sees a live thread and retries cleanly. */
        c->task = kthread_run(hsm_io_thread, c, "hsm-io-req/%u", c->vmid);
        if (IS_ERR(c->task))
            c->task = NULL;
        mutex_unlock(&c->lock);
        return -EBUSY;
    }

    WRITE_ONCE(c->running, false);
    c->dm_file = NULL;                  /* non-NULL only while running */
    wake_up_all(&c->dm_wq);             /* WAIT returns ENODEV */
    memunmap(c->page);
    c->page = NULL;
    *handled = c->handled;
    mutex_unlock(&c->lock);
    return 0;
}

/* Under the consumer lock: a slot handed out goes back to `ready`, set
 * before it leaves in_dm, so STOP always sees it owed. */
static void hsm_io_unclaim(struct hsm_consumer *c, unsigned int slot)
{
    c->owner[slot] = NULL;
    set_bit(slot, &c->ready);
    smp_mb__before_atomic();
    clear_bit(slot, &c->in_dm);
}

/* hand the lowest ready request to the DM -- only to the
 * attached DM's fd, which then owns the slot. `size` bytes of it go to
 * `arg` (the 1.0-1.2 calls take the first 32). */
static long hsm_io_req_wait(void __user *arg, size_t size, struct file *file)
{
    struct hsm_consumer *c = hsm_pick(file, true);
    struct hv_hsm_io_req r;
    void __iomem *base;
    unsigned int slot;
    int rc;

    /* ENODEV once stopped (the uapi's word): a DM that polls is never asleep
     * in here when someone else stops the consumer, it comes in afterwards. */
    if (!READ_ONCE(c->running))
        return -ENODEV;
    if (!c->user)
        return -EINVAL;
    if (READ_ONCE(c->dm_file) != file)
        return -EPERM;      /* fail now, not after the next request */
    for (;;) {
        rc = wait_event_interruptible(c->dm_wq, READ_ONCE(c->ready) != 0UL ||
                                                !READ_ONCE(c->running));
        if (rc != 0)
            return rc;
        /* Claim and read under the consumer lock: two waiters cannot take
         * one slot, and STOP cannot unmap the page meanwhile. In DM before
         * leaving ready, so STOP always sees the slot owed. */
        if (mutex_lock_interruptible(&c->lock))
            return -ERESTARTSYS;
        if (!c->running) {
            mutex_unlock(&c->lock);
            return -ENODEV;
        }
        if (c->dm_file != file) {
            mutex_unlock(&c->lock);
            return -EPERM;
        }
        if (READ_ONCE(c->ready) != 0UL)
            break;
        mutex_unlock(&c->lock);         /* another waiter took it */
    }
    slot = __ffs(READ_ONCE(c->ready));
    c->owner[slot] = file;
    set_bit(slot, &c->in_dm);
    clear_bit(slot, &c->ready);
    base = (void __iomem *)c->page + (size_t)slot * HSM_IO_SLOT_SIZE;
    r.slot = slot;
    r.type = readl(base);
    r.reserved = 0;
    r.dir = readl(base + HSM_IO_OFF_MMIO);
    r.addr = readq(base + HSM_IO_OFF_MMIO + 8);
    r.size = readq(base + HSM_IO_OFF_MMIO + 16);
    r.value = readq(base + HSM_IO_OFF_VALUE);
    mutex_unlock(&c->lock);
    /* Outside the lock: a fault on `arg` may block. */
    if (copy_to_user(arg, &r, size) == 0)
        return 0;
    /* The DM never got it: give it back, or the vCPU waits on it until
     * this fd closes. Still ours unless another thread of this fd
     * completed it meanwhile. */
    mutex_lock(&c->lock);
    if (c->owner[slot] == file && test_bit(slot, &c->in_dm)) {
        hsm_io_unclaim(c, slot);
        wake_up(&c->dm_wq);
    }
    mutex_unlock(&c->lock);
    return -EFAULT;
}

/* the DM's result. Under the consumer lock: two COMPLETEs of
 * one slot, or a COMPLETE racing STOP's unmap, are serialized -- the second
 * finds the slot no longer in_dm. COMPLETE + done_pending before the slot
 * leaves in_dm, so STOP always sees it owed; the thread sends the DONE.
 * Only the fd that took the slot may complete it. */
static long hsm_io_req_complete(const struct hv_hsm_io_req *r,
                                struct file *file)
{
    struct hsm_consumer *c = hsm_pick(file, true);
    void __iomem *base;

    if (r->slot >= HSM_IO_SLOTS)
        return -EINVAL;
    if (mutex_lock_interruptible(&c->lock))
        return -ERESTARTSYS;
    if (!test_bit(r->slot, &c->in_dm)) {
        mutex_unlock(&c->lock);
        return -EINVAL;
    }
    if (c->owner[r->slot] != file) {
        mutex_unlock(&c->lock);
        return -EPERM;
    }
    c->owner[r->slot] = NULL;
    base = (void __iomem *)c->page + (size_t)r->slot * HSM_IO_SLOT_SIZE;
    if (readl(base + HSM_IO_OFF_MMIO) == HV_HSM_IO_DIR_READ)
        writeq(r->value, base + HSM_IO_OFF_VALUE);
    writel(HSM_IO_STATE_COMPLETE, base + HSM_IO_OFF_PROCESSED);
    /* release: the thread that sees done_pending sees COMPLETE too */
    smp_store_release(&c->done_pending[r->slot], true);
    smp_mb__before_atomic();
    clear_bit(r->slot, &c->in_dm);
    mutex_unlock(&c->lock);
    smp_mb();                           /* done_pending before the kick */
    WRITE_ONCE(c->kick, true);
    wake_up(&c->wq);
    return 0;
}

/* an fd is gone (closed, or its process died). Every request it
 * held goes back to `ready`, and if it was the attached DM's the consumer
 * stays running, detached, until a new DM of this VM attaches -- the
 * blocked vCPUs wait instead of being stranded. Under the consumer lock,
 * so STOP's "outstanding" check never sees a slot in transit. */
static int hsm_release(struct inode *inode, struct file *file)
{
    (void)inode;
    hsm_event_release(file);
    hsm_fds_release(file, -1);
    /* every consumer, by pointer: private_data names only the last one
     * this fd attached */
    for (u32 v = 0; v < HSM_IO_VMS; v++) {
        struct hsm_consumer *c = &consumers[v];

        mutex_lock(&c->lock);
        if (c->running && c->user) {
            for (u32 i = 0; i < HSM_IO_SLOTS; i++) {
                if (c->owner[i] == file && test_bit(i, &c->in_dm))
                    hsm_io_unclaim(c, i);
            }
            if (c->dm_file == file)
                c->dm_file = NULL;
        }
        mutex_unlock(&c->lock);
    }
    return 0;
}

static long hsm_io_probe(u32 *out)
{
    void __iomem *p;
    u32 v;

    /* Test-only: the address is forwarded to a DM in the VMs it serves;
     * in the Service VM it is whatever the board puts there. */
    if (hsm_service)
        return -EPERM;
    p = ioremap((phys_addr_t)HV_HSM_IO_TEST_IPA, 4);
    if (p == NULL)
        return -ENOMEM;
    v = readl(p);                       /* forwarded to the Service VM */
    writel(HV_HSM_IO_WRITE_MAGIC, p);   /* forwarded too */
    iounmap(p);
    if (v != HV_HSM_IO_READ_MAGIC)
        return -EIO;
    *out = v;
    return 0;
}

/* ── one module-owned page mapped into a target VM ───────────── */

/* mem_lock also guards the memseg records below; it orders after the
 * VM's consumer lock (DESTROY holds both). */
static DEFINE_MUTEX(mem_lock);
/* The page and where it is mapped; NULL: not mapped. It goes back to the
 * kernel only once no second stage maps it: an UNMAP of that very place,
 * or the VM's DESTROY. */
static void *mem_page;
static unsigned int mem_vmid;
static u64 mem_ipa;

/* A pause is a request (ADR-0028); the mapping call needs EXEC_QUIESCED.
 * Its caller holds mem_lock across these sleeps (up to ~200 ms): memseg
 * ioctls and DESTROY wait meanwhile, acceptable for a debug interface. */
static int hsm_mem_wait_quiesced(unsigned int vmid)
{
    for (int i = 0; i < 200; i++) {
        u64 state = 0;
        s64 rc = hsm_hvc2(HV_HSM_HC_VM_QUERY, vmid, 0, &state);

        if (rc != 0)
            return hsm_errno(rc);
        /* only a STARTED VM pauses; the hypervisor judges the others
         * (a CREATED one it edits as it is, ADR-0038) */
        if (HV_HSM_VM_QUERY_LC(state) != 2U)
            return 0;
        if ((state & HV_HSM_VM_QUERY_PAUSED) &&
            (state & HV_HSM_VM_QUERY_QUIESCED))
            return 0;
        msleep(1);
    }
    return -EBUSY;
}

static long hsm_mem_region_locked(struct hv_hsm_mem_region *r)
{
    s64 rc;

    if (r->len != PAGE_SIZE)
        return -EINVAL;      /* ponytail: one page per call */

    if (r->op == HV_HSM_MEM_OP_MAP) {
        void *page;

        if (mem_page != NULL)
            return -EBUSY;   /* mapped: neither rewritten nor moved */
        rc = hsm_mem_wait_quiesced(r->vmid);
        if (rc != 0)
            return rc;
        page = (void *)__get_free_page(GFP_KERNEL);
        if (page == NULL)
            return -ENOMEM;
        memset(page, (int)r->pattern, PAGE_SIZE);
        /* Ordinary guest RAM: R/W/X, write-back (ADR-0034). */
        rc = hsm_hvc5(HV_HSM_HC_VM_MEM_REGION, r->vmid,
                      HV_HSM_MEM_OP_MAP | HV_HSM_HC_MEM_R | HV_HSM_HC_MEM_W |
                      HV_HSM_HC_MEM_X,
                      r->ipa, page_to_phys(virt_to_page(page)), r->len,
                      NULL);
        if (rc != 0) {
            free_page((unsigned long)page);   /* a failed MAP keeps nothing */
            return hsm_errno(rc);
        }
        mem_page = page;
        mem_vmid = r->vmid;
        mem_ipa = r->ipa;
        return 0;
    }

    if (r->op == HV_HSM_MEM_OP_UNMAP) {
        if (mem_page == NULL || r->vmid != mem_vmid || r->ipa != mem_ipa)
            return -EINVAL;  /* not where the page is: not ours to unmap */
        rc = hsm_mem_wait_quiesced(r->vmid);
        if (rc != 0)
            return rc;
        rc = hsm_hvc5(HV_HSM_HC_VM_MEM_REGION, r->vmid, HV_HSM_MEM_OP_UNMAP,
                      r->ipa, 0, r->len, NULL);
        if (rc != 0)
            return hsm_errno(rc);
        free_page((unsigned long)mem_page);
        mem_page = NULL;
        return 0;
    }
    return -EINVAL;
}

static long hsm_mem_region(struct hv_hsm_mem_region *r)
{
    long rc;

    mutex_lock(&mem_lock);
    rc = hsm_mem_region_locked(r);
    mutex_unlock(&mem_lock);
    return rc;
}

/* Under mem_lock; after vmid is gone from the hypervisor, its second
 * stage with it. */
static void hsm_mem_page_release(unsigned int vmid)
{
    if (mem_page != NULL && mem_vmid == vmid) {
        free_page((unsigned long)mem_page);
        mem_page = NULL;
    }
}

/*
 * ADR-0038: memory a device model supplies to a post-launched VM -- its RAM
 * and (ABI 1.9) the memory BARs it backs. A few records per VM; a region's
 * pages stay pinned until its UNSET_MEMSEG or the VM's DESTROY succeeds --
 * releasing them while its second stage still maps them would hand the
 * Service VM pages another VM can write. Under mem_lock.
 */
#define HSM_MEMSEG_VMS 8U
#define HSM_MEMSEGS    4U   /* per VM: RAM, an ivshmem BAR, room to spare */
static struct hsm_memseg {
    u64 gpa;
    struct page **pages;    /* NULL: a free record */
    unsigned long npages;
} memseg[HSM_MEMSEG_VMS][HSM_MEMSEGS];

static void hsm_memseg_unpin(struct hsm_memseg *s)
{
    unpin_user_pages_dirty_lock(s->pages, s->npages, true);
    kvfree(s->pages);
    s->pages = NULL;
    s->npages = 0;
}

/* Under mem_lock; after the VM is gone from the hypervisor. */
static void hsm_memseg_release(unsigned int vmid)
{
    if (vmid >= HSM_MEMSEG_VMS)
        return;
    for (unsigned int i = 0; i < HSM_MEMSEGS; i++)
        if (memseg[vmid][i].pages != NULL)
            hsm_memseg_unpin(&memseg[vmid][i]);
}

/* Under mem_lock: how many of vmid's pages are pinned (the unload warning). */
static unsigned long hsm_memseg_pinned(unsigned int vmid)
{
    unsigned long n = 0;

    for (unsigned int i = 0; i < HSM_MEMSEGS; i++)
        n += memseg[vmid][i].npages;
    return n;
}

static long hsm_set_memseg(const struct hv_hsm_memseg *m)
{
    const u64 prot = HV_HSM_MEM_OP_MAP | HV_HSM_HC_MEM_R | HV_HSM_HC_MEM_W |
                     HV_HSM_HC_MEM_X;
    unsigned long n, i, mapped = 0;
    struct hsm_memseg *seg = NULL;
    struct page **pages;
    long rc = 0;
    int got;

    /* Trust boundary: everything below is the caller's to choose. */
    if (m->vmid >= HSM_MEMSEG_VMS || m->attr != 0 || m->len == 0 ||
        m->len > (1ULL << 30) ||
        ((m->user_vm_pa | m->vma_base | m->len) & (PAGE_SIZE - 1)) != 0 ||
        m->vma_base + m->len < m->vma_base ||
        m->user_vm_pa + m->len < m->user_vm_pa)
        return -EINVAL;
    n = (unsigned long)(m->len >> PAGE_SHIFT);

    mutex_lock(&mem_lock);
    /* A free record, and no overlap: the hypervisor refuses a MAP over
     * mapped pages too, but only after we pinned; refusing here keeps
     * UNSET's exact-match lookup unambiguous. */
    for (i = 0; i < HSM_MEMSEGS; i++) {
        struct hsm_memseg *s = &memseg[m->vmid][i];

        if (s->pages == NULL) {
            seg = seg != NULL ? seg : s;
        } else if (m->user_vm_pa < s->gpa + s->npages * PAGE_SIZE &&
                   s->gpa < m->user_vm_pa + m->len) {
            rc = -EBUSY;
            goto out;
        }
    }
    if (seg == NULL) {
        rc = -EBUSY;                /* ponytail: HSM_MEMSEGS regions per VM */
        goto out;
    }
    pages = kvmalloc_array(n, sizeof(*pages), GFP_KERNEL);
    if (pages == NULL) {
        rc = -ENOMEM;
        goto out;
    }
    got = pin_user_pages_fast((unsigned long)m->vma_base, (int)n,
                              FOLL_WRITE | FOLL_LONGTERM, pages);
    if (got < 0 || (unsigned long)got != n) {
        if (got > 0)
            unpin_user_pages(pages, (unsigned long)got);
        kvfree(pages);
        rc = got < 0 ? got : -EFAULT;
        goto out;
    }

    /* One hypercall per run of pages contiguous in this VM's GPA space (the
     * hypervisor translates every page itself); the target is
     * CREATED (never run) or paused and quiesced -- EBUSY is a failure. */
    for (i = 0; i < n && rc == 0; ) {
        phys_addr_t pa = page_to_phys(pages[i]);
        unsigned long j = i + 1;

        while (j < n && page_to_phys(pages[j]) == pa + (j - i) * PAGE_SIZE)
            j++;
        rc = hsm_errno(hsm_hvc5(HV_HSM_HC_VM_MEM_REGION, m->vmid, prot,
                                m->user_vm_pa + i * PAGE_SIZE, pa,
                                (j - i) * PAGE_SIZE, NULL));
        if (rc == 0)
            mapped = j;
        i = j;
    }
    if (rc != 0) {
        /* All or nothing. If even the rollback fails, the VM may still
         * reach those pages: keep them pinned (leak), never hand them back. */
        if (mapped != 0 &&
            hsm_hvc5(HV_HSM_HC_VM_MEM_REGION, m->vmid, HV_HSM_MEM_OP_UNMAP,
                     m->user_vm_pa, 0, mapped * PAGE_SIZE, NULL) != 0) {
            pr_warn("hsm: vm%u memseg rollback failed; %lu pages kept pinned\n",
                    m->vmid, n);
            /* Still the VM's: recorded, so its DESTROY releases them (and
             * an overlapping SET_MEMSEG is refused meanwhile). */
            *seg = (struct hsm_memseg){ m->user_vm_pa, pages, n };
            goto out;
        }
        unpin_user_pages_dirty_lock(pages, n, true);
        kvfree(pages);
        goto out;
    }
    *seg = (struct hsm_memseg){ m->user_vm_pa, pages, n };
out:
    mutex_unlock(&mem_lock);
    return rc;
}

/* ABI 1.9: the reverse of one SET_MEMSEG. The pages go back only after the
 * hypervisor unmapped them; if it refuses (the VM runs: EBUSY), nothing
 * changes. */
static long hsm_unset_memseg(const struct hv_hsm_memseg *m)
{
    long rc = -EINVAL;

    if (m->vmid >= HSM_MEMSEG_VMS || m->attr != 0 || m->vma_base != 0)
        return -EINVAL;
    mutex_lock(&mem_lock);
    for (unsigned int i = 0; i < HSM_MEMSEGS; i++) {
        struct hsm_memseg *s = &memseg[m->vmid][i];

        if (s->pages == NULL || s->gpa != m->user_vm_pa ||
            s->npages * PAGE_SIZE != m->len)
            continue;
        rc = hsm_errno(hsm_hvc5(HV_HSM_HC_VM_MEM_REGION, m->vmid, HV_HSM_MEM_OP_UNMAP,
                                s->gpa, 0, m->len, NULL));
        if (rc == 0)
            hsm_memseg_unpin(s);
        break;
    }
    mutex_unlock(&mem_lock);
    return rc;
}

static long hsm_gpa2hpa(struct hv_hsm_gpa2hpa *q)
{
    u64 hpa = 0;
    s64 rc = hsm_hvc2(HV_HSM_HC_VM_GPA2HPA, q->vmid, q->gpa, &hpa);

    if (rc != 0)
        return hsm_errno(rc);
    q->hpa = hpa;
    return 0;
}

static long hsm_mem_check(struct hv_hsm_mem_check *c)
{
    void *p;

    /* Test-only: the gate's scratch page, from the VM it is mapped into.
     * Any other address could be the Service VM's kernel memory or MMIO
     * that aborts on a read. */
    if (hsm_service || c->gpa != HV_HSM_MEM_IPA)
        return -EPERM;
    p = memremap(c->gpa, PAGE_SIZE, MEMREMAP_WB);
    if (p == NULL)
        return -ENOMEM;
    c->got = *(volatile u32 *)p;
    memunmap(p);
    return c->got == c->expect ? 0 : -EIO;
}

/* ADR-0036: a peer VM's RAM, mapped by the hypervisor into this
 * Service VM at `ipa`. From the hsm node's "hyper,peer-ram" property
 * (<vmid gpa ipa size>, 64-bit values as two cells); size 0 = none. */
static struct {
    u32 vmid;
    u64 gpa, ipa, size;
} peer_ram;

static void hsm_peer_ram_init(struct device_node *np)
{
    u32 c[7];

    if (of_property_read_u32_array(np, "hyper,peer-ram", c, 7) != 0)
        return;
    peer_ram.vmid = c[0];
    peer_ram.gpa  = (u64)c[1] << 32 | c[2];
    peer_ram.ipa  = (u64)c[3] << 32 | c[4];
    peer_ram.size = (u64)c[5] << 32 | c[6];
    if (!PAGE_ALIGNED(peer_ram.ipa) || !PAGE_ALIGNED(peer_ram.size)) {
        pr_warn("hsm: hyper,peer-ram not page aligned, ignored\n");
        peer_ram.size = 0;
    }
}

/* The device model maps the peer's RAM: offset = gpa - peer_ram.gpa. */
static int hsm_mmap(struct file *file, struct vm_area_struct *vma)
{
    u64 off = (u64)vma->vm_pgoff << PAGE_SHIFT;
    u64 len = vma->vm_end - vma->vm_start;

    (void)file;
    if (peer_ram.size == 0)
        return -ENODEV;
    if (off >= peer_ram.size || len > peer_ram.size - off)
        return -EINVAL;
    /* Never executable here (Stage-2 maps it XN), and only shared: a private
     * mapping would copy-on-write away from the guest's memory. */
    if ((vma->vm_flags & VM_EXEC) || !(vma->vm_flags & VM_SHARED))
        return -EPERM;
    vm_flags_clear(vma, VM_MAYEXEC);
    vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
    return remap_pfn_range(vma, vma->vm_start, (peer_ram.ipa + off) >> PAGE_SHIFT,
                           len, vma->vm_page_prot);
}

static long hsm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    switch (cmd) {
    case HV_HSM_IOCTL_VERSION: {
        u64 ver = 0;
        u32 out;
        s64 rc = hsm_hvc(HV_HSM_HC_VERSION, 0, &ver);

        if (rc != 0)
            return hsm_errno(rc);
        out = (u32)(ver >> 16) << 16 |
              min_t(u32, ver & 0xFFFFU, HV_HSM_ABI_MINOR);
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
    case HV_HSM_IOCTL_VM_RESUME:
    case HV_HSM_IOCTL_VM_CREATE:
    case HV_HSM_IOCTL_VM_START:
    case HV_HSM_IOCTL_VM_RESET:
    case HV_HSM_IOCTL_VM_DESTROY: {
        unsigned int vmid;
        u64 unused = 0;
        /* One hypercall each, same argument; the HSM keeps no VM object --
         * the hypervisor's lifecycle state is the only one (ADR-0037). */
        u64 id = cmd == HV_HSM_IOCTL_VM_PAUSE   ? HV_HSM_HC_VM_PAUSE   :
                 cmd == HV_HSM_IOCTL_VM_RESUME  ? HV_HSM_HC_VM_RESUME  :
                 cmd == HV_HSM_IOCTL_VM_CREATE  ? HV_HSM_HC_VM_CREATE  :
                 cmd == HV_HSM_IOCTL_VM_START   ? HV_HSM_HC_VM_START   :
                 cmd == HV_HSM_IOCTL_VM_RESET   ? HV_HSM_HC_VM_RESET   :
                                                  HV_HSM_HC_VM_DESTROY;

        if (copy_from_user(&vmid, (void __user *)arg, sizeof(vmid)))
            return -EFAULT;
        if (cmd == HV_HSM_IOCTL_VM_RESET || cmd == HV_HSM_IOCTL_VM_DESTROY) {
            long rc;

            /* Trust boundary: the hypervisor frees the VM's io_req slots,
             * so a consumer still serving it would complete into another
             * incarnation's requests (or never retire its own). Refuse
             * until the device model STOPs it -- under the consumer lock,
             * so no ATTACH slips in between. */
            struct hsm_consumer *c = &consumers[vmid < HSM_IO_VMS ? vmid : 0];

            if (mutex_lock_interruptible(&c->lock))
                return -ERESTARTSYS;
            mutex_lock(&mem_lock);
            rc = vmid < HSM_IO_VMS && c->running ? -EBUSY :
                 hsm_errno(hsm_hvc(id, vmid, &unused));
            /* ADR-0038: its RAM is the Service VM's again only now that
             * the VM -- and its second stage -- is gone. */
            if (rc == 0 && cmd == HV_HSM_IOCTL_VM_DESTROY) {
                hsm_memseg_release(vmid);
                hsm_mem_page_release(vmid);
                /* its ioeventfds and irqfds, whoever made them
                 * (a vmid the hypervisor destroyed is small). */
                hsm_fds_release(NULL, (int)vmid);
                hsm_event_end(vmid);
            }
            mutex_unlock(&mem_lock);
            mutex_unlock(&c->lock);
            return rc;
        }
        return hsm_errno(hsm_hvc(id, vmid, &unused));
    }
    case HV_HSM_IOCTL_VM_SET_AFFINITY: {
        struct hv_hsm_vm_affinity a;

        if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
            return -EFAULT;
        if (a.pad != 0)
            return -EINVAL;
        return hsm_errno(hsm_hvc5(HV_HSM_HC_VM_SET_AFFINITY, a.vmid, a.pcpus,
                                  a.nr_vcpus, a.flags, 0, NULL));
    }
    case HV_HSM_IOCTL_IO_REQ_START: {
        unsigned int vmid;

        if (copy_from_user(&vmid, (void __user *)arg, sizeof(vmid)))
            return -EFAULT;
        return hsm_io_req_start(vmid, false, file);
    }
    case HV_HSM_IOCTL_IO_REQ_ATTACH: {
        unsigned int vmid;

        if (copy_from_user(&vmid, (void __user *)arg, sizeof(vmid)))
            return -EFAULT;
        return hsm_io_req_start(vmid, true, file);
    }
    /* The 1.0-1.2 calls carry the request's first 32 bytes (no type). */
    case HV_HSM_IOCTL_IO_REQ_WAIT:
    case HV_HSM_IOCTL_IO_REQ_WAIT_V10:
        return hsm_io_req_wait((void __user *)arg, _IOC_SIZE(cmd), file);
    case HV_HSM_IOCTL_IO_REQ_COMPLETE:
    case HV_HSM_IOCTL_IO_REQ_COMPLETE_V10: {
        struct hv_hsm_io_req r = { 0 };

        if (copy_from_user(&r, (void __user *)arg, _IOC_SIZE(cmd)))
            return -EFAULT;
        return hsm_io_req_complete(&r, file);
    }
    case HV_HSM_IOCTL_IO_REQ_STOP: {
        u64 handled;
        long rc = hsm_io_req_stop(file, &handled);

        if (rc != 0)
            return rc;
        if (copy_to_user((void __user *)arg, &handled, sizeof(handled)))
            return -EFAULT;
        return 0;
    }
    case HV_HSM_IOCTL_MEM_REGION: {
        struct hv_hsm_mem_region r;

        if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
            return -EFAULT;
        return hsm_mem_region(&r);
    }
    case HV_HSM_IOCTL_SETUP_VM_EVENT_FD: {
        struct hv_hsm_vm_event_fd e;
        long rc;

        if (copy_from_user(&e, (void __user *)arg, sizeof(e)))
            return -EFAULT;
        mutex_lock(&mem_lock);      /* ordered with DESTROY's hsm_event_end */
        rc = hsm_setup_event_fd(&e, file);
        mutex_unlock(&mem_lock);
        return rc;
    }
    case HV_HSM_IOCTL_IOEVENTFD: {
        struct hv_hsm_ioeventfd a;

        if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
            return -EFAULT;
        return hsm_ioeventfd_config(&a, file);
    }
    case HV_HSM_IOCTL_IRQFD: {
        struct hv_hsm_irqfd a;

        if (copy_from_user(&a, (void __user *)arg, sizeof(a)))
            return -EFAULT;
        return hsm_irqfd_config(&a, file);
    }
    case HV_HSM_IOCTL_SET_MEMSEG:
    case HV_HSM_IOCTL_UNSET_MEMSEG: {
        struct hv_hsm_memseg m;

        if (copy_from_user(&m, (void __user *)arg, sizeof(m)))
            return -EFAULT;
        return cmd == HV_HSM_IOCTL_SET_MEMSEG ? hsm_set_memseg(&m) : hsm_unset_memseg(&m);
    }
    case HV_HSM_IOCTL_VM_SET_MMIO_WINDOW: {
        struct hv_hsm_mmio_window w;

        if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
            return -EFAULT;
        if (w.flags != 0)
            return -EINVAL;
        return hsm_errno(hsm_hvc5(HV_HSM_HC_VM_SET_MMIO_WINDOW, w.vmid, w.base, w.size,
                                  0, 0, NULL));
    }
    case HV_HSM_IOCTL_GPA2HPA: {
        struct hv_hsm_gpa2hpa q;

        if (copy_from_user(&q, (void __user *)arg, sizeof(q)))
            return -EFAULT;
        {
            long rc = hsm_gpa2hpa(&q);

            if (rc != 0)
                return rc;
        }
        if (copy_to_user((void __user *)arg, &q, sizeof(q)))
            return -EFAULT;
        return 0;
    }
    case HV_HSM_IOCTL_SET_IRQLINE: {
        struct hv_hsm_irqline r;

        if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
            return -EFAULT;
        return hsm_errno(hsm_hvc5(HV_HSM_HC_VM_IRQLINE, r.vmid, r.virq, r.op,
                                  0, 0, NULL));
    }
    case HV_HSM_IOCTL_INJECT_MSI: {
        struct hv_hsm_msi m;

        if (copy_from_user(&m, (void __user *)arg, sizeof(m)))
            return -EFAULT;
        return hsm_errno(hsm_hvc5(HV_HSM_HC_VM_INJECT_MSI, m.vmid, m.addr, m.data,
                                  m.devid, 0, NULL));
    }
    case HV_HSM_IOCTL_SET_PTDEV_INTR:
    case HV_HSM_IOCTL_RESET_PTDEV_INTR: {
        struct hv_hsm_ptdev_intr p;

        if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
            return -EFAULT;
        if (cmd == HV_HSM_IOCTL_RESET_PTDEV_INTR)
            return hsm_errno(hsm_hvc2(HV_HSM_HC_PTDEV_RELEASE, p.vmid, p.phys,
                                      NULL));
        return hsm_errno(hsm_hvc5(HV_HSM_HC_PTDEV_ASSIGN, p.vmid, p.phys,
                                  p.virq, p.flags, 0, NULL));
    }
    case HV_HSM_IOCTL_ASSIGN_DEVICE:
    case HV_HSM_IOCTL_DEASSIGN_DEVICE: {
        struct hv_hsm_dev d;

        if (copy_from_user(&d, (void __user *)arg, sizeof(d)))
            return -EFAULT;
        if (d.flags != 0)
            return -EINVAL;
        return hsm_errno(hsm_hvc5(cmd == HV_HSM_IOCTL_ASSIGN_DEVICE ? HV_HSM_HC_DEV_ASSIGN :
                                  HV_HSM_HC_DEV_DEASSIGN, d.vmid, d.dev, 0, 0, 0, NULL));
    }
    case HV_HSM_IOCTL_VM_RAM: {
        struct hv_hsm_vm_ram r;

        if (copy_from_user(&r, (void __user *)arg, sizeof(r)))
            return -EFAULT;
        if (peer_ram.size == 0 || r.vmid != peer_ram.vmid)
            return -ENODEV;
        r.gpa = peer_ram.gpa;
        r.size = peer_ram.size;
        if (copy_to_user((void __user *)arg, &r, sizeof(r)))
            return -EFAULT;
        return 0;
    }
    case HV_HSM_IOCTL_IRQ_OWNER: {
        struct hv_hsm_irq_owner q;
        u64 word = 0;
        s64 rc;

        if (copy_from_user(&q, (void __user *)arg, sizeof(q)))
            return -EFAULT;
        rc = hsm_hvc2(HV_HSM_HC_IRQ_OWNER, q.irq, 0, &word);
        if (rc != 0)
            return hsm_errno(rc);
        q.owner = (unsigned int)(word & 0x3U);
        q.vmid = (unsigned int)((word >> 8) & 0xFFU);
        if (copy_to_user((void __user *)arg, &q, sizeof(q)))
            return -EFAULT;
        return 0;
    }
    case HV_HSM_IOCTL_MEM_CHECK: {
        struct hv_hsm_mem_check c;
        long rc;

        if (copy_from_user(&c, (void __user *)arg, sizeof(c)))
            return -EFAULT;
        rc = hsm_mem_check(&c);
        if (copy_to_user((void __user *)arg, &c, sizeof(c)))
            return -EFAULT;
        return rc;
    }
    case HV_HSM_IOCTL_IO_PROBE: {
        u32 v;
        long rc = hsm_io_probe(&v);

        if (rc != 0)
            return rc;
        if (copy_to_user((void __user *)arg, &v, sizeof(v)))
            return -EFAULT;
        return 0;
    }
    default:
        return -ENOTTY;
    }
}

/* ADR-0040: readable when IO_REQ_WAIT would not block -- a request
 * is ready, or the consumer is gone (WAIT then answers ENODEV) -- so a DM
 * can wait on this and its event fd together. */
static __poll_t hsm_poll(struct file *file, poll_table *wait)
{
    struct hsm_consumer *c = hsm_pick(file, true);

    poll_wait(file, &c->dm_wq, wait);
    if (!READ_ONCE(c->running) || READ_ONCE(c->ready) != 0UL)
        return EPOLLIN | EPOLLRDNORM;
    return 0;
}

static const struct file_operations hsm_fops = {
    .owner          = THIS_MODULE,
    .unlocked_ioctl = hsm_ioctl,
    .poll           = hsm_poll,
    .mmap           = hsm_mmap,
    .release        = hsm_release,
    .llseek         = noop_llseek,
};

static struct miscdevice hsm_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name  = HSM_NAME,
    .fops  = &hsm_fops,
    .mode  = 0600,
};

/* on x86 the upcall line is the DSDT's HYPR0001 device's IRQ
 * (ADR-0042); ACPI made a platform device for it, which owns the mapping. */
static int hsm_acpi_irq(void)
{
    int irq = 0;
#ifdef CONFIG_ACPI
    struct acpi_device *adev = acpi_dev_get_first_match_dev("HYPR0001", NULL, -1);
    struct device *dev;

    if (adev == NULL)
        return 0;
    dev = acpi_get_first_physical_node(adev);
    if (dev != NULL && dev_is_platform(dev))
        irq = platform_get_irq_optional(to_platform_device(dev), 0);
    acpi_dev_put(adev);
#endif
    return irq > 0 ? irq : 0;
}

static int __init hsm_init(void)
{
    struct device_node *np;
    u64 ver = 0;
    int rc;

#ifdef CONFIG_ARM64
    if (!hsm_hv_present()) {
        pr_err("hsm: no SMCCC 1.1 HVC conduit to this hypervisor\n");
        return -ENODEV;
    }
#endif
    /* shortcut: x86 has no presence check -- VMMCALL without this
     * hypervisor raises #UD; add a CPUID leaf when x86 needs to coexist. */
    /* A different major may have renumbered or re-encoded any call. */
    rc = (int)hsm_hvc(HV_HSM_HC_VERSION, 0, &ver);
    if (rc != 0) {
        pr_err("hsm: hypervisor version call failed: %d\n", rc);
        return -ENODEV;
    }
    if ((ver >> 16) != HV_HSM_ABI_MAJOR) {
        pr_err("hsm: hypervisor ABI %llu.%llu, need major %u\n",
               ver >> 16, ver & 0xFFFFU, HV_HSM_ABI_MAJOR);
        return -EPROTONOSUPPORT;
    }
    /* IRQ_OWNER is service-only and changes nothing */
    hsm_service = hsm_hvc(HV_HSM_HC_IRQ_OWNER, 0, NULL) != HV_HSM_HC_EPERM;

    for (u32 v = 0; v < HSM_IO_VMS; v++) {
        mutex_init(&consumers[v].lock);
        init_waitqueue_head(&consumers[v].wq);
        init_waitqueue_head(&consumers[v].dm_wq);
    }
    np = of_find_compatible_node(NULL, NULL, "hyper,hsm");
    if (np != NULL) {
        hsm_irq = irq_of_parse_and_map(np, 0);
        hsm_peer_ram_init(np);
        of_node_put(np);
    } else {
        hsm_irq = hsm_acpi_irq();
    }
    if (hsm_irq > 0) {
        rc = request_irq(hsm_irq, hsm_upcall_isr, 0, "hsm-upcall",
                         consumers);
        if (rc != 0) {
            pr_warn("hsm: upcall irq %d: %d\n", hsm_irq, rc);
            hsm_irq = 0;
        }
    } else {
        pr_warn("hsm: no hyper,hsm upcall line; io_req consumer disabled\n");
    }
    rc = misc_register(&hsm_misc);
    if (rc != 0) {
        if (hsm_irq > 0)
            free_irq(hsm_irq, consumers);
        return rc;
    }
    hsm_trace_init();   /* never fails the load */
    return 0;
}

static void __exit hsm_exit(void)
{
    bool kept = false;

    hsm_trace_exit();
    misc_deregister(&hsm_misc);
    /* First: every exit path below must leave no handler into this code. */
    if (hsm_irq > 0)
        free_irq(hsm_irq, consumers);
    cancel_work_sync(&hsm_event_work);  /* after free_irq: nothing requeues it */
    hsm_event_release(NULL);
    hsm_fds_release(NULL, -1);          /* empty: every file is closed by now */

    for (u32 v = 0; v < HSM_IO_VMS; v++) {
        struct hsm_consumer *c = &consumers[v];

        mutex_lock(&c->lock);
        if (c->task != NULL) {
            kthread_stop(c->task);
            c->task = NULL;
        }
        if (hsm_io_outstanding(c)) {
            /* Unmapping now would strand a BLOCKED_IO vCPU on a dead page
             * (a pending DONE, or a request still with the DM). Unload is
             * refused by the kernel's module refcount in practice; keep the
             * page (leak) rather than corrupt the target. */
            pr_warn("hsm: vm%u: unload with an io_req outstanding; page kept\n", v);
            mutex_unlock(&c->lock);
            kept = true;
            continue;
        }
        if (c->page != NULL) {
            memunmap(c->page);
            c->page = NULL;
        }
        c->running = false;
        mutex_unlock(&c->lock);
    }
    if (kept) {
        for (unsigned int v = 0; v < HSM_MEMSEG_VMS; v++)
            if (hsm_memseg_pinned(v) != 0)
                pr_warn("hsm: vm%u's %lu RAM pages kept pinned\n", v,
                        hsm_memseg_pinned(v));
        return;
    }
    /* ADR-0038: a VM that still exists may still reach its RAM -- keep
     * those pages pinned (leak) rather than give them back; the same for
     * the module's page. */
    mutex_lock(&mem_lock);
    if (mem_page != NULL) {
        u64 state = 0;

        if (hsm_hvc(HV_HSM_HC_VM_QUERY, mem_vmid, &state) == 0 &&
            HV_HSM_VM_QUERY_LC(state) == 0)
            hsm_mem_page_release(mem_vmid);
        else
            pr_warn("hsm: vm%u still exists; its page at 0x%llx kept\n",
                    mem_vmid, (unsigned long long)mem_ipa);
    }
    for (unsigned int v = 0; v < HSM_MEMSEG_VMS; v++) {
        u64 state = 0;

        if (hsm_memseg_pinned(v) == 0)
            continue;
        if (hsm_hvc(HV_HSM_HC_VM_QUERY, v, &state) == 0 &&
            HV_HSM_VM_QUERY_LC(state) == 0)
            hsm_memseg_release(v);
        else
            pr_warn("hsm: vm%u still exists; its %lu RAM pages kept pinned\n",
                    v, hsm_memseg_pinned(v));
    }
    mutex_unlock(&mem_lock);
}

module_init(hsm_init);
module_exit(hsm_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Hypervisor project");
MODULE_DESCRIPTION("acrn_hsm-style hypervisor service module skeleton");
