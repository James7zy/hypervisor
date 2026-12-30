/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0038: the DM launches a VM on RAM it supplies and runs it until it
 * powers off or we are stopped. What goes into that RAM is the arch's
 * (arch/<arch>/launch.c: guest_check, guest_load). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "launch.h"
#include "dm.h"
#include "pci_core.h"
#include "virtio.h"

/* [gpa, gpa + len) inside the VM's RAM, without wrapping. */
int launch_addr_ok(const struct vmctx *ctx, uint64_t gpa, size_t len)
{
    return gpa >= ctx->ram_gpa && len <= ctx->ram_size &&
           gpa - ctx->ram_gpa <= ctx->ram_size - len;
}

double launch_now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int launch_pt_add(struct vmctx *ctx, const char *dev)
{
    char *end;
    uint64_t d = strtoull(dev, &end, 0);
    unsigned n = 0;

    if (d == 0 || *end != '\0')
        return -EINVAL;
    for (; n < DM_PT_MAX && ctx->pt_dev[n] != 0; n++)
        if (ctx->pt_dev[n] == d)
            return -EEXIST;
    if (n == DM_PT_MAX)
        return -E2BIG;
    ctx->pt_dev[n] = d;
    return 0;
}

/* Assign ctx->pt_dev[k] and bind its INTx, before START: destroy hands
 * the device back and unbinds the line. 0, or what the HSM refused. */
static int pt_attach(struct vmctx *ctx, unsigned k)
{
    unsigned id = ctx->vmid;
    unsigned long long dev = ctx->pt_dev[k];
    uint32_t host = 0, virq = 0, h = 0, v = 0;
    int rc;

    if ((rc = vm_assign_device(ctx, dev)) != 0) {
        printf("dm: vm%u device 0x%llx: %s\n", id, dev, strerror(-rc));
        return rc;
    }
    printf("dm: vm%u device 0x%llx assigned\n", id, dev);
    /* A PCI function's INTx (an arm64 platform device's lines are the
     * caller's). */
    if (dev > 0xFFFFU)
        return 0;
    rc = guest_pt_intx(dev, &host, &virq);
    if (rc == -ENOENT) {    /* behind a root port: the hypervisor knows its line */
        rc = vm_set_ptdev_intr(ctx, (uint32_t)dev, 0, HV_HSM_PTDEV_LEVEL | HV_HSM_PTDEV_PCI);
        /* refused (an older hypervisor, the line another's): INTx
         * stays off in the device, MSI works as before */
        if (rc == 0)
            printf("dm: vm%u device 0x%llx INTx: the hypervisor's line, bound\n", id, dev);
        else if (rc == -ENODEV)
            printf("dm: vm%u device 0x%llx INTx: none, MSI only\n", id, dev);
        else
            printf("dm: vm%u device 0x%llx INTx: refused (%s), MSI only\n", id, dev,
                   strerror(-rc));
        return 0;
    }
    /* a level line two bus-0 slots share (slot % 4) is bound once; the
     * same host line to another guest line is refused below */
    for (unsigned i = 0; rc == 0 && i < k; i++)
        if (ctx->pt_dev[i] <= 0xFFFFU && guest_pt_intx(ctx->pt_dev[i], &h, &v) == 0 &&
            h == host && v == virq) {
            printf("dm: vm%u device 0x%llx INTx %u -> line %u: shared with 0x%llx\n", id, dev,
                   host, virq, (unsigned long long)ctx->pt_dev[i]);
            return 0;
        }
    if (rc == 0)
        rc = vm_set_ptdev_intr(ctx, host, virq, HV_HSM_PTDEV_LEVEL);
    printf("dm: vm%u device 0x%llx INTx %u -> line %u: %s\n", id, dev, host, virq,
           rc == 0 ? "bound" : strerror(-rc));
    return rc;
}

