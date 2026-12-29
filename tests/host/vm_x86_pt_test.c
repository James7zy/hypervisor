/* SPDX-License-Identifier: BSD-3-Clause */
/* vm_x86.c's passthrough view, host-side: where a DM-launched VM sees a
 * function behind a root port (and what it may not be seen over), the
 * configuration window answering at that BDF, and its MSI remapping
 * entries keyed by the host BDF, set and cleared; a static Linux VM's
 * ECAM window (its MCFG's) with the same functions, every register, and
 * the VFs of the PF it holds, one and then both lent to VM2 and back.
 * The PCI checks are the real ones (x86 and common pci.c); the vdev,
 * IOMMU, VF lending and bus are stubs. */
#include <stdarg.h>
#include "host_test.h"
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include <pci.h>
#include <iommu.h>
#include <ptdev.h>
#include <cpu.h>
#include <percpu.h>
#include "../../hypervisor/arch/x86/common/vendor.h"
#include "../../hypervisor/arch/x86/common/vintr.h"
#include "../../hypervisor/arch/x86/common/ioapic.h"
#include "../../hypervisor/arch/x86/common/x86.h"
#include "../../hypervisor/arch/x86/guest/x86_boot.h"

int tests_run;
int tests_failed;

#define PF PCI_BDF(4, 0, 0)     /* behind root port 0:9.0: VM1 sees it at 0:9.0 */
#define AT_VF0 PCI_BDF(0, 25, 0) /* a bus-0 function VM1 holds too, where PF's VF 0 would be */

/* VM1: a static Linux VM with the watchdog, holding a PF (its MCFG and
 * ECAM window); VM2: post-launched, with the watchdog (cfg_port answers
 * 0:1e.0) */
const struct vm_config vm_configs[NR_VMS] = {
    [1] = { .load_order = VM_LOAD_STATIC, .vwdt_base = 0xFEBFF000U, .mem_size = 0x10000000U,
            .entry = X86_BOOT_KERNEL_GPA, .arch.bootinfo_ipa = X86_BOOT_PARAMS_GPA, .nr_vcpus = 2,
            .arch.pt = { { PF, 0, 0 }, { AT_VF0, 0, 0 } } },
    [2] = { .load_order = VM_LOAD_POST_LAUNCHED, .vwdt_base = 0xFEBFF000U },
};
struct vm vm[NR_VMS];
const char x86_virt_name[] = "SVM";
u8 x86_apic_id[1];
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
void x86_ipi_print(void) {}

int printk(const char *fmt, ...) { (void)fmt; return 0; }
u64 cpu_arch_timer_freq(void) { return 0; }
static u8 ram_byte;
void *cpu_arch_map_ram(uintptr_t pa, size_t len) { (void)pa; (void)len; return &ram_byte; }
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }
void vm_guest_stop(struct vm *m, u32 event) { (void)m; (void)event; }
/* the boot x86_vm_boot_prepare asks for */
static struct x86_boot_cfg boot;
int x86_boot_build(u8 *ram, const struct x86_boot_cfg *c) { (void)ram; boot = *c; return 0; }
int x86_ioapic_mmio(struct mmio_access *a, void *ctx) { (void)a; (void)ctx; return -1; }
int x86_ioapic_route(u32 gsi, u8 apic_id) { (void)gsi; (void)apic_id; return -1; }
void x86_ioapic_mask(u32 gsi, bool masked) { (void)gsi; (void)masked; }
void x86_ioapic_unmask_to(u32 gsi, u8 apic_id) { (void)gsi; (void)apic_id; }
int x86_msi_pcpu(struct vm *m, u64 addr, u32 data) { (void)m; (void)addr; (void)data; return 0; }
int ptdev_assign(struct vm *m, u32 phys, u32 virt, bool level)
{ (void)m; (void)phys; (void)virt; (void)level; return -1; }
void ptdev_release_vm(struct vm *m) { (void)m; }
bool iommu_arch_present(void) { return true; }
/* the functions the IOMMU holds for some VM: assigned less released */
static int iommu_held;
static u32 iommu_last;
static bool iommu_full;     /* iommu_assign refuses */
int iommu_assign(struct vm *m, u32 dev)
{
    (void)m;
    if (iommu_full)
        return -1;
    iommu_held++;
    iommu_last = dev;
    return 0;
}
int iommu_release(struct vm *m, u32 dev) { (void)m; iommu_held--; iommu_last = dev; return 0; }
void iommu_vm_release(struct vm *m) { (void)m; }
/* each VM's ECAM window, as vm_arch_devices_init registers it */
static mmio_handler_t ecam_fn[NR_VMS];
static u64 ecam_len[NR_VMS];
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t handler, void *ctx)
{
    (void)ctx;
    if (base == X86_BOOT_ECAM_GPA) {
        ecam_fn[m - vm] = handler;
        ecam_len[m - vm] = len;
    }
    return 0;
}
static u32 wdt_reads;
u32 vwdt_cfg_read(struct vm *m, u32 off, u32 size) { (void)m; (void)off; (void)size; wdt_reads++; return 0x25ab8086U; }
void vwdt_cfg_write(struct vm *m, u32 off, u32 size, u32 val) { (void)m; (void)off; (void)size; (void)val; }

