/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: the DMA requester table (iommu.c) over a fake
 * arch backend that logs every hook call in order, so a wrong order (attach
 * before map, unmap before detach), a leaked domain or a half-done failure
 * cannot pass on return codes alone.
 */
#include <stdarg.h>
#include <string.h>
#include <iommu.h>
#include <vm.h>
#include <vm_config.h>
#include "host_test.h"

int tests_run;
int tests_failed;

struct vm vm[NR_VMS];
static struct vm_config cfg[NR_VMS];

static char out[256];
int printk(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(out, sizeof(out), fmt, ap);
    va_end(ap);
    return 0;
}

/* The fake backend: a call log ("M1 A1:0x28 D:0x28 U1 ...") and knobs. */
static char log_[512];
static bool present = true;
static int fail_map, fail_attach, fail_unmap;
static u64 map_gpa, map_pa, map_len;
/* Every map call since the last log_is, for the runs a mirror makes. */
struct run { u64 gpa, pa, len; };
static struct run maps[8];
static u32 nmaps;

/* VM2's fake second stage: one entry per page of the window of setup()
 * plus one page past it (pa 0: not mapped). */
#define PG 0x1000U
#define S2_PAGES (0x800000U / PG + 1U)
static u64 s2[S2_PAGES];

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    u64 i = (gpa - m->config->mem_base) / PG;

    if (m->id != 2U || gpa < m->config->mem_base || i >= S2_PAGES || s2[i] == 0U)
        return -1;
    *pa = s2[i] + gpa % PG;
    return 0;
}

static bool window;                     /* the arch has an MSI page */
static u64 fail_gpa = ~0ULL;            /* a map at this GPA fails */

static void note(const char *fmt, ...)
{
    va_list ap;
    size_t n = strlen(log_);

    va_start(ap, fmt);
    vsnprintf(log_ + n, sizeof(log_) - n, fmt, ap);
    va_end(ap);
}

bool iommu_arch_present(void) { return present; }

int iommu_arch_map(struct vm *m, u64 gpa, u64 pa, u64 len)
{
    note("M%u ", (unsigned)m->id);
    map_gpa = gpa; map_pa = pa; map_len = len;
    if (nmaps < 8U)
        maps[nmaps++] = (struct run){ gpa, pa, len };
    return gpa == fail_gpa ? -1 : fail_map;
}

bool iommu_arch_msi_window(u64 *iova, u64 *pa)
{
    *iova = 0x8090000U;
    *pa = 0x8080000U;
    return window;
}

int iommu_arch_unmap(struct vm *m, u64 gpa, u64 len)
{
    note("X%u:0x%lx+0x%lx ", (unsigned)m->id, (unsigned long)gpa, (unsigned long)len);
    return fail_unmap;
}

void iommu_arch_unmap_all(struct vm *m) { note("U%u ", (unsigned)m->id); }

int iommu_arch_attach(struct vm *m, u32 dev)
{
    note("A%u:0x%x ", (unsigned)m->id, (unsigned)dev);
    return fail_attach;
}

void iommu_arch_detach(u32 dev) { note("D:0x%x ", (unsigned)dev); }

static bool log_is(const char *want)
{
    bool ok = strcmp(log_, want) == 0;

    if (!ok)
        printf("  log \"%s\", want \"%s\"\n", log_, want);
    log_[0] = '\0';
    nmaps = 0;
    return ok;
}

static void setup(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        vm[i].id = (u16)i;
        cfg[i] = (struct vm_config){ .mem_base = 0x1000000U * (i + 1U),
                                     .ram_pa = 0x40000000U + 0x1000000U * i,
                                     .mem_size = 0x800000U };
        vm[i].config = &cfg[i];
    }
}

static void test_refusals(void)
{
    /* No IOMMU: no passthrough, and nothing reached the arch. */
    present = false;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    present = true;
    /* A VM without RAM has nothing to give a device. */
    cfg[2].mem_size = 0;
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    cfg[2].mem_size = 0x800000U;
    /* An unknown load order: refused. */
    cfg[2].load_order = 7U;
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    cfg[2].load_order = VM_LOAD_STATIC;
    /* Map fails: the half-built domain is emptied, the device untouched. */
    fail_map = -1;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is("M1 U1 "));
    fail_map = 0;
    /* Attach fails: the domain built for it is emptied again. */
    fail_attach = -1;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is("M1 A1:0x28 U1 "));
    fail_attach = 0;
    /* None of it left an owner. */
    TEST_ASSERT(iommu_release(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is(""));
}