/* Register for the VM's power events: ctx->evfd, or what was refused. */
static int lifeline_open(struct vmctx *ctx)
{
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int rc = fd < 0 ? -errno : vm_setup_event_fd(ctx, fd);

    if (rc == 0)
        ctx->evfd = fd;
    else if (fd >= 0)
        close(fd);
    return rc;
}

/* Drop it: 0, or -EINVAL / -EPERM if the VM was lost (launch_lost). */
static int lifeline_drop(struct vmctx *ctx)
{
    int rc = vm_setup_event_fd(ctx, -1);

    close(ctx->evfd);
    ctx->evfd = 0;
    return rc;
}

/* Is the VM still the one we registered for? Anyone's VM_DESTROY ends our
 * registration (hsm_uapi.h), so dropping it tells: 0, ours, and
 * registered again at once; 1, destroyed meanwhile -- the vmid may be
 * another model's by now -- or taken by another in between (EBUSY: a
 * --reclaim, which ends the VM), and so for every later ask; else what the
 * HSM refused: ours, but the registration is gone.
 * ponytail: what another process does in these windows goes unseen:
 * - its DESTROY and CREATE after our CREATE and before our SET_MEMSEG,
 *   pci_vm_created or ASSIGN_DEVICE: our RAM, window or device goes to the
 *   new VM, whose own model is then refused (EBUSY), destroys it and has to
 *   be run again; before our registration, we take the new VM for ours;
 * - the same in the microseconds between the drop and the register again,
 *   or between an answer and the ioctl it is for; a --reclaim takes us for
 *   dead between the two: we exit, and with our consumer still attached it
 *   may need a second run;
 * - the same during a guest reset's quiesce wait (2 s at most): the RESET is
 *   the second ioctl after the ask, and hits the new VM if that is paused;
 * - its RESUME between our quiesce wait and the DESTROY: EBUSY, the VM is
 *   left in place (--reclaim takes it).
 * Have the HSM check the caller's registration on START/PAUSE/RESET/DESTROY
 * if models are ever raced so. */
int launch_lost(struct vmctx *ctx)
{
    int rc = vm_setup_event_fd(ctx, -1);

    if (rc == -EINVAL || rc == -EPERM)
        return 1;
    if (rc == 0)
        rc = vm_setup_event_fd(ctx, ctx->evfd);
    if (rc == 0 || rc == -EBUSY)
        return rc != 0;
    printf("dm: vm%u lifeline registration: %s\n", ctx->vmid, strerror(-rc));
    (void)lifeline_drop(ctx);   /* nothing left to ask with: not a lost VM */
    return rc;
}

/* Create the VM and give it ctx->ram_size bytes at ctx->ram_gpa. */
int launch_create(struct vmctx *ctx)
{
    unsigned id = ctx->vmid;
    unsigned long long s = 0;
    int rc;

    if ((rc = vm_create(ctx)) != 0) {
        printf("dm: vm%u create: %s\n", id, strerror(-rc));
        return rc;
    }
    /* ADR-0040: the guest's power-off and reset reach us here. It is also
     * our lifeline -- --reclaim refuses a VM whose registration is held,
     * and it tells whether the VM is still ours -- so before anything that
     * takes time. Refused, nobody would see the power-off: no launch. */
    if ((rc = lifeline_open(ctx)) != 0) {
        printf("dm: vm%u no guest power events: %s\n", id, strerror(-rc));
        return launch_stop(ctx, rc);
    }
    /* before anything runs; the query shows what was adopted. */
    if (ctx->cpu_affinity != NULL &&
        ((rc = vm_set_affinity(ctx, ctx->cpu_affinity,
                               (ctx->rtvm ? HV_HSM_AFFINITY_RT : 0U) |
                               (ctx->pmu ? HV_HSM_AFFINITY_PMU : 0U) |
                               (ctx->tee ? HV_HSM_AFFINITY_TEE : 0U))) != 0 ||
         (rc = vm_query(ctx, &s)) != 0)) {
        printf("dm: vm%u affinity %s: %s\n", id, ctx->cpu_affinity,
               rc == -ENOSPC ? "no room in OP-TEE for another guest" : strerror(-rc));
        return launch_stop(ctx, rc);
    }
    if ((rc = vm_setup_memory(ctx)) != 0) {
        printf("dm: vm%u memory: %s\n", id, strerror(-rc));
        return launch_stop(ctx, rc);
    }
    pci_vm_created(ctx);    /* the PCI window, the BARs it maps */
    printf("dm: vm%u created, %zu MB at 0x%llx\n", id, ctx->ram_size >> 20,
           (unsigned long long)ctx->ram_gpa);
    if (ctx->cpu_affinity != NULL)
        printf("dm: vm%u affinity %s%s\n", id, ctx->cpu_affinity,
               HV_HSM_VM_QUERY_RT(s) ? ", real-time" : "");
    /* one refused: the destroy gives back every one assigned so far */
    for (unsigned k = 0; k < DM_PT_MAX && ctx->pt_dev[k] != 0; k++)
        if ((rc = pt_attach(ctx, k)) != 0)
            return launch_stop(ctx, rc);
    return 0;
}