/* VM1's and VM2's 0xCF8 handler, as vm_arch_devices_init registers it */
static mmio_handler_t cfg_fn, cfg_fn1;
int pio_bus_register(struct vm *m, u64 port, u64 len, mmio_handler_t handler, void *ctx)
{
    (void)len; (void)ctx;
    if (m == &vm[2] && port == 0xCF8U)
        cfg_fn = handler;
    if (m == &vm[1] && port == 0xCF8U)
        cfg_fn1 = handler;
    return 0;
}

/* the vdev layer: whose configuration space a read reached, which
 * register; the last write */
static u16 read_bdf;
static u32 read_off;
static struct { u16 bdf; u32 off, size, val, n; } wr;
int pci_vdev_assign(struct pci_vdev *v, struct vm *m, const struct pci_pdev *p)
{
    *v = (struct pci_vdev){ .p = p, .m = m, .vbdf = p->bdf };
    return 0;
}
void pci_vdev_drop(struct pci_vdev *v) { *v = (struct pci_vdev){ 0 }; }
void pci_vdev_release(struct pci_vdev *v) { pci_vdev_drop(v); }
void pci_vdev_quiesce(struct pci_vdev *v) { (void)v; }
u32 pci_vdev_read(const struct pci_vdev *v, u32 off, u32 size)
{
    (void)size;
    read_bdf = v->p->bdf;
    read_off = off;
    return 0x11e81234U;
}
void pci_vdev_write(struct pci_vdev *v, u32 off, u32 size, u32 val)
{
    wr.bdf = v->p->bdf; wr.off = off; wr.size = size; wr.val = val; wr.n++;
}
/* the PF's VF 0 while its VFs are on, where its VM sees it: 0:9.0 plus
 * First VF Offset 0x80 (0:19.0); VF 1 at 0:19.2 */
static bool vfs_on;
static const struct pci_pdev vf0 = { .bdf = PCI_BDF(4, 16, 0), .vendor = 0x8086, .device = 0x10ca, .vf = 1 };
static u32 vf_off;
const struct pci_pdev *pci_vdev_vf(const struct pci_vdev *v, u16 vbdf)
{
    return vfs_on && v->p != NULL && v->p->bdf == PF && (vbdf == AT_VF0 || vbdf == PCI_BDF(0, 25, 2)) ?
           &vf0 : NULL;
}
/* VFs lent less given back, the last one either way; lend_rc refuses a
 * lend; renumber moves the record to another RID as the lend runs (VF
 * Enable off and on again meanwhile) */