static void test_assign_release(void)
{
    /* First device: the VM's RAM window, then attach. */
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(log_is("M1 A1:0x28 "));
    TEST_ASSERT(map_gpa == cfg[1].mem_base && map_pa == cfg[1].ram_pa &&
                map_len == cfg[1].mem_size);
    /* Second device of the same VM: the domain is already there. */
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == 0);
    TEST_ASSERT(log_is("A1:0x30 "));
    /* A later device that fails to attach: no rollback of the domain the
     * first one uses, which stays owned. */
    fail_attach = -1;
    TEST_ASSERT(iommu_assign(&vm[1], 0x38) == -1);
    TEST_ASSERT(log_is("A1:0x38 "));
    fail_attach = 0;
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == -1);
    TEST_ASSERT(log_is(""));
    /* One owner per device, whichever VM asks. */
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == -1);
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    /* A group: refused while another VM holds one in it, not for its own. */
    TEST_ASSERT(iommu_assign_group(&vm[2], 0x40, 0x20, 0x4F) == -1);
    TEST_ASSERT(log_is(""));
    TEST_ASSERT(iommu_assign_group(&vm[1], 0x40, 0x20, 0x4F) == 0);
    TEST_ASSERT(log_is("A1:0x40 "));
    TEST_ASSERT(iommu_release(&vm[1], 0x40) == 0);
    TEST_ASSERT(log_is("D:0x40 "));
    /* Only the owner releases. */
    TEST_ASSERT(iommu_release(&vm[2], 0x28) == -1);
    TEST_ASSERT(log_is(""));
    /* Not the last device: detach only. The last: detach, then empty. */
    TEST_ASSERT(iommu_release(&vm[1], 0x28) == 0);
    TEST_ASSERT(log_is("D:0x28 "));
    TEST_ASSERT(iommu_release(&vm[1], 0x30) == 0);
    TEST_ASSERT(log_is("D:0x30 U1 "));
    /* Released means free: another VM can have it now. */
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == 0);
    TEST_ASSERT(log_is("M2 A2:0x28 "));
    TEST_ASSERT(iommu_release(&vm[2], 0x28) == 0);
    TEST_ASSERT(log_is("D:0x28 U2 "));
}

static void test_vm_release(void)
{
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == 0);
    TEST_ASSERT(iommu_assign(&vm[1], 0x38) == 0);
    log_[0] = '\0';
    /* Every device of VM1 blocked, its domain emptied once, VM2 untouched. */
    iommu_vm_release(&vm[1]);
    TEST_ASSERT(log_is("D:0x28 D:0x38 U1 "));
    iommu_vm_release(&vm[1]);
    TEST_ASSERT(log_is(""));
    TEST_ASSERT(iommu_release(&vm[2], 0x30) == 0);
    TEST_ASSERT(log_is("D:0x30 U2 "));
}

static bool map_is(u32 i, u64 gpa, u64 pa, u64 len)
{
    bool ok = i < nmaps && maps[i].gpa == gpa && maps[i].pa == pa && maps[i].len == len;

    if (!ok)
        printf("  map %u: 0x%lx -> 0x%lx +0x%lx\n", (unsigned)i, (unsigned long)maps[i].gpa,
               (unsigned long)maps[i].pa, (unsigned long)maps[i].len);
    return ok;
}

/* VM2 post-launched: its RAM is whatever its second stage maps in its
 * window (ADR-0038), not ram_pa. */
static void post_launched(bool on)
{
    cfg[2].load_order = on ? VM_LOAD_POST_LAUNCHED : VM_LOAD_STATIC;
    memset(s2, 0, sizeof(s2));
}

/* one owner per device, released like any; a post-launched VM's
 * devices are attached too (pt DMA), to an empty domain while it has no
 * RAM; a static VM's beside it as before. */