/* Pause the VM if it runs, by its state and not by what we did: another
 * process may have started, paused or reset it. 1, STARTED and paused (now
 * or before): the quiesce wait is due; 0, not started; or -errno. */
static int pause_started(struct vmctx *ctx)
{
    unsigned long long s = 0;
    int rc = vm_query(ctx, &s);

    if (rc != 0 || HV_HSM_VM_QUERY_LC(s) != 2ULL)
        return rc;
    if ((s & HV_HSM_VM_QUERY_PAUSED) == 0ULL && (rc = vm_pause(ctx)) != 0)
        return rc;
    return 1;
}

/* And wait until it is quiescent: 0 -- at once if not started -- or -errno. */
static int quiesce(struct vmctx *ctx)
{
    int rc = pause_started(ctx);

    return rc > 0 ? vm_wait_quiesced(ctx) : rc;
}

/* The one way to a DESTROY. Pause to quiescence if it runs, destroy, zero
 * and hand the RAM back; rc is the caller's result so far, kept unless it
 * was 0. A VM that is no longer ours (launch_lost) is not touched, only
 * what is ours let go of -- the hypervisor took back the devices passed
 * through: -ESTALE. Asked twice, as the VM may go while we wait. */
int launch_stop(struct vmctx *ctx, int rc)
{
    unsigned id = ctx->vmid;
    int lost = ctx->evfd != 0 && launch_lost(ctx) == 1, drc = 0;

    if (!lost) {
        int prc = quiesce(ctx);
        if (prc != 0) {
            printf("dm: vm%u pause: %s\n", id, strerror(-prc));
            if (rc == 0)
                rc = prc;
        }
    }
    /* devices let go of the RAM first: vhost-net may still write into
     * it from the tap until its rings are taken back */
    virtio_reset_all();
    if (ctx->evfd != 0) {
        int erc = lifeline_drop(ctx);

        lost = lost || erc == -EINVAL || erc == -EPERM;
    }
    if (!lost)
        drc = vm_destroy(ctx);
    /* As ACRN's vm_unsetup_memory: the guest's data must not outlive
     * it. Only after a destroy: until then the VM may still run on it. */
    if (drc == 0 && ctx->launched && ctx->ram != NULL)
        memset(ctx->ram, 0, ctx->ram_size);
    vm_unsetup_memory(ctx);
    if (lost) {
        printf("dm: vm%u destroyed by another process, its vmid left alone\n", id);
        return -ESTALE;
    }
    if (drc != 0) {
        printf("dm: vm%u destroy: %s (left in place)\n", id, strerror(-drc));
        return rc != 0 ? rc : drc;
    }
    printf("dm: vm%u destroyed\n", id);
    return rc;
}

