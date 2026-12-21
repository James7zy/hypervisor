/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * The hypervisor's own page tables
 * (docs/superpowers/specs/2026-12-05-hv038-x86-design.md). head.S boots on
 * a 4 GB identity map that is read-write-executable; x86_mmu_init replaces
 * it before any other pCPU starts: the image W^X in 4 KB pages, the rest of
 * the 4 GB read-write and NX, every static VM's RAM not mapped. The
 * hypervisor reaches guest RAM only through cpu_arch_map_ram's per-pCPU
 * window or a cpu_arch_map_ram_slot mapping, both NX. CR0.WP makes ring 0
 * honour read-only pages; SMEP and SMAP are on where CPUID offers them.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <printk.h>
#include <spinlock.h>
#include <vm_config.h>
#include "x86.h"
#include "x86_pt.h"
#include "mb_mmap.h"

#define MSR_EFER    0xC0000080U
#define CR0_WP      (1ULL << 16)
#define CR4_SMEP    (1ULL << 20)
#define CR4_SMAP    (1ULL << 21)
#define IDMAP_TOP   (4ULL << 30)
#define TABLE       (X86_PTE_P | X86_PTE_RW)    /* non-leaf: the leaf decides */
#define MB_LOADER_MAGIC 0x2BADB002U
#define MB_INFO_MMAP    (1U << 6)               /* flags: mmap_length / mmap_addr valid */
#define MBI_MMAP_LEN    11U                     /* Multiboot info, u32 index: mmap_length */
#define MBI_MMAP_ADDR   12U                     /* ... mmap_addr */

/* Per-pCPU RAM windows (cpu_arch_map_ram): PDPT slot 256 + pCPU, VA 256 GB
 * up, far above the identity map; each a PD of 2 MB pages. */
#define WIN_PDPT    256U
#define WIN_VA(cpu) ((u64)(WIN_PDPT + (cpu)) << 30)
_Static_assert(WIN_PDPT + NR_CPUS <= 512U, "windows overflow the PDPT");

/* Long-lived slots (cpu_arch_map_ram_slot): PML4 slot 1, at 512 GB + pa,
 * 4 KB pages. A VA only ever maps its own pa, so a TLB entry another pCPU
 * still holds after an unmap can never point a later mapping elsewhere:
 * no shootdown needed. Page tables come from a pool and are never freed,
 * for the same reason (a cached PDE stays right). */
#define SLOT_VA(pa) ((1ULL << 39) + (u64)(pa))
#define SLOT_PTS    (2U * CPU_RAM_SLOTS)        /* a slot spans at most two */

extern char __text_start[], __rodata_start[], __data_start[], __bss_end[];
extern const u8 x86_tramp_start[], x86_tramp_end[], x86_tramp_cr3[];
extern u32 x86_mb_magic, x86_mb_info;   /* head.S: EAX and EBX at entry */

static u64 hv_pml4[512] __attribute__((aligned(4096)));
static u64 hv_pdpt[512] __attribute__((aligned(4096)));
static u64 hv_pd[4][512] __attribute__((aligned(4096)));
static u64 low_pt[8][512] __attribute__((aligned(4096)));   /* first 16 MB */
static u64 win_pd[NR_CPUS][512] __attribute__((aligned(4096)));
static u64 slot_pdpt[512] __attribute__((aligned(4096)));
static u64 slot_pd[4][512] __attribute__((aligned(4096)));
static u64 slot_pt[SLOT_PTS][512] __attribute__((aligned(4096)));
static u32 slot_pts_used;
static u64 slot_pa[CPU_RAM_SLOTS], slot_len[CPU_RAM_SLOTS];
static struct spinlock slot_lock;
static u64 cr4_bits;                    /* SMEP / SMAP, as CPUID offers them */

static inline u64 pa_of(const void *p) { return (u64)(uintptr_t)p; }

static inline void invlpg(u64 va)
{
    __asm__ volatile("invlpg (%0)" :: "r"(va) : "memory");
}

static void mmu_bug(const char *what)
{
    printk("[hv] BUG: x86 page table: %s\n", what);
    cpu_arch_halt();
}