static void test_post_launched(void)
{
    post_launched(true);
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == 0);
    TEST_ASSERT(log_is("A2:0x30 "));                        /* nothing to map yet */
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == -1);
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == -1);
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(log_is("M1 A1:0x28 "));
    TEST_ASSERT(iommu_assign(&vm[2], 0x38) == 0);
    TEST_ASSERT(log_is("A2:0x38 "));                        /* the domain is there */
    TEST_ASSERT(iommu_release(&vm[2], 0x30) == 0);
    TEST_ASSERT(log_is("D:0x30 "));
    iommu_vm_release(&vm[2]);
    TEST_ASSERT(log_is("D:0x38 U2 "));
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == 0);           /* free again */
    iommu_vm_release(&vm[1]);
    TEST_ASSERT(log_is("A1:0x30 D:0x30 D:0x28 U1 "));      /* table order */
    post_launched(false);
}

/* The first device of a VM that already has RAM: the domain gets what the
 * second stage maps in the window, one map per run contiguous in both
 * spaces; holes and the page past the window are left out. */
static void test_mirror_on_attach(void)
{
    u64 b = cfg[2].mem_base;

    post_launched(true);
    s2[0] = 0x90000000U; s2[1] = 0x90001000U;               /* one run */
    s2[3] = 0x95000000U; s2[4] = 0x94000000U;               /* contiguous in GPA only */
    s2[S2_PAGES - 2U] = 0x96000000U;                        /* the window's last page */
    s2[S2_PAGES - 1U] = 0x97000000U;                        /* past it */
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == 0);
    TEST_ASSERT(nmaps == 4U && map_is(0, b, 0x90000000U, 0x2000U) &&
                map_is(1, b + 0x3000U, 0x95000000U, PG) && map_is(2, b + 0x4000U, 0x94000000U, PG) &&
                map_is(3, b + 0x7FF000U, 0x96000000U, PG));
    TEST_ASSERT(log_is("M2 M2 M2 M2 A2:0x30 "));
    iommu_vm_release(&vm[2]);
    TEST_ASSERT(log_is("D:0x30 U2 "));
    /* A run the arch cannot map: the half-built domain emptied, not owned. */
    fail_map = -1;
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == -1);
    TEST_ASSERT(log_is("M2 U2 "));
    fail_map = 0;
    TEST_ASSERT(iommu_release(&vm[2], 0x30) == -1);
    post_launched(false);
}

/* HC_VM_MEM_REGION after the device: the domain follows the second stage
 * inside the RAM window, for a post-launched VM with a device attached
 * only; one it cannot follow blocks the VM's devices. */
