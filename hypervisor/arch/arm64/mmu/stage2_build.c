/* SPDX-License-Identifier: BSD-3-Clause */
#include <board.h>
#include <io_req.h>
#include <printk.h>
#include <vm_config.h>
#include <percpu.h>
#include "stage2_build.h"
#include "fw_carveout.h"

/* The GIC trap window is one 2 MB block: every vCPU's GICR frame (128 KB
 * each) must sit in it, or a device window could reach a real one. */
_Static_assert(((BOARD_GIC_RDIST_BASE + NR_CPUS * 0x20000UL - 1UL) &
                ~(S2_L2_BLOCK - 1UL)) ==
               (BOARD_GIC_DIST_BASE & ~(S2_L2_BLOCK - 1UL)),
               "GICR frames spill out of the GIC 2 MB trap window");

/* Identity Device-nGnRE, RW, XN leaf (authorized windows only). */
#define REF_DEV_LEAF(pa) ((pa) | 0x1ULL | (0x1ULL << 2) | (0x3ULL << 6) | \
                          (0x2ULL << 8) | (1ULL << 10) | (1ULL << 54))
#define REF_RAM_BLOCK(pa) ((pa) | 0x1ULL | \
                           ((stage2_fwb_attr != 0U ? 0x6ULL : 0xFULL) << 2) | (0x3ULL << 6) | \
                           (0x3ULL << 8) | (1ULL << 10))
#define DESC_OA_BITS 0x0000FFFFFFFFF000ULL   /* descriptor bits [47:12] */
#define S2_DESC_XN   (1ULL << 54)

u32 stage2_fwb_attr;

static bool ram_config_valid(const struct vm_config *c);

static bool overlaps(u64 b, u64 n, u64 base, u64 size)
{
    return size != 0 && b < base + size && base < b + n;
}

/* [b, b + n) lies in the board's device region: identity device windows
 * only, never RAM. b below the base wraps the offset past the size. */
static bool in_dev_region(u64 b, u64 n)
{
    u64 off = b - (u64)BOARD_DEV_BASE;

    return off < BOARD_DEV_SIZE && n <= BOARD_DEV_SIZE - off;
}
static bool fw_clear(const struct vm_config *c);

/* ADR-0036: the peer whose RAM a Service VM maps, or NULL when the
 * config asks for none. *ok = 0 when it asks for one that is not valid. */
static const struct vm_config *peer_config(const struct vm_config *c, bool *ok)
{
    const u64 ipa_limit = 1ULL << 39;
    const struct vm_config *p;
    u64 ipa = c->peer_ram_ipa;

    *ok = true;
    if (c->peer_ram_vm == 0)
        return NULL;
    *ok = false;
    /* Only the Service VM (vm_configs[0], vm_is_service) may have a window. */
    if (c->peer_ram_vm >= NR_VMS || c->arch.vmid != vm_configs[0].arch.vmid)
        return NULL;
    p = &vm_configs[c->peer_ram_vm];
    /* A post-launched VM has no RAM partition to map (ADR-0038). */
    if (p->arch.vmid == c->arch.vmid || p->load_order != VM_LOAD_STATIC ||
        !ram_config_valid(p) || fw_carveout_hit(p->ram_pa, p->mem_size) ||
        (ipa & (S2_PAGE_SIZE - 1)) != 0 ||
        ipa >= ipa_limit || p->mem_size > ipa_limit - ipa ||
        overlaps(ipa, p->mem_size, BOARD_DEV_BASE, BOARD_DEV_SIZE) ||
        (ipa < c->mem_base + c->mem_size && c->mem_base < ipa + p->mem_size))
        return NULL;
    *ok = true;
    return p;
}

static bool ram_config_valid(const struct vm_config *c)
{
    const u64 ipa_limit = 1ULL << 39, pa_limit = 1ULL << 40;

    /* Subtract before adding: endpoints may equal the VTCR address limits. */
    return c && c->mem_size &&
           !((c->mem_base | c->ram_pa | c->mem_size) & (S2_PAGE_SIZE - 1)) &&
           c->mem_base < ipa_limit && c->mem_size <= ipa_limit - c->mem_base &&
           !overlaps(c->mem_base, c->mem_size, BOARD_DEV_BASE, BOARD_DEV_SIZE) &&
           c->ram_pa < pa_limit && c->mem_size <= pa_limit - c->ram_pa;
}

