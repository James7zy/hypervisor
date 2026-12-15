/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0038: the DM launches a VM on RAM it supplies and runs it until it
 * powers off or we are stopped. What goes into that RAM is the arch's
 * (arch/<arch>/launch.c: guest_check, guest_load). */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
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

/* Create the VM and give it ctx->ram_size bytes at ctx->ram_gpa. */
int launch_create(struct vmctx *ctx)
{
    unsigned id = ctx->vmid;
    unsigned long long s = 0;
    uint32_t host = 0, virq = 0;
    int rc;

    if ((rc = vm_create(ctx)) != 0) {
        printf("dm: vm%u create: %s\n", id, strerror(-rc));
        return rc;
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
        (void)vm_destroy(ctx);
        return rc;
    }
    if ((rc = vm_setup_memory(ctx)) != 0) {
        printf("dm: vm%u memory: %s\n", id, strerror(-rc));
        (void)vm_destroy(ctx);
        return rc;
    }
    pci_vm_created(ctx);    /* the PCI window, the BARs it maps */
    printf("dm: vm%u created, %zu MB at 0x%llx\n", id, ctx->ram_size >> 20,
           (unsigned long long)ctx->ram_gpa);
    if (ctx->cpu_affinity != NULL)
        printf("dm: vm%u affinity %s%s\n", id, ctx->cpu_affinity,
               HV_HSM_VM_QUERY_RT(s) ? ", real-time" : "");
    /* before START; destroy hands it back. */
    if (ctx->pt_dev != 0 && (rc = vm_assign_device(ctx, ctx->pt_dev)) != 0) {
        printf("dm: vm%u device 0x%llx: %s\n", id, (unsigned long long)ctx->pt_dev,
               strerror(-rc));
        return launch_stop(ctx, 0, rc);
    }
    if (ctx->pt_dev != 0)
        printf("dm: vm%u device 0x%llx assigned\n", id, (unsigned long long)ctx->pt_dev);
    /* A PCI function's INTx (an arm64 platform device's lines are the
     * caller's), bound before START; destroy unbinds it. */
    if (ctx->pt_dev != 0 && ctx->pt_dev <= 0xFFFFU) {
        rc = guest_pt_intx(ctx->pt_dev, &host, &virq);
        if (rc == -ENOENT) {    /* behind a root port: the hypervisor knows its line */
            rc = vm_set_ptdev_intr(ctx, (uint32_t)ctx->pt_dev, 0,
                                   HV_HSM_PTDEV_LEVEL | HV_HSM_PTDEV_PCI);
            /* refused (an older hypervisor, the line another's): INTx
             * stays off in the device, MSI works as before */
            if (rc == 0)
                printf("dm: vm%u device 0x%llx INTx: the hypervisor's line, bound\n", id,
                       (unsigned long long)ctx->pt_dev);
            else if (rc == -ENODEV)
                printf("dm: vm%u device 0x%llx INTx: none, MSI only\n", id, (unsigned long long)ctx->pt_dev);
            else
                printf("dm: vm%u device 0x%llx INTx: refused (%s), MSI only\n", id,
                       (unsigned long long)ctx->pt_dev, strerror(-rc));
            return 0;
        }
        if (rc == 0)
            rc = vm_set_ptdev_intr(ctx, host, virq, HV_HSM_PTDEV_LEVEL);
        printf("dm: vm%u device 0x%llx INTx %u -> line %u: %s\n", id,
               (unsigned long long)ctx->pt_dev, host, virq, rc == 0 ? "bound" : strerror(-rc));
        if (rc != 0)
            return launch_stop(ctx, 0, rc);
    }
    return 0;
}

/* Pause to quiescence if it ran, destroy, zero and hand the RAM back; rc
 * is the caller's result so far, kept unless it was 0. */
int launch_stop(struct vmctx *ctx, int ran, int rc)
{
    unsigned id = ctx->vmid;

    if (ran) {
        int prc = vm_pause_quiesced(ctx);
        if (prc != 0) {
            printf("dm: vm%u pause: %s\n", id, strerror(-prc));
            if (rc == 0)
                rc = prc;
        }
    }
    /* devices let go of the RAM first: vhost-net may still write into
     * it from the tap until its rings are taken back */
    virtio_reset_all();
    int drc = vm_destroy(ctx);
    /* As ACRN's vm_unsetup_memory: the guest's data must not outlive
     * it. Only after a destroy: until then the VM may still run on it. */
    if (drc == 0 && ctx->launched && ctx->ram != NULL)
        memset(ctx->ram, 0, ctx->ram_size);
    vm_unsetup_memory(ctx);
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
    int ran = 0, left = 0, rc, evfd;

    if ((rc = guest_check(ctx, st != NULL)) != 0)
        return rc;
    if ((rc = launch_create(ctx)) != 0)
        return rc;
    /* ADR-0040: the guest's power-off and reset reach us here;
     * registered before the first start, so no event predates it. */
    evfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (evfd < 0 || (rc = vm_setup_event_fd(ctx, evfd)) != 0) {
        printf("dm: vm%u no guest power events: %s\n", id,
               strerror(evfd < 0 ? errno : -rc));
        if (evfd >= 0)
            close(evfd);
        evfd = -1;
    }
    for (;;) {
        unsigned ev = 0, seq0 = 0, seq = 0;

        if ((rc = guest_load(ctx, kernel, ramdisk, bootargs, &klen, &rlen, &span)) != 0)
            break;
        if (*stop) {
            rc = -EINTR;        /* stopped while loading: do not start it */
            break;
        }
        if (evfd >= 0)
            dm_drain_event(evfd);   /* only events of this boot count */
        if ((rc = lifeline(ctx, &ev, &seq0)) != 0) {
            printf("dm: vm%u query: %s\n", id, strerror(-rc));
            break;
        }
        if (st != NULL && (rc = vm_attach_ioreq_client(ctx)) != 0) {
            printf("dm: vm%u attach: %s\n", id, strerror(-rc));
            break;
        }
        if ((rc = vm_run(ctx)) != 0) {
            printf("dm: vm%u start: %s\n", id, strerror(-rc));
            if (st != NULL)
                detach(ctx, st);    /* nothing owed yet; DESTROY needs it gone */
            break;
        }
        ran = 1;
        printf("dm: vm%u started, kernel %zu bytes (%llu in memory), ramdisk %zu bytes\n",
               id, klen, (unsigned long long)span, rlen);
        rc = st != NULL ? dm_run(ctx, st, stop, evfd) : dm_wait_event(stop, evfd);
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
            left = rc == 0 && ctx->rtvm;    /* a signal, the guest still running */
            break;
        }
        rc = 0;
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
        if ((rc = vm_pause_quiesced(ctx)) != 0 || (rc = vm_reset(ctx)) != 0) {
            printf("dm: vm%u reset: %s\n", id, strerror(-rc));
            break;
        }
        ran = 0;
        virtio_reset_all();
    }
    if (evfd >= 0) {
        (void)vm_setup_event_fd(ctx, -1);
        close(evfd);
    }
    if (left) {
        /* As in ACRN, a DM does not destroy a running RTVM: the VM needs
         * nothing of ours, so it outlives us. Its RAM stays pinned by the
         * HSM, unzeroed -- it runs on it -- until its own power-off and a
         * Service VM's pause and destroy. */
        vm_unsetup_memory(ctx);
        printf("dm: vm%u real-time, left running\n", id);
        return 0;
    }
    return launch_stop(ctx, ran, rc);
}