static void test_mem_region(void)
{
    u64 b = cfg[2].mem_base;

    post_launched(true);
    /* No device: nothing to follow. */
    s2[16] = 0x91000000U;
    iommu_vm_map(&vm[2], b + 0x10000U, PG);
    iommu_vm_unmap(&vm[2], b + 0x10000U, PG);
    TEST_ASSERT(log_is(""));
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == 0);
    TEST_ASSERT(log_is("M2 A2:0x30 "));
    /* Mapped: the new pages, as runs. */
    s2[17] = 0x91001000U; s2[18] = 0x93000000U;
    iommu_vm_map(&vm[2], b + 0x11000U, 0x2000U);
    TEST_ASSERT(nmaps == 2U && map_is(0, b + 0x11000U, 0x91001000U, PG) &&
                map_is(1, b + 0x12000U, 0x93000000U, PG));
    TEST_ASSERT(log_is("M2 M2 "));
    /* Clipped to the window: the page past it is not RAM. */
    iommu_vm_map(&vm[2], b + 0x7FF000U, 0x2000U);
    TEST_ASSERT(log_is(""));                                /* last page unmapped in s2 */
    s2[S2_PAGES - 2U] = 0x96000000U;
    s2[S2_PAGES - 1U] = 0x97000000U;
    iommu_vm_map(&vm[2], b + 0x7FF000U, 0x2000U);
    TEST_ASSERT(nmaps == 1U && map_is(0, b + 0x7FF000U, 0x96000000U, PG));
    TEST_ASSERT(log_is("M2 "));
    iommu_vm_map(&vm[2], b - PG, PG);                       /* below the window */
    iommu_vm_unmap(&vm[2], b + 0x800000U, 0x10000U);        /* past it */
    TEST_ASSERT(log_is(""));
    /* Unmapped: before the hypercall returns, clipped too. */
    iommu_vm_unmap(&vm[2], b + 0x10000U, 0x3000U);
    TEST_ASSERT(log_is("X2:0x3010000+0x3000 "));
    iommu_vm_unmap(&vm[2], b + 0x7FF000U, 0x2000U);
    TEST_ASSERT(log_is("X2:0x37ff000+0x1000 "));
    /* A static VM's domain is its configured RAM: MEM_REGION leaves it. */
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    log_[0] = '\0';
    iommu_vm_map(&vm[1], cfg[1].mem_base, PG);
    iommu_vm_unmap(&vm[1], cfg[1].mem_base, PG);
    TEST_ASSERT(log_is(""));
    iommu_vm_release(&vm[1]);
    log_[0] = '\0';
    /* An unmap the arch cannot do: the devices detached, then the domain
     * emptied -- still VM2's, no longer followed, released without a
     * second detach. */
    TEST_ASSERT(iommu_assign(&vm[2], 0x38) == 0);
    TEST_ASSERT(log_is("A2:0x38 "));
    fail_unmap = -1;
    iommu_vm_unmap(&vm[2], b + 0x11000U, PG);
    fail_unmap = 0;
    TEST_ASSERT(log_is("X2:0x3011000+0x1000 D:0x30 D:0x38 U2 "));
    TEST_ASSERT(strstr(out, "VM2: domain cannot follow its RAM, its devices are blocked") != NULL);
    iommu_vm_map(&vm[2], b + 0x11000U, PG);
    iommu_vm_unmap(&vm[2], b + 0x11000U, PG);
    TEST_ASSERT(log_is(""));
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == -1);          /* still VM2's */
    /* A new device: a fresh domain from the second stage. */
    s2[17] = 0; s2[18] = 0;
    TEST_ASSERT(iommu_assign(&vm[2], 0x40) == 0);
    TEST_ASSERT(nmaps == 2U && map_is(0, b + 0x10000U, 0x91000000U, PG) &&
                map_is(1, b + 0x7FF000U, 0x96000000U, PG));
    TEST_ASSERT(log_is("M2 M2 A2:0x40 "));
    /* A map the arch cannot do: blocked the same way. */
    s2[20] = 0x92000000U;
    fail_map = -1;
    iommu_vm_map(&vm[2], b + 0x14000U, PG);
    fail_map = 0;
    TEST_ASSERT(log_is("M2 D:0x40 U2 "));
    iommu_vm_release(&vm[2]);
    TEST_ASSERT(log_is(""));                    /* block_all detached and emptied it all */
    post_launched(false);
}

/* A domain is read/write: a VM with a read-only page in its RAM
 * (iommu_vm_ram_ro) gets no device until all it has is released with it
 * (iommu_vm_release), and iommu_vm_owns names the VMs that have one, which
 * get no such page. For a DM-launched VM and a static one. */