static int lent;
static const struct pci_pdev *lend_vf;
static int lend_rc;
static bool renumber;
int pci_vf_lend(const struct pci_pdev *vf, bool lend)
{
    lend_vf = vf;
    if (lend && lend_rc != 0)
        return lend_rc;
    if (lend && renumber)
        ((struct pci_pdev *)vf)->bdf = (u16)(vf->bdf + 1U);
    lent += lend ? 1 : -1;
    return 0;
}
u32 pci_vdev_vf_read(const struct pci_pdev *vf, u32 off, u32 size)
{
    (void)size;
    vf_off = off;
    return vf == &vf0 ? 0x10ca8086U : 0U;
}

/* the IOMMU's remapping entries: the requester each was set or cleared for */
static u16 msi_set_bdf, msi_clear_bdf;
int x86_iommu_msi(u16 bdf, u32 idx, u32 k, u32 apic_id, u32 vector, u64 *addr, u32 *data)
{
    (void)idx; (void)k; (void)apic_id; (void)vector;
    msi_set_bdf = bdf;
    *addr = 0xFEE00000U;
    *data = idx;
    return 0;
}
void x86_iommu_msi_clear(u16 bdf, u32 idx, u32 k) { (void)idx; (void)k; msi_clear_bdf = bdf; }

/* the root ports forward (Memory Space, Bus Master); --wrap: the real read is port I/O */
u32 __wrap_pci_cfg_read(u16 bdf, u32 off, u32 size);
u32 __wrap_pci_cfg_read(u16 bdf, u32 off, u32 size)
{
    (void)bdf; (void)size;
    return off == 0x04U ? 6U : 0U;
}

static struct pci_pdev port(u16 bdf, u8 sec)
{
    return (struct pci_pdev){ .bdf = bdf, .cls = 0x0604, .sec = sec, .sub = sec, .port = PCI_PORT_ROOT };
}

static struct pci_pdev edu(u16 bdf, u64 bar)
{
    return (struct pci_pdev){ .bdf = bdf, .vendor = 0x1234, .device = 0x11e8, .cls = 0x00FF,
                              .bar = { { bar, 0x100000U, false, false } } };
}

/* a configuration access through VM2's 0xCF8 / 0xCFC: its result, the
 * handler's return in *rc */
static u32 cfg(u32 latch, u32 off, int *rc)
{
    struct mmio_access a = { .offset = 0, .size = 4, .is_write = true, .data = latch };

    (void)cfg_fn(&a, &vm[2]);
    a = (struct mmio_access){ .offset = 4U + (off & 3U), .size = 4, .is_write = false };
    *rc = cfg_fn(&a, &vm[2]);
    return (u32)a.data;
}

/* the same through VM1's */
static u32 cfg1(u32 latch, int *rc)
{
    struct mmio_access a = { .offset = 0, .size = 4, .is_write = true, .data = latch };

    (void)cfg_fn1(&a, &vm[1]);
    a = (struct mmio_access){ .offset = 4U, .size = 4, .is_write = false };
    *rc = cfg_fn1(&a, &vm[1]);
    return (u32)a.data;
}

/* an access to VM1's ECAM window: register `off` of `vbdf`; a read's
 * result (the handler's return in *rc) */
static u64 ecam(u16 vbdf, u32 off, u8 size, bool write, u32 val, int *rc)
{
    struct mmio_access a = { .addr = X86_BOOT_ECAM_GPA + ((u64)vbdf << 12) + off,
                             .offset = ((u64)vbdf << 12) + off, .size = size, .is_write = write,
                             .data = write ? val : 0x5A5A5A5AU };

    *rc = ecam_fn[1](&a, &vm[1]);
    return a.data;
}

/* VM1: its boot names the ECAM window; the window holds VM1's PF (seen at
 * 0:9.0) from 0x100 up, the watchdog below 0x100 only, the PF's VFs
 * read-only while they are on, through the ECAM and 0xCF8 alike */