/* Unmap every static VM's RAM: 2 MB aligned, below 4 GB, clear of the 4 KB
 * pages at the bottom. A post-launched VM's RAM is the Service VM's. */
static void unmap_vm_ram(u64 low_end)
{
    for (u32 v = 0; v < (u32)NR_VMS; v++) {
        const struct vm_config *c = &vm_configs[v];

        if (c->mem_size == 0U || c->load_order == VM_LOAD_POST_LAUNCHED)
            continue;
        if (((c->ram_pa | c->mem_size) & (X86_BLOCK - 1U)) != 0U ||
            c->ram_pa < low_end || c->ram_pa + c->mem_size > IDMAP_TOP)
            mmu_bug("VM RAM not 2 MB aligned, under the image or above 4 GB");
        for (u64 pa = c->ram_pa; pa < c->ram_pa + c->mem_size; pa += X86_BLOCK)
            hv_pd[pa >> 30][(pa >> X86_BLOCK_SHIFT) & 511U] = 0;
    }
}

static void mmap_range(const u8 *map, u32 map_len, u64 pa, u64 len, u32 *n)
{
    if (!mb_mmap_covers(map, map_len, pa, len)) {
        printk("x86: PA 0x%lx+0x%lx is not RAM in the memory map\n", pa, len);
        cpu_arch_halt();
    }
    (*n)++;
}

/* Every fixed range the hypervisor writes or gives a VM must be RAM in
 * the loader's memory map: the image (every pool and table is in its
 * .bss), the trampoline page, each static VM's RAM (the images staged in
 * it included) and a boot copy. Before the first of those writes, the
 * trampoline's; the info is below 4 GB, in head.S's identity map.
 * A post-launched VM's RAM is the Service VM's, checked with it.
 * shortcut: the layout stays static -- the map is checked, not used to
 * place anything; allocate from it when a board's layout must vary. */
static void mmap_check(void)
{
    const u32 *mbi = (const u32 *)(uintptr_t)x86_mb_info;

    /* Without the loader's magic, EBX is not its info. */
    if (x86_mb_magic != MB_LOADER_MAGIC || (mbi[0] & MB_INFO_MMAP) == 0U) {
        printk("x86: no Multiboot memory map: fixed ranges not checked\n");
    } else {
        const u8 *map = (const u8 *)(uintptr_t)mbi[MBI_MMAP_ADDR];
        u32 map_len = mbi[MBI_MMAP_LEN], n = 0;

        mmap_range(map, map_len, pa_of(__text_start), pa_of(__bss_end) - pa_of(__text_start), &n);
        mmap_range(map, map_len, X86_TRAMP_BASE, (u64)(x86_tramp_end - x86_tramp_start), &n);
        for (u32 v = 0; v < (u32)NR_VMS; v++) {
            const struct vm_config *c = &vm_configs[v];

            if (c->mem_size != 0U && c->load_order != VM_LOAD_POST_LAUNCHED) {
                mmap_range(map, map_len, c->ram_pa, c->mem_size, &n);
                if (c->boot_len != 0U)
                    mmap_range(map, map_len, c->boot_copy_pa, c->boot_len, &n);
            }
        }
        printk("x86: memory map: %u entries, all %u fixed ranges are RAM\n",
               (unsigned)mb_mmap_count(map, map_len), (unsigned)n);
    }
}

