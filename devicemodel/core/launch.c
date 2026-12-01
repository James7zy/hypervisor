/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0038: the DM launches a VM on RAM it supplies -- the minimal guest
 * of DM-004/common's acceptance, and (DM-002/ARM) an ARM64 Linux Image
 * booted per Documentation/arm64/booting.rst. */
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
#include "virtio_mmio.h"
#include "guest_layout.h"

#define MAGIC 0x4B4F4D454D2D4D44ULL         /* "DM-MEMOK", little-endian */

/* movz / movk Xd, #imm16, lsl #(hw * 16) */
static uint32_t movz(unsigned rd, unsigned hw, uint16_t imm)
{
    return 0xD2800000U | (hw << 21) | ((uint32_t)imm << 5) | rd;
}

static uint32_t movk(unsigned rd, unsigned hw, uint16_t imm)
{
    return 0xF2800000U | (hw << 21) | ((uint32_t)imm << 5) | rd;
}

/* x reg <- a 64-bit constant, low half first (movz) then movk. */
static size_t load64(uint32_t *out, unsigned rd, uint64_t v)
{
    size_t n = 0;

    out[n++] = movz(rd, 0, (uint16_t)v);
    for (unsigned hw = 1; hw < 4; hw++)
        if ((uint16_t)(v >> (16 * hw)) != 0)
            out[n++] = movk(rd, hw, (uint16_t)(v >> (16 * hw)));
    return n;
}

size_t launch_stub(uint32_t out[LAUNCH_STUB_WORDS], uint64_t addr, uint64_t magic)
{
    size_t n = 0;

    /* Three fixed loads, two 64-bit loads (4 words each at most) and six
     * fixed words fit the 17-word buffer. */
    out[n++] = 0xD2800684U;        /* movz x4, #0x34 */
    out[n++] = 0xF2A12004U;        /* movk x4, #0x900, lsl #16   PL011 UARTIFLS */
    out[n++] = 0xB8404483U;        /* ldr  w3, [x4], #4   ISV=0: the hypervisor
                                    * fetches this from DM-supplied RAM */
    out[n++] = 0xB9400002U;        /* ldr  w2, [x0]   x0: the DTB address */
    n += load64(out + n, 1, addr);
    n += load64(out + n, 0, magic);
    out[n++] = 0xB9000022U;        /* str  w2, [x1] */
    out[n++] = 0xD5033F9FU;        /* dsb  sy         the word before the magic */
    out[n++] = 0xF9000420U;        /* str  x0, [x1, #8] */
    out[n++] = 0xD5033F9FU;        /* dsb  sy */
    out[n++] = 0x14000000U;        /* b    . */
    return n;
}