static void test_ecam(void)
{
    const u16 at = PCI_BDF(0, 9, 0), wdt = PCI_BDF(0, 30, 0), vf = PCI_BDF(0, 25, 2);
    struct vm *m = &vm[1];
    int rc;

    m->id = 1;
    m->config = &vm_configs[1];
    TEST_ASSERT(x86_vm_boot_prepare(m) == 0 && boot.ecam_gpa == X86_BOOT_ECAM_GPA &&
                boot.pci_mmio_base == X86_BOOT_PCI_MMIO);
    TEST_ASSERT(X86_BOOT_ECAM_GPA == 0xBFF00000U);
    TEST_ASSERT(x86_vm_pt_assign(m) == 0);

    /* 0xCF8: VF 1 at 0:19.2 only while the VFs are on; the PF is still the
     * PF, and a function VM1 holds at 0:19.0 is still that function */
    TEST_ASSERT(cfg1(0x80000000U | (u32)vf << 8, &rc) != 0x10ca8086U && rc != 0);
    vfs_on = true;
    TEST_ASSERT(cfg1(0x80000000U | (u32)vf << 8, &rc) == 0x10ca8086U && rc == 0 && vf_off == 0);
    TEST_ASSERT(cfg1(0x80000000U | (u32)at << 8, &rc) == 0x11e81234U && rc == 0 && read_bdf == PF);
    vf_off = 0x55U;
    TEST_ASSERT(cfg1(0x80000000U | (u32)AT_VF0 << 8, &rc) == 0x11e81234U && rc == 0 && read_bdf == AT_VF0 &&
                vf_off == 0x55U);
    vfs_on = false;

    TEST_ASSERT(ecam_fn[1] != NULL && ecam_len[1] == X86_BOOT_ECAM_SIZE && ecam_fn[2] == NULL &&
                ecam_fn[0] == NULL);
    if (ecam_fn[1] == NULL)
        return;
    /* the PF: below and from 0x100 up, through pci_vdev, at the register asked */
    TEST_ASSERT(ecam(at, 0, 4, false, 0, &rc) == 0x11e81234U && rc == 0 && read_bdf == PF && read_off == 0);
    TEST_ASSERT(ecam(at, 0x100, 4, false, 0, &rc) == 0x11e81234U && read_off == 0x100U);
    TEST_ASSERT(ecam(at, 0x16E, 2, false, 0, &rc) == 0x11e81234U && read_off == 0x16EU);
    /* SR-IOV Control and NumVFs, written as the guest writes them */
    (void)ecam(at, 0x170, 2, true, 8, &rc);
    TEST_ASSERT(rc == 0 && wr.bdf == PF && wr.off == 0x170U && wr.size == 2U && wr.val == 8U);
    (void)ecam(at, 0x168, 2, true, 9, &rc);
    TEST_ASSERT(wr.off == 0x168U && wr.val == 9U && wr.n == 2U);
    /* unaligned or 8 bytes: all ones, the write dropped */
    TEST_ASSERT(ecam(at, 0x102, 4, false, 0, &rc) == ~0ULL && rc == 0);
    TEST_ASSERT(ecam(at, 0x100, 8, false, 0, &rc) == ~0ULL);
    (void)ecam(at, 0x101, 2, true, 1, &rc);
    TEST_ASSERT(wr.n == 2U);
    /* an empty slot reads all ones (no device model to ask), its write dropped */
    TEST_ASSERT(ecam(PCI_BDF(0, 5, 0), 0, 4, false, 0, &rc) == ~0ULL && rc == 0);
    (void)ecam(PCI_BDF(0, 5, 0), 4, 2, true, 6, &rc);
    TEST_ASSERT(rc == 0 && wr.n == 2U);
    /* the watchdog: below 0x100 only */
    wdt_reads = 0;
    TEST_ASSERT(ecam(wdt, 0, 4, false, 0, &rc) == 0x25ab8086U && wdt_reads == 1U);
    TEST_ASSERT(ecam(wdt, 0x100, 4, false, 0, &rc) == ~0ULL && wdt_reads == 1U);
    /* VF 1: only while the VFs are on, every register through
     * pci_vdev_vf_read, writes dropped */
    TEST_ASSERT(ecam(vf, 0, 4, false, 0, &rc) == ~0ULL);
    vfs_on = true;
    TEST_ASSERT(ecam(vf, 0, 4, false, 0, &rc) == 0x10ca8086U && rc == 0 && vf_off == 0);
    TEST_ASSERT(ecam(vf, 0x100, 4, false, 0, &rc) == 0x10ca8086U && vf_off == 0x100U);
    (void)ecam(vf, 4, 2, true, 6, &rc);
    TEST_ASSERT(rc == 0 && wr.n == 2U);
    vfs_on = false;
}