/* Read the file at path into guest RAM at gpa, at most max bytes. */
int launch_load_file(struct vmctx *ctx, const char *path, uint64_t gpa, uint64_t max,
                     size_t *len)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    int rc = 0;

    if (fd < 0)
        return -errno;
    if (fstat(fd, &st) != 0) {
        rc = -errno;
    } else if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size > max ||
               !launch_addr_ok(ctx, gpa, (size_t)st.st_size)) {
        rc = -EFBIG;
    } else {
        uint8_t *dst = (uint8_t *)ctx->ram + (gpa - ctx->ram_gpa);
        size_t done = 0;

        while (done < (size_t)st.st_size) {
            ssize_t r = read(fd, dst + done, (size_t)st.st_size - done);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0) {
                rc = r < 0 ? -errno : -EIO;     /* error, or shrank under us */
                break;
            }
            done += (size_t)r;
        }
        *len = done;
    }
    close(fd);
    return rc;
}

/* The query word's bit 16: the target is the Service VM (the
 * hypervisor's VM_QUERY; the uapi gives it no name). */
#define QUERY_SERVICE (1ULL << 16)

/* --reclaim with the VM's lifeline ours: attach, pause, serve what is
 * owed and stop, wait for quiescence. From the attach on a failure leaves
 * the VM in place and the command can be run again: our fd's close lets
 * go of the consumer, a VM paused by us is not paused again (that is
 * EBUSY), a stopped consumer is started again by the next attach. */
static int reclaim_quiesce(struct vmctx *ctx, unsigned int ver)
{
    struct dm_stats st = { 0 };
    volatile sig_atomic_t stop = 1;     /* dm_run: serve what is owed, then STOP */
    unsigned id = ctx->vmid;
    int rc, started;

    dm_log_wait(DM_LOG_END_MS);         /* the VM runs already */
    /* takes over the consumer of a dead device model, or starts one if
     * none runs (a real-time VM's model never had one) */
    if ((rc = vm_attach_ioreq_client(ctx)) != 0) {
        printf("dm: vm%u attach: %s\n", id, strerror(-rc));
        return rc;
    }
    printf("dm: vm%u attached, ABI %u.%u\n", id, ver >> 16, ver & 0xFFFFU);
    /* asked again: paused, or started, since the first query; no new
     * request while the owed ones are served */
    if ((started = pause_started(ctx)) < 0) {
        printf("dm: vm%u pause: %s\n", id, strerror(-started));
        return started;
    }
    dm_log_wait(0);
    rc = dm_run(ctx, &st, &stop, -1);   /* or DM_STOPPED_ELSEWHERE: stopped too */
    dm_log_wait(DM_LOG_END_MS);
    if (rc < 0) {
        printf("dm: vm%u io_req stop: %s\n", id, strerror(-rc));
        return rc;
    }
    /* a vCPU that waited on a request quiesces once it is served */
    if (started && (rc = vm_wait_quiesced(ctx)) != 0) {
        printf("dm: vm%u quiesce: %s\n", id, strerror(-rc));
        return rc;
    }
    return 0;
}