static void test_ram_ro(void)
{
    post_launched(true);
    s2[0] = 0x90000000U;
    for (u32 i = 1; i <= 2U; i++) {
        struct vm *m = &vm[i], *other = &vm[3U - i];
        char took[32], gone[32];

        snprintf(took, sizeof(took), "M%u A%u:0x30 ", (unsigned)i, (unsigned)i);
        snprintf(gone, sizeof(gone), "D:0x30 U%u ", (unsigned)i);
        /* who has a device: until the last one is given back */
        TEST_ASSERT(!iommu_vm_owns(m) && !iommu_vm_owns(other));
        TEST_ASSERT(iommu_assign(m, 0x30) == 0 && iommu_assign(m, 0x38) == 0);
        TEST_ASSERT(iommu_vm_owns(m) && !iommu_vm_owns(other));
        TEST_ASSERT(iommu_release(m, 0x30) == 0 && iommu_vm_owns(m));
        TEST_ASSERT(iommu_release(m, 0x38) == 0 && !iommu_vm_owns(m));
        /* read-only RAM: refused before the arch hears of it, any device,
         * alone or as a group, however often */
        log_[0] = '\0';
        iommu_vm_ram_ro(m);
        TEST_ASSERT(iommu_assign(m, 0x30) == -1 && iommu_assign(m, 0x38) == -1);
        TEST_ASSERT(iommu_assign_group(m, 0x30, 0x30, 0x3F) == -1);
        TEST_ASSERT(log_is("") && !iommu_vm_owns(m));
        /* the page moved, went or came back: still refused */
        iommu_vm_unmap(m, cfg[i].mem_base, PG);
        iommu_vm_map(m, cfg[i].mem_base, PG);
        TEST_ASSERT(iommu_assign(m, 0x30) == -1 && log_is(""));
        /* the other VM may have the same device, and its end changes nothing */
        TEST_ASSERT(iommu_assign(other, 0x30) == 0 && iommu_vm_owns(other) && !iommu_vm_owns(m));
        TEST_ASSERT(iommu_release(m, 0x30) == -1);
        iommu_vm_release(other);
        log_[0] = '\0';
        TEST_ASSERT(iommu_assign(m, 0x30) == -1 && log_is(""));
        /* destroyed: the very same call succeeds */
        iommu_vm_release(m);
        TEST_ASSERT(iommu_assign(m, 0x30) == 0 && log_is(took));
        /* one device released is not the VM destroyed */
        iommu_vm_ram_ro(m);
        TEST_ASSERT(iommu_release(m, 0x30) == 0 && log_is(gone));
        TEST_ASSERT(iommu_assign(m, 0x30) == -1 && log_is(""));
        iommu_vm_release(m);
        TEST_ASSERT(log_is(""));
    }
    /* a device blocked because the domain could not follow is still owned */
    TEST_ASSERT(iommu_assign(&vm[2], 0x30) == 0);
    fail_unmap = -1;
    iommu_vm_unmap(&vm[2], cfg[2].mem_base, PG);
    fail_unmap = 0;
    TEST_ASSERT(strstr(log_, "D:0x30 U2 ") != NULL && iommu_vm_owns(&vm[2]));
    TEST_ASSERT(iommu_release(&vm[2], 0x30) == 0 && !iommu_vm_owns(&vm[2]));
    log_[0] = '\0';
    post_launched(false);
}

/* One blocked DMA from `dev`: the line printed, "" if none. */
static const char *fault(u32 dev, u64 addr)
{
    out[0] = '\0';
    iommu_fault(dev, addr, true);
    return out;
}

static bool says(const char *line, const char *want)
{
    bool ok = strstr(line, want) != NULL;

    if (!ok)
        printf("  printed \"%s\", want \"%s\"\n", line, want);
    return ok;
}

