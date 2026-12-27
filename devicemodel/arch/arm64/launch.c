/* SPDX-License-Identifier: BSD-3-Clause */
/* The arm64 side of launching (ADR-0038): the minimal guest of
 * the launch acceptance, and an ARM64 Linux Image booted
 * per Documentation/arm64/booting.rst with our device tree at x0. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "launch.h"
#include "guest_layout.h"

#define MAGIC 0x4B4F4D454D2D4D44ULL         /* "DM-MEMOK", little-endian */

/* booting.rst: the loader cleans the image to the point of coherency.
 * The guest starts with its MMU off and reads memory, not the caches (no
 * FEAT_S2FWB on the Cortex-A76), and a dirty line of ours evicted later
 * would land on what it wrote meanwhile: clean and invalidate all of its
 * RAM, then drop stale instructions over the code. EL0 may (Linux sets
 * SCTLR_EL1.UCI and UCT). Off arm64 (the host tests) there is no guest. */
static void guest_ram_to_poc(struct vmctx *ctx, size_t code_off, size_t code_len)
{
#ifdef __aarch64__
    uint64_t ctr;
    uintptr_t a = (uintptr_t)ctx->ram, end = a + ctx->ram_size;
    size_t line;

    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    line = (size_t)4U << ((ctr >> 16) & 0xFU);     /* DminLine, in words */
    for (a &= ~(uintptr_t)(line - 1U); a < end; a += line)
        __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
    __builtin___clear_cache((char *)ctx->ram + code_off, (char *)ctx->ram + code_off + code_len);
#else
    (void)ctx, (void)code_off, (void)code_len;
#endif
}

/* The line at p from memory: the guest writes it with its MMU off. */
static void line_from_poc(const void *p)
{
#ifdef __aarch64__
    __asm__ volatile("dc civac, %0\n\tdsb sy" : : "r"(p) : "memory");
#else
    (void)p;
#endif
}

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

size_t launch_stub(uint32_t out[LAUNCH_STUB_WORDS], uint64_t addr, uint64_t magic, uint64_t dev)
{
    size_t n = 0;

    /* Three fixed loads, two 64-bit loads (4 words each at most) and six
     * fixed words fit 17 words; the device read is 4 + 2 more. */
    out[n++] = 0xD2800684U;        /* movz x4, #0x34 */
    out[n++] = 0xF2A12004U;        /* movk x4, #0x900, lsl #16   PL011 UARTIFLS */
    out[n++] = 0xB8404483U;        /* ldr  w3, [x4], #4   ISV=0: the hypervisor
                                    * fetches this from DM-supplied RAM */
    out[n++] = 0xB9400002U;        /* ldr  w2, [x0]   x0: the DTB address */
    n += load64(out + n, 1, addr);
    n += load64(out + n, 0, magic);
    out[n++] = 0xB9000022U;        /* str  w2, [x1] */
    if (dev != 0) {
        n += load64(out + n, 6, dev + 0xFE0U);
        out[n++] = 0xB94000C5U;    /* ldr  w5, [x6]   the assigned device */
        out[n++] = 0xB9000425U;    /* str  w5, [x1, #4] */
    }
    out[n++] = 0xD5033F9FU;        /* dsb  sy         the words before the magic */
    out[n++] = 0xF9000420U;        /* str  x0, [x1, #8] */
    out[n++] = 0xD5033F9FU;        /* dsb  sy */
    out[n++] = 0x14000000U;        /* b    . */
    return n;
}

/* the Service VM's own tree, which the guest's is derived from. */
static uint8_t host_dtb[GUEST_DTB_MAX];

/* Build the guest's device tree at the DTB address from the Service VM's;
 * its size, or 0 after one line saying why. */
static size_t guest_dtb(struct vmctx *ctx, struct guest_dt *dt)
{
    static const char path[] = "/sys/firmware/fdt";
    int fd = open(path, O_RDONLY), err = 0;
    size_t n = 0, len;
    ssize_t r = 0;

    if (fd < 0) {
        err = errno;
    } else {
        while (n < sizeof(host_dtb) && (r = read(fd, host_dtb + n, sizeof(host_dtb) - n)) > 0)
            n += (size_t)r;
        err = r < 0 ? errno : n == sizeof(host_dtb) ? EFBIG : 0;
        close(fd);
    }
    if (err != 0) {
        printf("dm: vm%u %s: %s\n", ctx->vmid, path, strerror(err));
        return 0;
    }
    dt->host = host_dtb;
    dt->host_len = n;
    len = guest_fdt_build((uint8_t *)ctx->ram + (GUEST_DTB_IPA - ctx->ram_gpa), GUEST_DTB_MAX, dt);
    if (len == 0)
        printf("dm: vm%u no device tree from %s: malformed, unusable or too big\n",
               ctx->vmid, path);
    return len;
}