#define VF0 PCI_BDF(4, 16, 0)   /* PF's VFs: VM2 sees either at 0:9.0 */
#define VF1 PCI_BDF(4, 16, 2)

static struct pci_pdev vf_rec(u16 bdf, u64 bar)
{
    return (struct pci_pdev){ .bdf = bdf, .vendor = 0x8086, .device = 0x10ca, .cls = 0x0200, .vf = 1,
                              .bar = { { bar, 0x4000U, false, true } } };
}

/* VM1 holds PF (test_ecam); VM2 is lent its VF 1, seen at function 0 of
 * PF's slot (0:9.0), with its own MSI remapping; not while the lend is
 * refused or the record moved on; not VM1, which has the VF in its view
 * already; given back at deassign and at VM2's destroy. VM2 holds 2:0.0
 * at 0:8.0 throughout. */
static void test_lend(void)
{
    struct vm *m = &vm[2];
    const int held = iommu_held;
    u64 pa;
    u32 pd;
    int rc;

    pci_sriovs[0].pf = PF;
    pci_pdevs[9] = vf_rec(VF0, 0xFEB00000U);
    pci_pdevs[10] = vf_rec(VF1, 0xFEB04000U);
    pci_n_pdevs = 11;

    /* not to the PF's own VM: nothing lent */
    lend_vf = NULL;
    TEST_ASSERT(vm_arch_dev_assign(&vm[1], VF1) == VM_DEV_EPERM && lend_vf == NULL);
    /* the lend refused (VFs off, the VF past NumVFs, lent already): nothing held */
    lend_rc = -1;
    TEST_ASSERT(vm_arch_dev_assign(m, VF1) == VM_DEV_EBUSY && lent == 0 && iommu_held == held);
    lend_rc = 0;
    /* the record another RID's by the time it is lent: given back */
    renumber = true;
    TEST_ASSERT(vm_arch_dev_assign(m, VF1) == VM_DEV_EBUSY && lent == 0 && lend_vf == &pci_pdevs[10] &&
                iommu_held == held);
    renumber = false;
    pci_pdevs[10].bdf = VF1;
    /* the IOMMU refuses it: given back */
    iommu_full = true;
    TEST_ASSERT(vm_arch_dev_assign(m, VF1) == VM_DEV_EBUSY && lent == 0 && lend_vf == &pci_pdevs[10] &&
                iommu_held == held);
    iommu_full = false;
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 9, 0) << 8, 0, &rc);
    TEST_ASSERT(rc != 0);

    /* lent: at 0:9.0, not 0:9.2; the IOMMU holds the VF's RID */
    TEST_ASSERT(vm_arch_dev_assign(m, VF1) == 0 && lent == 1 && lend_vf == &pci_pdevs[10] &&
                iommu_held == held + 1 && iommu_last == VF1);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 9, 0) << 8, 0, &rc) == 0x11e81234U && rc == 0 &&
                read_bdf == VF1);
    read_bdf = 0;
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 9, 2) << 8, 0, &rc);
    TEST_ASSERT(rc != 0 && read_bdf == 0);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 8, 0) << 8, 0, &rc) == 0x11e81234U &&
                read_bdf == PCI_BDF(2, 0, 0));
    /* its MSIs: the remapping entry is the VF's */
    TEST_ASSERT(vm_arch_msi_bind(m, PCI_BDF(0, 9, 0), 0, 7, 0xFEE00000U, 0x32, &pa, &pd) == 0 &&
                msi_set_bdf == VF1);
    /* VM2's two functions taken (2:0.0, VF 1): VF 0 refused, nothing more lent */
    TEST_ASSERT(vm_arch_dev_assign(m, VF0) == VM_DEV_EBUSY && lent == 1 && iommu_held == held + 1);
    /* deassigned: given back, its RID released */
    TEST_ASSERT(vm_arch_dev_deassign(m, VF1) == 0 && lent == 0 && lend_vf == &pci_pdevs[10] &&
                iommu_held == held && iommu_last == VF1);
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 9, 0) << 8, 0, &rc);
    TEST_ASSERT(rc != 0);
    /* VM2's destroy gives the VF back; 2:0.0 stays for the quiesce */
    TEST_ASSERT(vm_arch_dev_assign(m, VF0) == 0 && lent == 1 && lend_vf == &pci_pdevs[9]);
    x86_vm_pt_release(m);
    TEST_ASSERT(lent == 0 && lend_vf == &pci_pdevs[9] && iommu_held == held && iommu_last == VF0);
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 9, 0) << 8, 0, &rc);
    TEST_ASSERT(rc != 0);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 8, 0) << 8, 0, &rc) == 0x11e81234U && rc == 0 &&
                read_bdf == PCI_BDF(2, 0, 0));
    /* nothing lent: the release gives nothing back */
    lend_vf = NULL;
    x86_vm_pt_release(m);
    TEST_ASSERT(lend_vf == NULL && iommu_held == held);
}