void x86_mmu_init(void)
{
    const struct x86_image img = {
        .tramp = X86_TRAMP_BASE, .text = pa_of(__text_start),
        .rodata = pa_of(__rodata_start), .data = pa_of(__data_start),
        .end = (pa_of(__bss_end) + X86_PAGE - 1U) & ~(X86_PAGE - 1U),
    };
    u32 n_low = (u32)((img.end + X86_BLOCK - 1U) >> X86_BLOCK_SHIFT);
    u32 tramp_len = (u32)(x86_tramp_end - x86_tramp_start);
    u32 a, b, c, d;

    mmap_check();
    /* NX is the one bit W^X cannot do without (every x86-64 CPU with SVM
     * or VMX has it): fail closed. SMEP / SMAP guard user pages, which this
     * map has none of yet: on where offered, noted where not. */
    x86_cpuid(0x80000001U, 0, &a, &b, &c, &d);
    if ((d & (1U << 20)) == 0U)
        mmu_bug("CPU has no NX");
    x86_cpuid(0, 0, &a, &b, &c, &d);
    if (a >= 7U) {
        x86_cpuid(7, 0, &a, &b, &c, &d);
        cr4_bits = ((b & (1U << 7)) != 0U ? CR4_SMEP : 0U) |
                   ((b & (1U << 20)) != 0U ? CR4_SMAP : 0U);
    }
    if (n_low > 8U || tramp_len > X86_PAGE)
        mmu_bug("image above 16 MB or trampoline above a page");

    /* The AP trampoline (head.S), once, while low memory is still
     * writable: read-only and executable from here on. */
    for (u32 i = 0; i < tramp_len; i++)
        ((u8 *)X86_TRAMP_BASE)[i] = x86_tramp_start[i];
    *(u32 *)(X86_TRAMP_BASE + (u32)(x86_tramp_cr3 - x86_tramp_start)) = (u32)pa_of(hv_pml4);

    hv_pml4[0] = pa_of(hv_pdpt) | TABLE;
    hv_pml4[1] = pa_of(slot_pdpt) | TABLE;
    for (u32 i = 0; i < 4U; i++) {
        hv_pdpt[i] = pa_of(hv_pd[i]) | TABLE;
        slot_pdpt[i] = pa_of(slot_pd[i]) | TABLE;
    }
    for (u32 cpu = 0; cpu < (u32)NR_CPUS; cpu++)
        hv_pdpt[WIN_PDPT + cpu] = pa_of(win_pd[cpu]) | TABLE;
    for (u64 pa = 0; pa < IDMAP_TOP; pa += X86_BLOCK)
        hv_pd[pa >> 30][(pa >> X86_BLOCK_SHIFT) & 511U] =
            pa | X86_PTE_P | X86_PTE_RW | X86_PTE_PS | X86_PTE_NX;
    for (u32 i = 0; i < n_low; i++) {
        for (u32 j = 0; j < 512U; j++)
            low_pt[i][j] = x86_pt_low_page((u64)i * X86_BLOCK + (u64)j * X86_PAGE, &img);
        hv_pd[0][i] = pa_of(low_pt[i]) | TABLE;
    }
    unmap_vm_ram((u64)n_low * X86_BLOCK);

    /* NXE before the switch: with it off, bit 63 is reserved. */
    x86_wrmsr(MSR_EFER, x86_rdmsr(MSR_EFER) | EFER_NXE);
    __asm__ volatile("mov %0, %%cr3" :: "r"(pa_of(hv_pml4)) : "memory");
    x86_mmu_cpu_init();
    printk("x86: W^X page tables, guest RAM unmapped: NX WP%s%s\n",
           (cr4_bits & CR4_SMEP) != 0U ? " SMEP" : " (no SMEP)",
           (cr4_bits & CR4_SMAP) != 0U ? " SMAP" : " (no SMAP)");
}

/* Every pCPU, the BSP from x86_mmu_init, an AP on entry (its trampoline
 * already set NXE and loaded hv_pml4). */
void x86_mmu_cpu_init(void)
{
    u64 cr;

    x86_wrmsr(MSR_EFER, x86_rdmsr(MSR_EFER) | EFER_NXE);
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr));
    __asm__ volatile("mov %0, %%cr0" :: "r"(cr | CR0_WP) : "memory");
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr));
    __asm__ volatile("mov %0, %%cr4" :: "r"(cr | cr4_bits) : "memory");
}

/*
 * Map [pa, pa + len) at this pCPU's window, read-write, NX, in 2 MB pages:
 * the window shows up to 2 MB either side, to this pCPU only. Not-present
 * entries are never cached, so mapping needs no flush. One window per
 * pCPU: NULL if it is in use or too small.
 */