int launch_reclaim(struct vmctx *ctx, unsigned int ver)
{
    unsigned id = ctx->vmid;
    unsigned long long s = 0;
    int rc = vm_query(ctx, &s);

    if (rc != 0) {
        printf("dm: vm%u reclaim: %s\n", id, strerror(-rc));
        return rc;
    }
    /*
     * Only a VM a device model launched. The Service VM by its query bit
     * (to SET_AFFINITY it is the caller itself: EINVAL). A static VM by a
     * SET_AFFINITY that cannot take: PMU without RT. The hypervisor
     * answers EPERM for a static VM before any lock, and EINVAL for a
     * post-launched one in every lifecycle state (not CREATED, or PMU
     * without RT); a refusal changes neither the TEE client nor the
     * launch configuration, and the HSM passes the call through. So the
     * probe has no side effect -- anything but those two answers is an
     * error of its own.
     * ponytail: needs hypervisor ABI 1.12 (the PMU flag), which the DM
     * cannot see -- the HSM reports at most its own minor, 1.10. An older
     * hypervisor refuses the unknown flag first, EINVAL for a static VM
     * too; give the query a static bit if the DM ever meets one.
     */
    rc = (s & QUERY_SERVICE) != 0ULL ? -EPERM : vm_set_affinity(ctx, "0", HV_HSM_AFFINITY_PMU);
    if (rc == -EPERM) {
        printf("dm: vm%u reclaim: not a post-launched VM\n", id);
        return rc;
    }
    if (rc != -EINVAL) {
        rc = rc != 0 ? rc : -EPROTO;    /* taken: this hypervisor is not the one read above */
        printf("dm: vm%u reclaim: %s\n", id, strerror(-rc));
        return rc;
    }
    if (HV_HSM_VM_QUERY_LC(s) == 0ULL) {
        printf("dm: vm%u reclaim: empty, nothing to reclaim\n", id);
        return -ENOENT;
    }
    /*
     * A live device model holds the VM's lifeline registration (launch_boot)
     * until it ends -- its HSM fd's close drops it, on a kill too. The
     * attach cannot tell: EBUSY only while a consumer runs, and a real-time
     * VM's model never starts one. So the registration tells: EBUSY, a
     * model lives. ENODEV, no upcall line, is no telling -- refused like
     * any other error (the attach would fail the same way). Held while we
     * work, so a second --reclaim is refused too.
     */
    if ((rc = lifeline_open(ctx)) != 0) {
        printf("dm: vm%u reclaim: %s\n", id,
               rc == -EBUSY ? "its device model is still running" : strerror(-rc));
        return rc;
    }
    if ((rc = reclaim_quiesce(ctx, ver)) != 0) {
        (void)lifeline_drop(ctx);
        return rc;
    }
    /* ponytail: the HSM unpins the dead model's RAM unzeroed (ADR-0038
     * zeroes through the model's own mapping, gone with it); Linux zeroes
     * a hugepage when it is next faulted in. Zero it here through the HSM's
     * mmap if the RAM is ever handed out other than by faulting. */
    return launch_stop(ctx, 0);
}

/* Stop serving; the HSM's count for this attach adds up (ADR-0040). */
static void detach(struct vmctx *ctx, struct dm_stats *st)
{
    unsigned long long h = 0;

    if (vm_destroy_ioreq_client(ctx, &h) == 0)
        st->hsm_handled += h;
}

static int lifeline(struct vmctx *ctx, unsigned *event, unsigned *seq)
{
    unsigned long long s = 0;
    int rc = vm_query(ctx, &s);

    *event = (unsigned)HV_HSM_VM_QUERY_EVENT(s);
    *seq = (unsigned)HV_HSM_VM_QUERY_EVENT_SEQ(s);
    return rc;
}

