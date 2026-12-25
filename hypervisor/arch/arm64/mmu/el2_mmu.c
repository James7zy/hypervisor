/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * EL2 Stage-1 MMU: identity map, MMU + D/I caches on (SCTLR_EL2.M=1,
 * C=1, I=1); W^X and no guest RAM by default
 * (docs/superpowers/specs/2026-12-03-hv038-el2-hardening-design.md). See
 * docs/superpowers/specs/2026-10-22-m11-pre-a-el2-hardening-design.md for
 * the full design and the register values' provenance (cross-checked
 * against bao-hypervisor and xvisor, two independent real-hardware-booting
 * AArch64 EL2 implementations).
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include <vm_config.h>
#include <board.h>
#include "el2_mmu.h"
#include "el2_pt.h"

/*
 * TCR_EL2, non-VHE (HCR_EL2.E2H==0) format. RES1 at bit23 AND bit31 — this
 * is NOT the same RES1 as VTCR_EL2 (stage2.c), which only has bit31. T0SZ=25
 * matches stage2.c's VTCR_T0SZ (39-bit input address, same address-space
 * assumption throughout this codebase). PS=40-bit matches stage2.c's
 * VTCR_PS.
 */
#define TCR_RES1        ((1ULL << 23) | (1ULL << 31))
#define TCR_T0SZ        (25ULL << 0)
#define TCR_IRGN0_WBWA  (1ULL  << 8)
#define TCR_ORGN0_WBWA  (1ULL  << 10)
#define TCR_SH0_ISH     (3ULL  << 12)
#define TCR_TG0_4K      (0ULL  << 14)
#define TCR_PS_40BIT    (2ULL  << 16)
#define TCR_EL2_VALUE \
    (TCR_RES1 | TCR_T0SZ | TCR_IRGN0_WBWA | TCR_ORGN0_WBWA | TCR_SH0_ISH | \
     TCR_TG0_4K | TCR_PS_40BIT)

/* SCTLR_EL2 bits we program: MMU, D-cache (C, bit2), I-cache (I, bit12),
 * and WXN (bit19): a writable page is execute-never whatever its XN says,
 * so a descriptor mistake cannot make data executable. */
#define SCTLR_EL2_M     (1ULL << 0)
#define SCTLR_EL2_C     (1ULL << 2)
#define SCTLR_EL2_I     (1ULL << 12)
#define SCTLR_EL2_WXN   (1ULL << 19)

/* Per-pCPU RAM windows (cpu_arch_map_ram): L1 slot 256 + pCPU, VA 256 GB
 * up -- far above any PA this board's EL2 maps, inside the 39-bit VA. */
#define EL2_WIN_L1      256U
#define EL2_WIN_VA(cpu) ((u64)(EL2_WIN_L1 + (cpu)) << 30)
_Static_assert(EL2_WIN_L1 + NR_CPUS <= 512U, "windows overflow the L1 table");

/* Long-lived RAM slots (cpu_arch_map_ram_slot): the L1 slot after
 * the windows, one L2 table, one L3 table holding every slot's pages. */
#define EL2_SLOT_L1     (EL2_WIN_L1 + NR_CPUS)
#define EL2_SLOT_PAGES  (CPU_RAM_SLOT_SIZE / EL2_PAGE)
#define EL2_SLOT_VA(s)  (((u64)EL2_SLOT_L1 << 30) + (u64)(s) * CPU_RAM_SLOT_SIZE)
_Static_assert(EL2_SLOT_L1 < 512U, "slots overflow the L1 table");
_Static_assert(CPU_RAM_SLOTS * EL2_SLOT_PAGES <= 512U, "slots overflow one L3 table");

/* Linker script: page-aligned section bounds of the image. */
extern char __text_start[], __rodata_start[], __data_start[], __stack_top[], hv_stacks[];

/* One L1 table shared by every pCPU. The image's 2 MB gets 4 KB pages;
 * L2 tables come from a small pool (the image's GB, a boot copy's GB). */
static u64 l1_table[512] __attribute__((aligned(4096)));
#ifdef BOARD_PCIE_DBI
static u64 l2_pool[3][512] __attribute__((aligned(4096)));     /* and the DBI's GB */
#else
static u64 l2_pool[2][512] __attribute__((aligned(4096)));
#endif
static u32 l2_used;
static u64 l3_image[512] __attribute__((aligned(4096)));
static u64 win_l2[NR_CPUS][512] __attribute__((aligned(4096)));
static u64 slot_l2[512] __attribute__((aligned(4096)));
static u64 slot_l3[512] __attribute__((aligned(4096)));

static void el2_mmu_bug(const char *what)
{
    printk("[hv] BUG: EL2 page table: %s\n", what);
    cpu_arch_halt();
}