/* VM2, its 2:0.0 given back, is lent both VFs of PF (test_lend's), which
 * it would see at 0:9.0: the second goes to the next slot it has free,
 * 0:a.0, as arm64's guest_bdf does -- its own configuration space and MSI
 * remapping there, its slot free again at deassign, both given back at
 * the destroy. Past a taken slot the watchdog's (0:1e.0) and the host
 * bridge's (0:0.0) are skipped, wrapping at 32. */
static void test_two_vfs(void)
{
    struct vm *m = &vm[2];
    int held, rc;
    u64 pa;
    u32 pd;

    TEST_ASSERT(vm_arch_dev_deassign(m, PCI_BDF(2, 0, 0)) == 0);
    held = iommu_held;
    TEST_ASSERT(vm_arch_dev_assign(m, VF1) == 0 && vm_arch_dev_assign(m, VF0) == 0 && lent == 2 &&
                iommu_held == held + 2);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 9, 0) << 8, 0, &rc) == 0x11e81234U && rc == 0 &&
                read_bdf == VF1);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 10, 0) << 8, 0, &rc) == 0x11e81234U && rc == 0 &&
                read_bdf == VF0);
    read_bdf = 0;
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 10, 2) << 8, 0, &rc);
    TEST_ASSERT(rc != 0 && read_bdf == 0);
    /* each one's MSIs: its own RID's remapping entries */
    TEST_ASSERT(vm_arch_msi_bind(m, PCI_BDF(0, 10, 0), 0, 9, 0xFEE00000U, 0x33, &pa, &pd) == 0 &&
                msi_set_bdf == VF0);
    TEST_ASSERT(vm_arch_msi_bind(m, PCI_BDF(0, 9, 0), 0, 8, 0xFEE00000U, 0x34, &pa, &pd) == 0 &&
                msi_set_bdf == VF1);
    vm_arch_msi_unbind(PCI_BDF(0, 10, 0), 0, 9);
    TEST_ASSERT(msi_clear_bdf == VF0);
    /* VF 1 given back: 0:9.0 is free, VF 0 stays at 0:a.0; VF 1 lent
     * again is seen at its own slot */
    TEST_ASSERT(vm_arch_dev_deassign(m, VF1) == 0 && lent == 1);
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 9, 0) << 8, 0, &rc);
    TEST_ASSERT(rc != 0);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 10, 0) << 8, 0, &rc) == 0x11e81234U && read_bdf == VF0);
    TEST_ASSERT(vm_arch_dev_assign(m, VF1) == 0 && lent == 2);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 9, 0) << 8, 0, &rc) == 0x11e81234U && read_bdf == VF1);
    /* the destroy gives both back */
    x86_vm_pt_release(m);
    TEST_ASSERT(lent == 0 && iommu_held == held);
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 10, 0) << 8, 0, &rc);
    TEST_ASSERT(rc != 0);
    /* behind root port 0:1d.0: the second past the watchdog's slot, 0:1f.0;
     * behind 0:1f.0: past slot 0, the host bridge's, to 0:1.0 */
    pci_pdevs[11] = port(PCI_BDF(0, 29, 0), 5);
    pci_pdevs[12] = vf_rec(PCI_BDF(5, 16, 0), 0xFEB10000U);
    pci_pdevs[13] = vf_rec(PCI_BDF(5, 16, 2), 0xFEB14000U);
    pci_pdevs[14] = port(PCI_BDF(0, 31, 0), 6);
    pci_pdevs[15] = vf_rec(PCI_BDF(6, 16, 0), 0xFEB20000U);
    pci_pdevs[16] = vf_rec(PCI_BDF(6, 16, 2), 0xFEB24000U);
    pci_n_pdevs = 17;
    TEST_ASSERT(vm_arch_dev_assign(m, PCI_BDF(5, 16, 0)) == 0 && vm_arch_dev_assign(m, PCI_BDF(5, 16, 2)) == 0);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 29, 0) << 8, 0, &rc) == 0x11e81234U &&
                read_bdf == PCI_BDF(5, 16, 0));
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 31, 0) << 8, 0, &rc) == 0x11e81234U &&
                read_bdf == PCI_BDF(5, 16, 2));
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 30, 0) << 8, 0, &rc) == 0x25ab8086U && rc == 0);
    x86_vm_pt_release(m);
    TEST_ASSERT(vm_arch_dev_assign(m, PCI_BDF(6, 16, 0)) == 0 && vm_arch_dev_assign(m, PCI_BDF(6, 16, 2)) == 0);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 31, 0) << 8, 0, &rc) == 0x11e81234U &&
                read_bdf == PCI_BDF(6, 16, 0));
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 1, 0) << 8, 0, &rc) == 0x11e81234U &&
                read_bdf == PCI_BDF(6, 16, 2));
    read_bdf = 0;
    (void)cfg(0x80000000U | (u32)PCI_BDF(0, 0, 0) << 8, 0, &rc);
    TEST_ASSERT(rc != 0 && read_bdf == 0);
    x86_vm_pt_release(m);
    TEST_ASSERT(lent == 0 && iommu_held == held);
}