/* [gpa, gpa + len) inside the VM's RAM, without wrapping. */
static int addr_ok(const struct vmctx *ctx, uint64_t gpa, size_t len)
{
    return gpa >= ctx->ram_gpa && len <= ctx->ram_size &&
           gpa - ctx->ram_gpa <= ctx->ram_size - len;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* Pause and wait (2 s at most) for the quiesce confirmation. */
static int pause_quiesced(struct vmctx *ctx)
{
    unsigned long long s = 0;
    int rc = vm_pause(ctx);
    double end = now() + 2.0;

    if (rc != 0)
        return rc;
    while (now() < end) {
        if (vm_query(ctx, &s) == 0 && (s & HV_HSM_VM_QUERY_QUIESCED))
            return 0;
        struct timespec ms = { 0, 1000000 };
        nanosleep(&ms, NULL);
    }
    return -ETIMEDOUT;
}

/* Create the VM and give it ctx->ram_size bytes at ctx->ram_gpa. */
static int launch_create(struct vmctx *ctx)
{
    unsigned id = ctx->vmid;
    int rc;

    if ((rc = vm_create(ctx)) != 0) {
        printf("dm: vm%u create: %s\n", id, strerror(-rc));
        return rc;
    }
    if ((rc = vm_setup_memory(ctx)) != 0) {
        printf("dm: vm%u memory: %s\n", id, strerror(-rc));
        (void)vm_destroy(ctx);
        return rc;
    }
    printf("dm: vm%u created, %zu MB at 0x%llx\n", id, ctx->ram_size >> 20,
           (unsigned long long)ctx->ram_gpa);
    return 0;
}

/* Pause to quiescence if it ran, destroy, hand the RAM back; rc is the
 * caller's result so far, kept unless it was 0. */
static int launch_stop(struct vmctx *ctx, int ran, int rc)
{
    unsigned id = ctx->vmid;

    if (ran) {
        int prc = pause_quiesced(ctx);
        if (prc != 0) {
            printf("dm: vm%u pause: %s\n", id, strerror(-prc));
            if (rc == 0)
                rc = prc;
        }
    }
    int drc = vm_destroy(ctx);
    vm_unsetup_memory(ctx);
    if (drc != 0) {
        printf("dm: vm%u destroy: %s (left in place)\n", id, strerror(-drc));
        return rc != 0 ? rc : drc;
    }
    printf("dm: vm%u destroyed\n", id);
    return rc;
}

int launch_test(struct vmctx *ctx)
{
    uint32_t code[LAUNCH_STUB_WORDS];
    uint64_t entry = GUEST_KERNEL_IPA;
    uint64_t report = ctx->ram_gpa + ctx->ram_size - 16;   /* FDT word, then magic */
    size_t n = launch_stub(code, report, MAGIC);
    struct guest_dt dt = { .ram_size = ctx->ram_size, .nr_vcpus = GUEST_NR_VCPUS };
    unsigned id = ctx->vmid;
    size_t dtb_len;
    int ran = 0, rc;

    /* The device tree describes RAM at GUEST_RAM_BASE: it must be there. */
    if (ctx->ram_gpa != GUEST_RAM_BASE || addr_ok(ctx, entry, sizeof(code)) == 0 ||
        addr_ok(ctx, GUEST_DTB_IPA, GUEST_DTB_MAX) == 0 || (report & 7U) != 0)
        return -EINVAL;
    if ((rc = launch_create(ctx)) != 0)
        return rc;
    /* ponytail: QEMU does not model caches; on real hardware clean the
     * D-cache to PoC for the code and the DTB and invalidate the I-cache
     * here, and invalidate the report line before polling it: the guest
     * writes it with its MMU off (DM-002/ARM). */
    memcpy((uint8_t *)ctx->ram + (entry - ctx->ram_gpa), code, n * sizeof(code[0]));
    uint8_t *dtb = (uint8_t *)ctx->ram + (GUEST_DTB_IPA - ctx->ram_gpa);
    dtb_len = guest_fdt_build(dtb, GUEST_DTB_MAX, &dt);

    uint64_t *seen = (uint64_t *)((uint8_t *)ctx->ram + ctx->ram_size - 8);
    const uint8_t *word = (const uint8_t *)seen - 8;
    if (dtb_len == 0) {
        printf("dm: vm%u device tree does not fit\n", id);
        rc = -ENOSPC;
    } else if ((rc = vm_run(ctx)) != 0) {
        printf("dm: vm%u start: %s\n", id, strerror(-rc));
    } else {
        double end = now() + 5.0;

        ran = 1;
        /* Acquire pairs with the guest's dsb: its word is older. */
        while (__atomic_load_n(seen, __ATOMIC_ACQUIRE) != MAGIC && now() < end)
            ;
        if (__atomic_load_n(seen, __ATOMIC_ACQUIRE) == MAGIC) {
            printf("dm: vm%u wrote its last 8 bytes into our memory\n", id);
            if (memcmp(word, dtb, 4) == 0) {
                printf("dm: vm%u found our %zu-byte device tree at x0 = 0x%llx\n", id,
                       dtb_len, (unsigned long long)GUEST_DTB_IPA);
            } else {
                printf("dm: vm%u x0 does not point at our device tree\n", id);
                rc = -EINVAL;
            }
        } else {
            printf("dm: vm%u magic not seen\n", id);
            rc = -ETIMEDOUT;
        }
    }
    return launch_stop(ctx, ran, rc);
}

int image_check(const uint8_t *hdr, size_t file_len, uint64_t *span)
{
    uint64_t text_offset, image_size, flags;

    if (file_len < IMAGE_HDR_SIZE)
        return -EINVAL;
    memcpy(&text_offset, hdr + 8, 8);   /* the header is little-endian, so are we */
    memcpy(&image_size, hdr + 16, 8);
    memcpy(&flags, hdr + 24, 8);
    if (memcmp(hdr + 56, "ARM\x64", 4) != 0 || (flags & 1U) != 0 || image_size == 0)
        return -EINVAL;     /* not an arm64 Image, big-endian, or pre-3.17 */
    /* The entry is the slot's, so the Image must want exactly it:
     * a 2 MB-aligned base (the RAM start) plus text_offset. */
    if (text_offset != GUEST_KERNEL_IPA - GUEST_RAM_BASE)
        return -EINVAL;
    *span = image_size > file_len ? image_size : file_len;
    if (*span > GUEST_DTB_IPA - GUEST_KERNEL_IPA)
        return -EFBIG;      /* would run into the device tree */
    return 0;
}

/* Read the file at path into guest RAM at gpa, at most max bytes. */
static int load_file(struct vmctx *ctx, const char *path, uint64_t gpa, uint64_t max,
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
               !addr_ok(ctx, gpa, (size_t)st.st_size)) {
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

/* Load the Image and the ramdisk at the layout's addresses and build the
 * device tree after them; one line per failure. */
static int load_guest(struct vmctx *ctx, const char *kernel, const char *ramdisk,
                      const char *bootargs, size_t *klen, size_t *rlen, uint64_t *span)
{
    struct guest_dt dt = { .ram_size = ctx->ram_size, .nr_vcpus = GUEST_NR_VCPUS,
                           .bootargs = bootargs, .virtio_slots = ctx->irqs.used };
    unsigned id = ctx->vmid;
    int rc;

    *klen = *rlen = 0;
    /* ponytail: QEMU does not model caches; on real hardware clean the
     * D-cache to PoC over the Image, initrd and DTB before starting. */
    rc = load_file(ctx, kernel, GUEST_KERNEL_IPA, GUEST_DTB_IPA - GUEST_KERNEL_IPA, klen);
    if (rc == 0)
        rc = image_check((const uint8_t *)ctx->ram + (GUEST_KERNEL_IPA - ctx->ram_gpa),
                         *klen, span);
    if (rc != 0) {
        printf("dm: vm%u kernel %s: %s\n", id, kernel, strerror(-rc));
        return rc;
    }
    if (ramdisk != NULL &&
        (rc = load_file(ctx, ramdisk, GUEST_INITRD_IPA,
                        ctx->ram_gpa + ctx->ram_size - GUEST_INITRD_IPA, rlen)) != 0) {
        printf("dm: vm%u ramdisk %s: %s\n", id, ramdisk, strerror(-rc));
        return rc;
    }
    if (ramdisk != NULL) {
        dt.initrd_start = GUEST_INITRD_IPA;
        dt.initrd_end = GUEST_INITRD_IPA + *rlen;
    }
    if (guest_fdt_build((uint8_t *)ctx->ram + (GUEST_DTB_IPA - ctx->ram_gpa),
                        GUEST_DTB_MAX, &dt) == 0) {
        printf("dm: vm%u device tree does not fit\n", id);
        return -ENOSPC;
    }
    return 0;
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
    int ran = 0, rc, evfd;

    /* The line table's bits are the device tree's slots only from this
     * base (DM-005/ARM); devices need someone to serve them (st). */
    if (ctx->ram_gpa != GUEST_RAM_BASE || ctx->ram_size <= GUEST_INITRD_IPA - GUEST_RAM_BASE ||
        (ctx->irqs.used != 0 && (ctx->irqs.base != GUEST_VIRTIO_GSI || st == NULL)))
        return -EINVAL;
    if ((rc = launch_create(ctx)) != 0)
        return rc;
    /* DM-003 (ADR-0040): the guest's power-off and reset reach us here;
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

        if ((rc = load_guest(ctx, kernel, ramdisk, bootargs, &klen, &rlen, &span)) != 0)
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
        if ((rc = pause_quiesced(ctx)) != 0 || (rc = vm_reset(ctx)) != 0) {
            printf("dm: vm%u reset: %s\n", id, strerror(-rc));
            break;
        }
        ran = 0;
        virtio_mmio_reset_all();
    }
    if (evfd >= 0) {
        (void)vm_setup_event_fd(ctx, -1);
        close(evfd);
    }
    return launch_stop(ctx, ran, rc);
}