/* The L2 table under pa's L1 slot, taken from the pool if the slot is
 * empty; NULL if the slot holds a block or the pool is used up. */
static u64 *l2_for(u64 pa)
{
    u64 *e = &l1_table[(pa >> 30) & 511U];

    if (*e == 0U && l2_used < sizeof(l2_pool) / sizeof(l2_pool[0]))
        *e = (u64)(uintptr_t)l2_pool[l2_used++] | S1_TABLE;
    return (*e & 3U) == S1_TABLE ? (u64 *)(uintptr_t)(*e & S1_OA_MASK) : NULL;
}

#define S1_DEVICE (S1_ATTRIDX(0) | S1_AF | S1_SH_OSH | S1_AP_RES1 | S1_XN)

/* Identity, read-write, XN, the 2 MB block at `pa`, which nothing else may
 * hold: the hypervisor's own RAM outside the image (S1_NORMAL) or device
 * registers (S1_DEVICE). */
static void map_block_attr(u64 pa, u64 attr, const char *what)
{
    u64 *l2 = l2_for(pa);
    u32 i = (u32)(pa >> EL2_BLOCK_SHIFT) & 511U;

    if (l2 == NULL || l2[i] != 0U)
        el2_mmu_bug(what);
    l2[i] = pa | S1_BLOCK | attr | S1_XN;
}

static void map_block(u64 pa, const char *what)
{
    map_block_attr(pa, S1_NORMAL, what);
}

static struct el2_image el2_image(void)
{
    return (struct el2_image){
        .text   = (u64)(uintptr_t)__text_start,
        .rodata = (u64)(uintptr_t)__rodata_start,
        .data   = (u64)(uintptr_t)__data_start,
        .stacks = (u64)(uintptr_t)hv_stacks,
        .end    = ((u64)(uintptr_t)__stack_top + EL2_PAGE - 1U) & ~(EL2_PAGE - 1U),
    };
}

#define EC_DABT_CUR 0x25U   /* data abort taken without a change in EL */

/* panic_vector, on this pCPU's stack restarted from its top: EL2's own
 * fault. Never returns (the vector parks the pCPU). */
void el2_panic(u64 esr, u64 elr, u64 far, u64 sp)
{
    const struct el2_image img = el2_image();
    int cpu = el2_pt_stack_guard(&img, far);

    /* FAR is only meaningful for an abort; a data abort is the stack push */
    if (((esr >> 26) & 0x3FU) == EC_DABT_CUR && cpu >= 0)
        printk("[hv] EL2 stack overflow: pCPU%d FAR=0x%lx SP=0x%lx\n", cpu, far, sp);
    printk("!VEC ESR=0x%lx ELR=0x%lx\n", esr, elr);
}