/* The reverse order: a function assigned after a VF was moved to the slot
 * it would be seen at (root port 0:a.0's) is refused, not hidden behind
 * the VF; once the VF is given back it is seen there. */
static void test_vf_moved_first(void)
{
    struct vm *m = &vm[2];
    const int held = iommu_held;
    int rc;

    pci_pdevs[17] = port(PCI_BDF(0, 10, 0), 7);
    pci_pdevs[18] = edu(PCI_BDF(7, 0, 0), 0xFE500000U);
    pci_n_pdevs = 19;
    TEST_ASSERT(vm_arch_dev_assign(m, VF1) == 0 && vm_arch_dev_assign(m, VF0) == 0 &&
                vm_arch_dev_deassign(m, VF1) == 0 && lent == 1);
    TEST_ASSERT(vm_arch_dev_assign(m, PCI_BDF(7, 0, 0)) == VM_DEV_EBUSY && iommu_held == held + 1);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 10, 0) << 8, 0, &rc) == 0x11e81234U && rc == 0 &&
                read_bdf == VF0);
    TEST_ASSERT(vm_arch_dev_deassign(m, VF0) == 0 && vm_arch_dev_assign(m, PCI_BDF(7, 0, 0)) == 0);
    TEST_ASSERT(cfg(0x80000000U | (u32)PCI_BDF(0, 10, 0) << 8, 0, &rc) == 0x11e81234U && rc == 0 &&
                read_bdf == PCI_BDF(7, 0, 0));
    TEST_ASSERT(vm_arch_dev_deassign(m, PCI_BDF(7, 0, 0)) == 0 && lent == 0 && iommu_held == held);
}