int launch_test(struct vmctx *ctx)
{
    uint32_t code[LAUNCH_STUB_WORDS];
    uint64_t entry = GUEST_KERNEL_IPA;
    uint64_t report = ctx->ram_gpa + ctx->ram_size - 16;   /* FDT word, then magic */
    size_t n = launch_stub(code, report, MAGIC, ctx->pt_dev[0]);
    struct guest_dt dt = { .ram_size = ctx->ram_size,
                           .nr_vcpus = ctx->nr_vcpus != 0U ? ctx->nr_vcpus : GUEST_NR_VCPUS };
    unsigned id = ctx->vmid;
    size_t dtb_len;
    int ran = 0, rc;

    /* The device tree describes RAM at GUEST_RAM_BASE: it must be there. */
    if (ctx->ram_gpa != GUEST_RAM_BASE || launch_addr_ok(ctx, entry, sizeof(code)) == 0 ||
        launch_addr_ok(ctx, GUEST_DTB_IPA, GUEST_DTB_MAX) == 0 || (report & 7U) != 0)
        return -EINVAL;
    if ((rc = launch_create(ctx)) != 0)
        return rc;
    memcpy((uint8_t *)ctx->ram + (entry - ctx->ram_gpa), code, n * sizeof(code[0]));
    uint8_t *dtb = (uint8_t *)ctx->ram + (GUEST_DTB_IPA - ctx->ram_gpa);
    dtb_len = guest_dtb(ctx, &dt);

    uint64_t *seen = (uint64_t *)((uint8_t *)ctx->ram + ctx->ram_size - 8);
    const uint8_t *word = (const uint8_t *)seen - 8;
    if (dtb_len != 0)
        guest_ram_to_poc(ctx, entry - ctx->ram_gpa, n * sizeof(code[0]));
    if (dtb_len == 0) {
        rc = -EINVAL;
    } else if ((rc = launch_lost(ctx)) != 0) {
        /* not ours to start: launch_stop says so */
    } else if ((rc = vm_run(ctx)) != 0) {
        printf("dm: vm%u start: %s\n", id, strerror(-rc));
    } else {
        double end = launch_now() + 5.0;

        ran = 1;
        /* Acquire pairs with the guest's dsb: its word is older. */
        do
            line_from_poc(seen);
        while (__atomic_load_n(seen, __ATOMIC_ACQUIRE) != MAGIC && launch_now() < end);
        if (__atomic_load_n(seen, __ATOMIC_ACQUIRE) == MAGIC) {
            printf("dm: vm%u wrote its last 8 bytes into our memory\n", id);
            if (memcmp(word, dtb, 4) == 0) {
                printf("dm: vm%u found our %zu-byte device tree at x0 = 0x%llx\n", id,
                       dtb_len, (unsigned long long)GUEST_DTB_IPA);
                if (ctx->pt_dev[0] != 0) {
                    uint32_t id0;

                    memcpy(&id0, word + 4, 4);
                    printf("dm: vm%u read 0x%x from its device at 0x%llx\n", id, id0,
                           (unsigned long long)ctx->pt_dev[0] + 0xFE0U);
                }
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

/* pt INTx: INTA of a bus-0 slot, the same SPI on the host and in the
 * guest's interrupt-map (fdt.c); INTIDs. One behind a root port:
 * -ENOENT, its BDF says nothing of the port's slot (launch.c asks the
 * hypervisor, HV_HSM_PTDEV_PCI). */
int guest_pt_intx(uint64_t bdf, uint32_t *host, uint32_t *virq)
{
    if ((bdf >> 8) != 0U)
        return -ENOENT;
    *host = 32U + GUEST_PCI_SPI + (uint32_t)((bdf >> 3) & 0x1FU) % GUEST_PCI_SPIS;
    *virq = *host;
    return 0;
}

int guest_check(const struct vmctx *ctx, int serving)
{
    /* The line table's bits are the device tree's slots only from this
     * base; devices need someone to serve them. */
    if (ctx->ram_gpa != GUEST_RAM_BASE || ctx->ram_size <= GUEST_INITRD_IPA - GUEST_RAM_BASE ||
        (ctx->irqs.used != 0 && (ctx->irqs.base != GUEST_VIRTIO_GSI || !serving)))
        return -EINVAL;
    return 0;
}

/* Load the Image and the ramdisk at the layout's addresses and build the
 * device tree after them; one line per failure. */
int guest_load(struct vmctx *ctx, const char *kernel, const char *ramdisk,
               const char *bootargs, size_t *klen, size_t *rlen, uint64_t *span)
{
    struct guest_dt dt = { .ram_size = ctx->ram_size,
                           .nr_vcpus = ctx->nr_vcpus != 0U ? ctx->nr_vcpus : GUEST_NR_VCPUS,
                           .bootargs = bootargs, .virtio_slots = ctx->irqs.used,
                           .rtvm = ctx->rtvm, .pmu = ctx->pmu, .tee = ctx->tee,
                           /* up to 0xFFFF a BDF (the hypervisor's rule) */
                           .pt_pci = (ctx->pt_dev[0] != 0 && ctx->pt_dev[0] <= 0xFFFFU) ||
                                     (ctx->pt_dev[1] != 0 && ctx->pt_dev[1] <= 0xFFFFU) };
    unsigned id = ctx->vmid;
    int rc;

    *klen = *rlen = 0;
    rc = launch_load_file(ctx, kernel, GUEST_KERNEL_IPA, GUEST_DTB_IPA - GUEST_KERNEL_IPA, klen);
    if (rc == 0)
        rc = image_check((const uint8_t *)ctx->ram + (GUEST_KERNEL_IPA - ctx->ram_gpa),
                         *klen, span);
    if (rc != 0) {
        printf("dm: vm%u kernel %s: %s\n", id, kernel, strerror(-rc));
        return rc;
    }
    if (ramdisk != NULL &&
        (rc = launch_load_file(ctx, ramdisk, GUEST_INITRD_IPA,
                               ctx->ram_gpa + ctx->ram_size - GUEST_INITRD_IPA, rlen)) != 0) {
        printf("dm: vm%u ramdisk %s: %s\n", id, ramdisk, strerror(-rc));
        return rc;
    }
    if (ramdisk != NULL) {
        dt.initrd_start = GUEST_INITRD_IPA;
        dt.initrd_end = GUEST_INITRD_IPA + *rlen;
    }
    if (guest_dtb(ctx, &dt) == 0)
        return -EINVAL;
    guest_ram_to_poc(ctx, GUEST_KERNEL_IPA - ctx->ram_gpa, *klen);
    return 0;
}