void *cpu_arch_map_ram(uintptr_t pa, size_t len)
{
    u32 cpu = current_vcpu_id();
    u64 *pd = win_pd[cpu];
    u64 base = (u64)pa & ~(X86_BLOCK - 1U);
    u32 n;

    if (x86_pt_span(pa, len, &n) != 0 || pd[0] != 0U)
        return NULL;
    for (u32 i = 0; i < n; i++)
        pd[i] = (base + (u64)i * X86_BLOCK) | X86_PTE_P | X86_PTE_RW | X86_PTE_PS | X86_PTE_NX;
    return (void *)(uintptr_t)(WIN_VA(cpu) + ((u64)pa - base));
}

/* Undo cpu_arch_map_ram. Only this pCPU ever touches its window, so only
 * its TLB can hold the entries. */
void cpu_arch_unmap_ram(void *va, size_t len)
{
    u32 cpu = current_vcpu_id();
    u64 *pd = win_pd[cpu];
    u64 off = (u64)(uintptr_t)va - WIN_VA(cpu);
    u32 n;

    if (off >= X86_WIN_SIZE || x86_pt_span(off, len, &n) != 0)
        mmu_bug("unmap outside this pCPU's window");
    for (u32 i = 0; i < n; i++) {
        pd[i] = 0;
        invlpg(WIN_VA(cpu) + (u64)i * X86_BLOCK);
    }
}

/* The slot PTE for pa (< 4 GB), its page table taken from the pool if
 * need be; NULL if the pool is used up. Under slot_lock. */
static u64 *slot_pte(u64 pa)
{
    u64 *pde = &slot_pd[pa >> 30][(pa >> X86_BLOCK_SHIFT) & 511U];

    if (*pde == 0U) {
        if (slot_pts_used == SLOT_PTS)
            return NULL;
        *pde = pa_of(slot_pt[slot_pts_used++]) | TABLE;
    }
    return &((u64 *)(uintptr_t)(*pde & X86_PTE_ADDR))[(pa >> 12) & 511U];
}

/*
 * [pa, pa + len) at SLOT_VA(pa), read-write, NX, 4 KB pages, seen
 * by every pCPU. NULL as the contract says, and also if a page is already
 * another slot's or the page-table pool is used up.
 * shortcut: the pool is never refilled -- once slots have covered
 * SLOT_PTS distinct 2 MB blocks, a new block is refused; free tables by a
 * TLB shootdown if registrations ever move around that much.
 */
void *cpu_arch_map_ram_slot(u32 slot, uintptr_t pa, size_t len)
{
    void *va = NULL;
    bool ok;

    if (slot >= CPU_RAM_SLOTS || len == 0U || len > CPU_RAM_SLOT_SIZE ||
        ((u64)pa & (X86_PAGE - 1U)) != 0U || (u64)pa + len > IDMAP_TOP)
        return NULL;
    spin_lock(&slot_lock);
    ok = slot_len[slot] == 0U;
    for (u64 off = 0; ok && off < len; off += X86_PAGE) {
        const u64 *e = slot_pte((u64)pa + off);

        ok = e != NULL && *e == 0U;
    }
    if (ok) {
        for (u64 off = 0; off < len; off += X86_PAGE)
            *slot_pte((u64)pa + off) = ((u64)pa + off) | X86_PTE_P | X86_PTE_RW | X86_PTE_NX;
        slot_pa[slot] = pa;
        slot_len[slot] = len;
        va = (void *)(uintptr_t)SLOT_VA(pa);
    }
    spin_unlock(&slot_lock);
    return va;
}

/* Clear the slot's pages here. Another pCPU's TLB may keep them until it
 * evicts them, but they still map the same pa (see SLOT_VA). */
void cpu_arch_unmap_ram_slot(u32 slot)
{
    if (slot >= CPU_RAM_SLOTS)
        mmu_bug("unmap of a slot that does not exist");
    spin_lock(&slot_lock);
    for (u64 off = 0; off < slot_len[slot]; off += X86_PAGE) {
        *slot_pte(slot_pa[slot] + off) = 0;
        invlpg(SLOT_VA(slot_pa[slot] + off));
    }
    slot_len[slot] = 0;
    spin_unlock(&slot_lock);
}