/* nothing `c` maps statically reaches firmware memory: its RAM (a
 * post-launched VM's comes later, through stage2_region_op) and its device
 * windows (GPA = HPA). Called after ram_config_valid and dev_config_valid,
 * so no range wraps. The peer window, the peer's RAM: peer_config. */
static bool fw_clear(const struct vm_config *c)
{
    for (u32 w = 0; w < VM_MAX_DEV_WIN; w++)
        if (fw_carveout_hit(c->dev_win[w].base, c->dev_win[w].size))
            return false;
    return c->load_order != VM_LOAD_STATIC || !fw_carveout_hit(c->ram_pa, c->mem_size);
}


/* every window is page-aligned, inside the device
 * region and clear of the addresses the hypervisor itself serves there: the
 * GIC 2 MB trap window, this VM's vuart and vwdt pages (their emulation
 * depends on the fault; base 0 = none: release build) and the
 * Service VM's io_req pages (kept out of every VM's windows). A window has one owner:
 * no other VM's window may overlap it. *bytes = their total size. */
static bool dev_config_valid(const struct vm_config *c, u64 *bytes)
{
    const u64 gic = BOARD_GIC_DIST_BASE & ~(S2_L2_BLOCK - 1);

    *bytes = 0;
    for (u32 w = 0; w < VM_MAX_DEV_WIN; w++) {
        u64 b = c->dev_win[w].base, n = c->dev_win[w].size;

        if (n == 0)
            continue;
        if (((b | n) & (S2_PAGE_SIZE - 1)) != 0 || !in_dev_region(b, n) ||
            overlaps(b, n, gic, S2_L2_BLOCK) ||
            (c->vuart_base != 0U &&
             overlaps(b, n, c->vuart_base, S2_PAGE_SIZE)) ||
            (c->vwdt_base != 0U &&
             overlaps(b, n, c->vwdt_base, S2_PAGE_SIZE)) ||
            overlaps(b, n, BOARD_IO_REQ_IPA, NR_VMS * IO_REQ_PAGE_SIZE))
            return false;
        /* Overlapping windows would fail mid-build, after some mapping. */
        for (u32 o = 0; o < w; o++)
            if (overlaps(b, n, c->dev_win[o].base, c->dev_win[o].size))
                return false;
        for (u32 v = 0; v < NR_VMS; v++)
            for (u32 o = 0; o < VM_MAX_DEV_WIN; o++)
                if (vm_configs[v].arch.vmid != c->arch.vmid &&
                    overlaps(b, n, vm_configs[v].dev_win[o].base,
                             vm_configs[v].dev_win[o].size))
                    return false;
        *bytes += n;
    }
    return true;
}

static bool in_dev_window(const struct vm_config *c, u64 ipa, u64 span)
{
    for (u32 w = 0; w < VM_MAX_DEV_WIN; w++)
        if (c->dev_win[w].size != 0 && ipa >= c->dev_win[w].base &&
            ipa + span <= c->dev_win[w].base + c->dev_win[w].size)
            return true;
    return false;
}