int main(void)
{
    struct vm *m = &vm[2];
    u64 pa;
    u32 pd;
    int rc;

    m->id = 2;
    m->config = &vm_configs[2];
    vm_arch_devices_init();
    TEST_ASSERT(cfg_fn != NULL);
    /* two root ports that are functions of one device (0:8.0, 0:8.1), a
     * root port in the watchdog's slot (0:1e.0); an edu below each */
    pci_pdevs[0] = port(PCI_BDF(0, 8, 0), 1);
    pci_pdevs[1] = port(PCI_BDF(0, 8, 1), 2);
    pci_pdevs[2] = port(PCI_BDF(0, 30, 0), 3);
    pci_pdevs[3] = edu(PCI_BDF(1, 0, 0), 0xFE800000U);
    pci_pdevs[4] = edu(PCI_BDF(2, 0, 0), 0xFE900000U);
    pci_pdevs[5] = edu(PCI_BDF(3, 0, 0), 0xFEA00000U);
    pci_pdevs[6] = port(PCI_BDF(0, 9, 0), 4);
    pci_pdevs[7] = edu(PF, 0xFE600000U);
    pci_pdevs[8] = edu(AT_VF0, 0xFE700000U);
    pci_n_pdevs = 9;

    /* 1:0.0 is seen at 0:8.0; 2:0.0 would be seen there too: refused */
    TEST_ASSERT(vm_arch_dev_assign(m, PCI_BDF(1, 0, 0)) == 0);
    TEST_ASSERT(vm_arch_dev_assign(m, PCI_BDF(2, 0, 0)) == VM_DEV_EBUSY);
    /* in the watchdog's slot cfg_port answers first: refused */
    TEST_ASSERT(vm_arch_dev_assign(m, PCI_BDF(3, 0, 0)) == VM_DEV_EBUSY);

    /* configuration space answers at 0:8.0, for 1:0.0; not at 1:0.0 */
    TEST_ASSERT(cfg(0x80000000U | PCI_BDF(0, 8, 0) << 8, 0, &rc) == 0x11e81234U && rc == 0 &&
                read_bdf == PCI_BDF(1, 0, 0));
    read_bdf = 0;
    (void)cfg(0x80000000U | PCI_BDF(1, 0, 0) << 8, 0, &rc);
    TEST_ASSERT(rc != 0 && read_bdf == 0);
    /* the watchdog keeps 0:1e.0 */
    TEST_ASSERT(cfg(0x80000000U | PCI_BDF(0, 30, 0) << 8, 0, &rc) == 0x25ab8086U && rc == 0);

    /* MSI at 0:8.0: the remapping entry is 1:0.0's, set and cleared */
    TEST_ASSERT(vm_arch_msi_bind(m, PCI_BDF(0, 8, 0), 0, 5, 0xFEE00000U, 0x30, &pa, &pd) == 0 &&
                msi_set_bdf == PCI_BDF(1, 0, 0));
    vm_arch_msi_unbind(PCI_BDF(0, 8, 0), 0, 5);
    TEST_ASSERT(msi_clear_bdf == PCI_BDF(1, 0, 0));
    /* the host BDF is not where m sees it: nothing to bind */
    msi_set_bdf = 0;
    TEST_ASSERT(vm_arch_msi_bind(m, PCI_BDF(1, 0, 0), 0, 6, 0xFEE00000U, 0x31, &pa, &pd) != 0 &&
                msi_set_bdf == 0);

    /* given back: 2:0.0 may be seen at 0:8.0 now */
    TEST_ASSERT(vm_arch_dev_deassign(m, PCI_BDF(1, 0, 0)) == 0);
    TEST_ASSERT(vm_arch_dev_assign(m, PCI_BDF(2, 0, 0)) == 0);

    test_ecam();
    test_lend();
    test_two_vfs();
    test_vf_moved_first();
    printf("vm_x86_pt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
