/* SPDX-License-Identifier: BSD-3-Clause */
/* ADR-0038: the DM launches a VM on RAM it supplies -- the minimal guest
 * of DM-004/common's acceptance. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "launch.h"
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

    /* Two 64-bit loads (4 words each at most) and six fixed words fit
     * the 14-word buffer. */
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

int launch_test(struct vmctx *ctx)
{
    uint32_t code[LAUNCH_STUB_WORDS];
    uint64_t entry = GUEST_KERNEL_IPA;
    uint64_t report = ctx->ram_gpa + ctx->ram_size - 16;   /* FDT word, then magic */
    size_t n = launch_stub(code, report, MAGIC);
    struct guest_dt dt = { .ram_size = ctx->ram_size, .nr_vcpus = GUEST_NR_VCPUS };
    unsigned id = ctx->vmid;
    size_t dtb_len;
    int rc;

    /* The device tree describes RAM at GUEST_RAM_BASE: it must be there. */
    if (ctx->ram_gpa != GUEST_RAM_BASE || addr_ok(ctx, entry, sizeof(code)) == 0 ||
        addr_ok(ctx, GUEST_DTB_IPA, GUEST_DTB_MAX) == 0 || (report & 7U) != 0)
        return -EINVAL;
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
        int prc = pause_quiesced(ctx);
        if (prc != 0 && rc == 0)
            rc = prc;
    }
    int drc = vm_destroy(ctx);
    vm_unsetup_memory(ctx);
    if (drc != 0) {
        printf("dm: vm%u destroy: %s\n", id, strerror(-drc));
        return rc != 0 ? rc : drc;
    }
    printf("dm: vm%u destroyed\n", id);
    return rc;
}