/* At most three levels; every leaf must be authorized, regardless of MemAttr. */
static bool check_table(const u64 *table, u32 level, u64 base,
                        const struct vm_config *c, const struct vm_config *peer,
                        u64 *ram_bytes, u64 *dev_bytes, u64 *peer_bytes)
{
    u64 span = 1ULL << (39 - 9 * level);
    for (u32 i = 0; i < 512; i++) {
        u64 d = table[i], ipa = base + i * span;
        if (!d)
            continue;
        if ((d & 3) == 3 && level < 3) {
            if (d != ((d & DESC_OA_BITS) | 3ULL) ||
                !check_table((const u64 *)(uintptr_t)(d & DESC_OA_BITS),
                             level + 1, ipa, c, peer, ram_bytes, dev_bytes,
                             peer_bytes))
                return false;
        } else if (in_dev_region(ipa, span)) {
            if (!in_dev_window(c, ipa, span) ||
                d != (REF_DEV_LEAF(ipa) | (level == 3 ? 2ULL : 0ULL)))
                return false;
            *dev_bytes += span;
        } else if (peer != NULL && ipa >= c->peer_ram_ipa &&
                   ipa + span <= c->peer_ram_ipa + peer->mem_size) {
            if (d != (REF_RAM_BLOCK(peer->ram_pa + ipa - c->peer_ram_ipa) |
                      S2_DESC_XN | (level == 3 ? 2ULL : 0ULL)))
                return false;
            *peer_bytes += span;
        } else {
            if (ipa < c->mem_base || ipa + span > c->mem_base + c->mem_size ||
                d != (REF_RAM_BLOCK(c->ram_pa + ipa - c->mem_base) |
                      (level == 3 ? 2ULL : 0ULL)))
                return false;
            *ram_bytes += span;
        }
    }
    return true;
}

bool stage2_build_check(const u64 *root, const struct vm_config *config)
{
    u64 ram_bytes = 0, dev_bytes = 0, peer_bytes = 0, win_bytes;
    const struct vm_config *peer;
    bool peer_ok;

    if (!root || !ram_config_valid(config) ||
        !dev_config_valid(config, &win_bytes) || !fw_clear(config))
        return false;
    peer = peer_config(config, &peer_ok);
    return peer_ok &&
           check_table(root, 1, 0, config, peer, &ram_bytes, &dev_bytes,
                       &peer_bytes) &&
           ram_bytes == (config->load_order == VM_LOAD_STATIC ? config->mem_size : 0) &&
           dev_bytes == win_bytes &&
           peer_bytes == (peer != NULL ? peer->mem_size : 0);
}

int stage2_build(u64 *root, struct pg_pool *pool, const struct vm_config *config)
{
    u32 dev_attr = S2_ATTR_DEVICE_nGnRE | S2_PROT_RW | S2_XN;
    bool flush = false;
    u64 win_bytes;
    const struct vm_config *peer;
    bool peer_ok;
    int rc = 0;

    if (!ram_config_valid(config) || !dev_config_valid(config, &win_bytes))
        return S2_EINVAL;
    if (!fw_clear(config)) {
        printk("[hv] stage2: VMID %u maps firmware-reserved memory\n",
               (unsigned)config->arch.vmid);
        return S2_EINVAL;
    }
    peer = peer_config(config, &peer_ok);
    if (!peer_ok)
        return S2_EINVAL;

    /*
     * The board's device region (BOARD_DEV_BASE): only this VM's
     * authorized windows, identity mapped. Everything else faults: the GICD/GICR and PL011
     * windows into their emulation (ADR-0012, ADR-0014), any other address
     * into the s2-fault park (Service VM) or the MMIO forward to the Service
     * VM (user VM).
     */
    for (u32 w = 0; w < VM_MAX_DEV_WIN && rc == 0; w++)
        if (config->dev_win[w].size != 0)
            rc = s2_map(root, pool, config->dev_win[w].base,
                        config->dev_win[w].base, config->dev_win[w].size,
                        dev_attr, &flush);

    /* A post-launched VM's RAM arrives later, from the device model
     * (ADR-0038); its window stays unmapped until then. */
    if (rc == 0 && config->load_order == VM_LOAD_STATIC)
        rc = s2_map(root, pool, config->mem_base, config->ram_pa, config->mem_size,
                    S2_ATTR_NORMAL_WB | S2_PROT_RW | stage2_fwb_attr, &flush);

    /* ADR-0036: the peer's RAM, never executable here. */
    if (rc == 0 && peer != NULL)
        rc = s2_map(root, pool, config->peer_ram_ipa, peer->ram_pa,
                    peer->mem_size,
                    S2_ATTR_NORMAL_WB | S2_PROT_RW | S2_XN | stage2_fwb_attr, &flush);

    if (rc == 0 && !stage2_build_check(root, config)) {
        printk("[hv] stage2: RAM bounds check failed\n");
        rc = S2_EINVAL;
    }

    return rc;
}