int launch_boot(struct vmctx *ctx, const char *kernel, const char *ramdisk,
                const char *bootargs, struct dm_stats *st, volatile sig_atomic_t *stop)
{
    unsigned id = ctx->vmid;
    size_t klen, rlen;
    uint64_t span = 0;
    int left = 0, rc, evfd;

    if ((rc = guest_check(ctx, st != NULL)) != 0)
        return rc;
    if ((rc = launch_create(ctx)) != 0)
        return rc;
    evfd = ctx->evfd;
    for (;;) {
        unsigned ev = 0, seq0 = 0, seq = 0;

        if ((rc = guest_load(ctx, kernel, ramdisk, bootargs, &klen, &rlen, &span)) != 0)
            break;
        if (*stop) {
            rc = -EINTR;        /* stopped while loading: do not start it */
            break;
        }
        dm_drain_event(evfd);   /* only events of this boot count */
        if ((rc = launch_lost(ctx)) != 0)
            break;              /* the drain took a DESTROY's signal too */
        if ((rc = lifeline(ctx, &ev, &seq0)) != 0) {
            printf("dm: vm%u query: %s\n", id, strerror(-rc));
            break;
        }
        if (st != NULL && (rc = vm_attach_ioreq_client(ctx)) != 0) {
            printf("dm: vm%u attach: %s\n", id, strerror(-rc));
            break;
        }
        dm_log_wait(DM_LOG_END_MS);
        if ((rc = vm_run(ctx)) != 0) {
            printf("dm: vm%u start: %s\n", id, strerror(-rc));
            if (st != NULL) {
                /* DESTROY needs our consumer gone, STOP nothing owed: started
                 * by another process, the VM may have asked already. */
                volatile sig_atomic_t now = 1;

                if (launch_lost(ctx) != 1)
                    (void)pause_started(ctx);
                (void)dm_run(ctx, st, &now, -1);
            }
            break;
        }
        printf("dm: vm%u started, kernel %zu bytes (%llu in memory), ramdisk %zu bytes\n",
               id, klen, (unsigned long long)span, rlen);
        dm_log_wait(0);
        rc = st != NULL ? dm_run(ctx, st, stop, evfd) : dm_wait_event(stop, evfd);
        dm_log_wait(DM_LOG_END_MS);
        if (rc == DM_STOPPED_ELSEWHERE) {
            printf("dm: vm%u consumer stopped elsewhere\n", id);
            rc = 0;
            break;
        }
        if (rc != DM_VM_EVENT) {
            if (rc != 0) {
                printf("dm: vm%u io_req loop: %s\n", id, strerror(-rc));
                if (st != NULL)
                    detach(ctx, st);    /* once more */
            }
            /* a signal, the guest still running. Whose it is first: the
             * state of another's VM says nothing of ours. */
            if (rc == 0 && ctx->rtvm && launch_lost(ctx) != 1) {
                unsigned long long s = 0;

                left = vm_query(ctx, &s) == 0 && HV_HSM_VM_QUERY_LC(s) == 2ULL;
            }
            break;
        }
        if ((rc = launch_lost(ctx)) != 0)
            break;              /* not ours: launch_stop says so */
        if (*stop)
            break;              /* a signal wins over the guest's event */
        if ((rc = lifeline(ctx, &ev, &seq)) != 0 || seq == seq0) {
            printf("dm: vm%u event without a lifeline change\n", id);
            rc = rc != 0 ? rc : -EPROTO;
            break;
        }
        if (ev == HV_HSM_LIFELINE_GUEST_OFF) {
            printf("dm: vm%u powered off\n", id);
            break;              /* all vCPUs are off: pause, destroy */
        }
        if (ev != HV_HSM_LIFELINE_GUEST_RESET) {
            printf("dm: vm%u unknown lifeline event %u\n", id, ev);
            rc = -EPROTO;
            break;
        }
        /* ACRN vm_system_reset: back to CREATED with memory and Stage-2
         * kept (no create, no SET_MEMSEG), our devices reset, reload. */
        printf("dm: vm%u reset by the guest\n", id);
        if ((rc = quiesce(ctx)) != 0 || (rc = vm_reset(ctx)) != 0) {
            printf("dm: vm%u reset: %s\n", id, strerror(-rc));
            break;
        }
        virtio_reset_all();
        pci_reset_all();        /* the bus as the firmware left it; the xHCI halted */
    }
    if (left) {
        /* As in ACRN, a DM does not destroy a running RTVM: the VM needs
         * nothing of ours, so it outlives us. Its RAM stays pinned by the
         * HSM, unzeroed -- it runs on it -- until its own power-off and a
         * Service VM's pause and destroy. */
        if (ctx->evfd != 0)
            (void)lifeline_drop(ctx);
        vm_unsetup_memory(ctx);
        printf("dm: vm%u real-time, left running\n", id);
        return 0;
    }
    return launch_stop(ctx, rc);
}