void el2_mmu_init(void)
{
    const struct el2_image img = el2_image();
    u64 base = img.text & ~(EL2_BLOCK - 1U);
    u64 *l2;

    /*
     * The board's device region, Device-nGnRE, non-executable, identity:
     * GICD/GICR, the console UART and any other MMIO page EL2 programs (an
     * SMMU's registers and the PCIe BARs included, EL2_DEV_END). One L1
     * block when it is a whole GB (QEMU virt's first), else 2 MB blocks
     * sharing their GB's L2 table with whatever RAM EL2 maps there.
     */
    _Static_assert(((BOARD_DEV_BASE | BOARD_DEV_SIZE) & (EL2_BLOCK - 1U)) == 0U &&
                   EL2_DEV_END <= ((u64)EL2_WIN_L1 << 30),
                   "the device region is 2 MB blocks of the identity map");
    if ((BOARD_DEV_BASE & ((1ULL << 30) - 1U)) == 0U && BOARD_DEV_SIZE == (1ULL << 30))
        l1_table[BOARD_DEV_BASE >> 30] = BOARD_DEV_BASE | S1_BLOCK | S1_DEVICE;
    else
        for (u64 pa = BOARD_DEV_BASE; pa < EL2_DEV_END; pa += EL2_BLOCK)
            map_block_attr(pa, S1_DEVICE, "device region");

    /*
     * the image, identity, page by page (el2_pt.c: text RX, rodata
     * R, the rest RW, only text executable; the stacks' guard pages
     * unmapped). Nothing else in its GB is mapped but the board's
     * hypervisor-owned blocks below (the Stage-2 pool): not the DTB QEMU
     * put below it, not the guest RAM above it.
     */
    l2 = l2_for(img.text);
    if (l2 == NULL || img.end - base > EL2_BLOCK)
        el2_mmu_bug("image");
    l2[(base >> EL2_BLOCK_SHIFT) & 511U] = (u64)(uintptr_t)l3_image | S1_TABLE;
    for (u32 i = 0; i < 512U; i++)
        l3_image[i] = el2_pt_image_page(base + (u64)i * EL2_PAGE, &img);

    /*
     * The static VMs' boot copies are the hypervisor's own memory, outside every
     * VM's RAM (vm_boot_image_ok): identity, read-write, XN, 2 MB blocks.
     */
    for (u32 v = 0; v < (u32)NR_VMS; v++) {
        const struct vm_config *c = &vm_configs[v];

        if (c->boot_len != 0U &&
            ((c->boot_copy_pa | c->boot_len) & (EL2_BLOCK - 1U)) != 0U)
            el2_mmu_bug("boot copy not 2 MB aligned");
        for (u64 pa = c->boot_copy_pa; pa - c->boot_copy_pa < c->boot_len;
             pa += EL2_BLOCK)
            map_block(pa, "boot copy");
    }
#ifdef CONFIG_ARM_SMMUV3
    /* irq/gic_its.c, iommu/smmuv3.c: RK3588's ITS and SMMU do not snoop */
    map_block_attr(BOARD_GIC_ITS_MEM_PA, S1_NORMAL_NC, "ITS tables");
    map_block_attr(BOARD_SMMU_MEM_PA, S1_NORMAL_NC, "SMMU tables");
#endif
#ifdef BOARD_S2_POOL_PA
    map_block(BOARD_S2_POOL_PA, "Stage-2 pool");    /* mmu/stage2.c */
#endif
#ifdef BOARD_PCIE_DBI
    /* a DesignWare root's DBI (guest/pci_dwc.c): the root port's header,
     * and the iATU at +0x300000. Mapping it reads nothing. */
    _Static_assert((BOARD_PCIE_DBI & (EL2_BLOCK - 1U)) == 0U &&
                   BOARD_PCIE_DBI + 2U * EL2_BLOCK <= ((u64)EL2_WIN_L1 << 30),
                   "the DBI is two 2 MB blocks of the identity map");
    map_block_attr(BOARD_PCIE_DBI, S1_DEVICE, "PCIe DBI");
    map_block_attr(BOARD_PCIE_DBI + EL2_BLOCK, S1_DEVICE, "PCIe iATU");
#endif

    /*
     * no guest RAM by default. EL2 reaches it only through its own
     * pCPU's window, mapped for one access and unmapped after it.
     */
    for (u32 cpu = 0; cpu < (u32)NR_CPUS; cpu++)
        l1_table[EL2_WIN_L1 + cpu] = (u64)(uintptr_t)win_l2[cpu] | S1_TABLE;
    l1_table[EL2_SLOT_L1] = (u64)(uintptr_t)slot_l2 | S1_TABLE;
    slot_l2[0] = (u64)(uintptr_t)slot_l3 | S1_TABLE;

    /* Every other L1 entry (unused PA space) stays 0: invalid. */
}

/*
 * Map [pa, pa + len) at this pCPU's window, Normal WB, read-write, XN, in
 * 2 MB blocks: the window shows up to 2 MB either side, to this pCPU only.
 * Invalid-to-valid needs no TLB maintenance. One window per pCPU: NULL if
 * it is in use or too small. EL2 does not migrate between map and unmap.
 */
void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    u32 cpu = current_vcpu_id();
    u64 *l2 = win_l2[cpu];
    u64 base = (u64)pa & ~(EL2_BLOCK - 1U);
    u32 n;

    if (el2_pt_span(pa, len, &n) != 0 || l2[0] != 0U)
        return NULL;
    for (u32 i = 0; i < n; i++)
        l2[i] = (base + (u64)i * EL2_BLOCK) | S1_BLOCK | S1_NORMAL | S1_XN;
    __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
    return (void *)(uintptr_t)(EL2_WIN_VA(cpu) + ((u64)pa - base));
}

/* Undo cpu_arch_map_ram: clear the blocks, then drop them from every
 * pCPU's TLB (a walk may have cached them wherever the table is live). */