static void test_fault(void)
{
    TEST_ASSERT(iommu_assign(&vm[2], 0x28) == 0 && iommu_assign(&vm[2], 0x30) == 0);
    iommu_fault(0x28, 0x5000, true);
    TEST_ASSERT(strstr(out, "dev 0x28 (VM2) write 0x5000 (fault 1)") != NULL);
    iommu_fault(0x99, 0x6000, false);
    TEST_ASSERT(strstr(out, "dev 0x99 (unassigned) read 0x6000 (fault 1)") != NULL);
    /* A faulting loop: 8 printed, then one in 1024 with that requester's total. */
    for (u32 i = 2; i <= 8U; i++)
        iommu_fault(0x28, i, true);
    TEST_ASSERT(strstr(out, "dev 0x28 (VM2) write 0x8 (fault 8)") != NULL);
    TEST_ASSERT(*fault(0x28, 9) == '\0');                   /* the 9th is not printed */
    /* another requester's faults are its own: a loop elsewhere does not
     * hide them (the gate's blocked probe ahead of its SR-IOV round) */
    iommu_fault(0x30, 0x7000, false);
    TEST_ASSERT(strstr(out, "dev 0x30 (VM2) read 0x7000 (fault 1)") != NULL);
    iommu_fault(0x99, 0x6004, false);
    TEST_ASSERT(strstr(out, "dev 0x99 (unassigned) read 0x6004 (fault 2)") != NULL);
    for (u32 i = 10; i <= 1024U; i++)
        iommu_fault(0x28, i, true);
    TEST_ASSERT(strstr(out, "dev 0x28 (VM2) write 0x400 (fault 1024)") != NULL);
    /* VM2 again (its reboot, or a DM VM re-created with id 2): the count
     * goes on, so a reboot loop reopens no flood; its next report prints */
    TEST_ASSERT(iommu_release(&vm[2], 0x28) == 0 && iommu_assign(&vm[2], 0x28) == 0);
    TEST_ASSERT(says(fault(0x28, 0x8000), "dev 0x28 (VM2) write 0x8000 (fault 1025)"));
    TEST_ASSERT(*fault(0x28, 0x8004) == '\0');
    /* handed from VM2 to VM1: another owner, counted from 1 */
    TEST_ASSERT(iommu_release(&vm[2], 0x28) == 0 && iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(says(fault(0x28, 0x8008), "dev 0x28 (VM1) write 0x8008 (fault 1)"));
    iommu_vm_release(&vm[1]);
    iommu_vm_release(&vm[2]);
    log_[0] = '\0';
}

/* A device released while its DMA still runs: "(released)", a count of its
 * own that no other requester's loop uses up and no reuse of its table
 * slot drops. Two release cycles by one VM: the second goes on counting,
 * its next report printed. */
static void test_fault_released(void)
{
    const char *who = NULL;
    char want[64];
    u32 n = 0;

    TEST_ASSERT(iommu_assign(&vm[2], 0x40) == 0 && iommu_release(&vm[2], 0x40) == 0);
    for (u32 i = 1; i <= 8U; i++)
        TEST_ASSERT(says(fault(0x40, 0x1000U * i), "dev 0x40 (released) write"));
    TEST_ASSERT(says(out, "(fault 8)") && *fault(0x40, 0x9000) == '\0');
    TEST_ASSERT(iommu_assign(&vm[2], 0x40) == 0);
    TEST_ASSERT(says(fault(0x40, 0xa000), "dev 0x40 (VM2) write 0xa000 (fault 1)"));
    TEST_ASSERT(iommu_release(&vm[2], 0x40) == 0);
    TEST_ASSERT(says(fault(0x40, 0xb000), "dev 0x40 (released) write 0xb000 (fault 10)"));
    TEST_ASSERT(*fault(0x40, 0xb004) == '\0');
    /* every slot taken, 0x108 released, 0x200 in its slot, a loop from a
     * requester never assigned: 0x108's first fault still prints */
    while (iommu_assign(&vm[1], 0x101U + n) == 0)
        n++;
    TEST_ASSERT(n == IOMMU_DEV_MAX && iommu_release(&vm[1], 0x108) == 0 && iommu_assign(&vm[1], 0x200) == 0);
    for (u32 i = 0; i < 8U; i++)
        (void)fault(0x999, i);
    TEST_ASSERT(*fault(0x999, 8) == '\0');
    TEST_ASSERT(says(fault(0x108, 0xc000), "dev 0x108 (released) write 0xc000 (fault 1)"));
    TEST_ASSERT(says(fault(0x200, 0xd000), "dev 0x200 (VM1) write 0xd000 (fault 1)"));
    /* the held ones are never forgotten, however many come and go */
    TEST_ASSERT(iommu_release(&vm[1], 0x101) == 0);
    for (u32 i = 0; i < 2U * IOMMU_DEV_MAX + 2U; i++)
        TEST_ASSERT(iommu_assign(&vm[2], 0x600U + i) == 0 && iommu_release(&vm[2], 0x600U + i) == 0);
    TEST_ASSERT(says(fault(0x102, 0xd004), "dev 0x102 (VM1) write 0xd004 (fault 1)"));
    TEST_ASSERT(says(fault(0x200, 0xd008), "dev 0x200 (VM1) write 0xd008 (fault 2)"));
    iommu_vm_release(&vm[1]);
    /* a requester table full of released ones: the one released longest
     * ago is forgotten (never assigned, as far as its lines go) */
    for (u32 i = 0; i < 2U * IOMMU_DEV_MAX; i++)
        TEST_ASSERT(iommu_assign(&vm[2], 0x500U + i) == 0 && iommu_release(&vm[2], 0x500U + i) == 0);
    (void)iommu_fault_count(0x40, IOMMU_FAULT_DMA, &who);       /* the shared count, used up */
    TEST_ASSERT(strcmp(who, "unassigned") == 0);
    snprintf(want, sizeof(want), "dev 0x%x (released) write 0xe000 (fault 1)", 0x500U + 2U * IOMMU_DEV_MAX - 1U);
    TEST_ASSERT(says(fault(0x500U + 2U * IOMMU_DEV_MAX - 1U, 0xe000), want));
    log_[0] = '\0';
}

/* The arches' other reports (an interrupt VT-d blocked, an AMD-Vi or
 * SMMUv3 event): the same throttle, per requester, a count of their own
 * beside its DMA faults, named as its DMA faults are. */
static void test_fault_count(void)
{
    const char *who = NULL;

    TEST_ASSERT(iommu_assign(&vm[0], 0x28) == 0);
    for (u32 i = 1; i <= 9U; i++)
        (void)fault(0x28, i);                               /* its DMA prints used up */
    TEST_ASSERT(iommu_fault_count(0x28, IOMMU_FAULT_OTHER, &who) == 1U && strcmp(who, "VM0") == 0);
    for (u32 i = 2; i <= 8U; i++)
        TEST_ASSERT(iommu_fault_count(0x28, IOMMU_FAULT_OTHER, &who) == i);
    TEST_ASSERT(iommu_fault_count(0x28, IOMMU_FAULT_OTHER, &who) == 0U);       /* the 9th quiet */
    TEST_ASSERT(iommu_fault_count(0x77, IOMMU_FAULT_OTHER, &who) == 1U && strcmp(who, "unassigned") == 0);
    for (u32 i = 10; i < 1024U; i++)
        (void)iommu_fault_count(0x28, IOMMU_FAULT_OTHER, &who);
    TEST_ASSERT(iommu_fault_count(0x28, IOMMU_FAULT_OTHER, &who) == 1024U);
    TEST_ASSERT(iommu_release(&vm[0], 0x28) == 0);
    TEST_ASSERT(iommu_fault_count(0x28, IOMMU_FAULT_OTHER, &who) == 1U && strcmp(who, "released") == 0);
    TEST_ASSERT(iommu_fault_count(0x77, IOMMU_FAULT_OTHER, &who) == 2U);
    iommu_vm_release(&vm[0]);
    log_[0] = '\0';
}

/* ADR-0044: an arch whose MSIs go through the domain (arm64's ITS
 * doorbell) gets that page with the RAM, before the attach; if it cannot
 * be mapped, the device is refused and the domain emptied. */
static void test_msi_window(void)
{
    window = true;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == 0);
    TEST_ASSERT(log_is("M1 M1 A1:0x28 "));
    TEST_ASSERT(map_gpa == 0x8090000U && map_pa == 0x8080000U && map_len == 0x1000U);
    TEST_ASSERT(iommu_assign(&vm[1], 0x30) == 0);           /* the domain has it */
    TEST_ASSERT(log_is("A1:0x30 "));
    iommu_vm_release(&vm[1]);
    log_[0] = '\0';
    fail_gpa = 0x8090000U;
    TEST_ASSERT(iommu_assign(&vm[1], 0x28) == -1);
    TEST_ASSERT(log_is("M1 M1 U1 "));
    fail_gpa = ~0ULL;
    /* A post-launched VM's domain gets it too, after its RAM. */
    post_launched(true);
    map_gpa = 0;
    TEST_ASSERT(iommu_assign(&vm[2], 0x40) == 0);
    TEST_ASSERT(map_gpa == 0x8090000U && map_len == 0x1000U);
    iommu_vm_release(&vm[2]);
    log_[0] = '\0';
    post_launched(false);
    window = false;
}

static void test_full(void)
{
    u32 n = 0;

    while (iommu_assign(&vm[1], 0x100U + n) == 0)
        n++;
    TEST_ASSERT(n == IOMMU_DEV_MAX);
    /* The refused one changed nothing: the domain stays, not re-mapped. */
    log_[0] = '\0';
    TEST_ASSERT(iommu_assign(&vm[2], 0x200U) == -1);
    TEST_ASSERT(log_is(""));
    /* Nor for the VM whose domain exists: no attach, no unmap. */
    TEST_ASSERT(iommu_assign(&vm[1], 0x200U) == -1);
    TEST_ASSERT(log_is(""));
    iommu_vm_release(&vm[1]);
    log_[0] = '\0';
}

int main(void)
{
    setup();
    test_refusals();
    test_assign_release();
    test_vm_release();
    test_post_launched();
    test_mirror_on_attach();
    test_mem_region();
    test_ram_ro();
    test_fault();
    test_fault_released();
    test_fault_count();
    test_msi_window();
    test_full();

    printf("iommu %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