void cpu_arch_unmap_ram(void *va, size_t len)
{
    u32 cpu = current_vcpu_id();
    u64 *l2 = win_l2[cpu];
    u64 off = (u64)(uintptr_t)va - EL2_WIN_VA(cpu);
    u32 n;

    if (off >= EL2_WIN_SIZE || el2_pt_span(off, len, &n) != 0)
        el2_mmu_bug("unmap outside this pCPU's window");
    for (u32 i = 0; i < n; i++)
        l2[i] = 0;
    __asm__ volatile("dsb ishst" ::: "memory");
    /* no repeated TLBI: no other PE writes through this window */
    for (u32 i = 0; i < n; i++)
        __asm__ volatile("tlbi vae2is, %0" ::
                         "r"((EL2_WIN_VA(cpu) + (u64)i * EL2_BLOCK) >> 12));
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

/*
 * map [pa, pa + len) at slot `slot` of the shared L3 table, Normal
 * WB, read-write, XN, in 4 KB pages: only the buffer, not the 2 MB around
 * it. Every pCPU walks the same tables, so the mapping is theirs too.
 */
void *cpu_arch_map_ram_slot(u32 slot, uintptr_t pa, size_t len)
{
    u64 *pte = &slot_l3[(slot % CPU_RAM_SLOTS) * EL2_SLOT_PAGES];

    if (slot >= CPU_RAM_SLOTS || len == 0U || len > CPU_RAM_SLOT_SIZE ||
        ((u64)pa & (EL2_PAGE - 1U)) != 0U || pte[0] != 0U)
        return NULL;
    for (u64 off = 0; off < len; off += EL2_PAGE)
        pte[off / EL2_PAGE] = ((u64)pa + off) | S1_PAGE | S1_NORMAL | S1_XN;
    __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
    return (void *)(uintptr_t)EL2_SLOT_VA(slot);
}

/* Clear the whole slot and drop it from every pCPU's TLB. */
void cpu_arch_unmap_ram_slot(u32 slot)
{
    u64 *pte = &slot_l3[(slot % CPU_RAM_SLOTS) * EL2_SLOT_PAGES];

    if (slot >= CPU_RAM_SLOTS)
        el2_mmu_bug("unmap of a slot that does not exist");
    for (u32 i = 0; i < EL2_SLOT_PAGES; i++)
        pte[i] = 0;
    __asm__ volatile("dsb ishst" ::: "memory");
    /* no repeated TLBI: the owner writes only under sbuf's busy, held here */
    for (u32 i = 0; i < EL2_SLOT_PAGES; i++)
        __asm__ volatile("tlbi vae2is, %0" ::
                         "r"((EL2_SLOT_VA(slot) + (u64)i * EL2_PAGE) >> 12));
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

/* Invalidate the data cache over [start, end): lines a boot loader left
 * there are stale once C=1, for memory written since with the cache off. */
static void dcache_inval(u64 start, u64 end)
{
    u64 ctr;

    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const u64 line = 4ULL << ((ctr >> 16) & 0xFU);   /* DminLine, in words */
    for (u64 a = start & ~(line - 1U); a < end; a += line)
        __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

/*
 * Boot CPU, from head.S, before any C code takes a lock: exclusives on the
 * Device-nGnRnE memory every access is with the MMU off are IMPLEMENTATION
 * DEFINED (a spinning STXR, no output, on hardware). Build the table, drop
 * stale lines over everything written uncached (data, bss -- the tables
 * included -- the stacks, and the ITS and SMMU blocks), then turn the MMU
 * and caches on.
 */
void el2_mmu_boot(void)
{
    el2_mmu_init();
    dcache_inval((u64)(uintptr_t)__data_start, (u64)(uintptr_t)__stack_top);
#ifdef CONFIG_ARM_SMMUV3
    /* the non-cacheable table blocks: a line the loader left dirty there
     * would, once evicted, overwrite tables written around the cache. */
    dcache_inval(BOARD_GIC_ITS_MEM_PA, BOARD_GIC_ITS_MEM_PA + EL2_BLOCK);
    dcache_inval(BOARD_SMMU_MEM_PA, BOARD_SMMU_MEM_PA + EL2_BLOCK);
#endif
    el2_mmu_enable();
}

void el2_mmu_enable(void)
{
    /*
     * ic iallu: drop any I-cache lines this PE acquired before now, e.g.
     * left from a previous incarnation -- PSCI CPU_ON does not
     * architecturally invalidate them. It completes at the dsb nsh + isb
     * below (ARM ARM: IC requires DSB then ISB), before I=1 below lets
     * fetches use the cache again. Keep every maintenance op ahead of
     * that dsb -- it completes both this and the tlbi.
     */
    __asm__ volatile(
        "ic iallu\n"
        "msr mair_el2, %0\n"
        "msr tcr_el2,  %1\n"
        "msr ttbr0_el2, %2\n"
        "isb\n"
        "tlbi alle2\n"
        "dsb nsh\n"
        "isb\n"
        :
        : "r"((u64)MAIR_EL2_VALUE), "r"((u64)TCR_EL2_VALUE),
          "r"((u64)(uintptr_t)l1_table)
        : "memory"
    );

    u64 sctlr;
    __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
    sctlr |= SCTLR_EL2_M | SCTLR_EL2_C | SCTLR_EL2_I | SCTLR_EL2_WXN;
    /*
     * Identity map: the next instruction (and everything after) sits at the
     * same VA it was already executing at, so enabling M here does not
     * require switching address spaces or branching anywhere — execution
     * just continues translated instead of untranslated.
     */
    __asm__ volatile(
        "msr sctlr_el2, %0\n"
        "isb\n"
        :: "r"(sctlr) : "memory"
    );
}
