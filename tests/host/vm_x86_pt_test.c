/* SPDX-License-Identifier: BSD-3-Clause */
/* vm_x86.c's passthrough view, host-side: where a DM-launched VM sees a
 * function behind a root port (and what it may not be seen over), the
 * configuration window answering at that BDF, and its MSI remapping
 * entries keyed by the host BDF, set and cleared. The PCI checks are the
 * real ones (x86 and common pci.c); the vdev, IOMMU and bus are stubs. */
#include <stdarg.h>
#include "host_test.h"
#include <vm.h>
#include <vm_config.h>
#include <mmio.h>
#include <pci.h>
#include <iommu.h>
#include <ptdev.h>
#include <cpu.h>
#include "../../hypervisor/arch/x86/common/vendor.h"
#include "../../hypervisor/arch/x86/common/vintr.h"
#include "../../hypervisor/arch/x86/common/ioapic.h"
#include "../../hypervisor/arch/x86/common/x86.h"
#include "../../hypervisor/arch/x86/guest/x86_boot.h"

int tests_run;
int tests_failed;

/* VM2: post-launched, with the watchdog (cfg_port answers 0:1e.0) */
const struct vm_config vm_configs[NR_VMS] = {
    [2] = { .load_order = VM_LOAD_POST_LAUNCHED, .vwdt_base = 0xFEBFF000U },
};
struct vm vm[NR_VMS];
const char x86_virt_name[] = "SVM";
u8 x86_apic_id[1];

int printk(const char *fmt, ...) { (void)fmt; return 0; }
u64 cpu_arch_timer_freq(void) { return 0; }
void *cpu_arch_map_ram(uintptr_t pa, size_t len) { (void)pa; (void)len; return NULL; }
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }
void vm_guest_stop(struct vm *m, u32 event) { (void)m; (void)event; }
int x86_boot_build(u8 *ram, const struct x86_boot_cfg *c) { (void)ram; (void)c; return -1; }
int x86_ioapic_mmio(struct mmio_access *a, void *ctx) { (void)a; (void)ctx; return -1; }
int x86_ioapic_route(u32 gsi, u8 apic_id) { (void)gsi; (void)apic_id; return -1; }
void x86_ioapic_mask(u32 gsi, bool masked) { (void)gsi; (void)masked; }
int x86_msi_pcpu(struct vm *m, u64 addr, u32 data) { (void)m; (void)addr; (void)data; return 0; }
int ptdev_assign(struct vm *m, u32 phys, u32 virt, bool level)
{ (void)m; (void)phys; (void)virt; (void)level; return -1; }
void ptdev_release_vm(struct vm *m) { (void)m; }
bool iommu_arch_present(void) { return true; }
int iommu_assign(struct vm *m, u32 dev) { (void)m; (void)dev; return 0; }
int iommu_release(struct vm *m, u32 dev) { (void)m; (void)dev; return 0; }
void iommu_vm_release(struct vm *m) { (void)m; }
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t handler, void *ctx)
{ (void)m; (void)base; (void)len; (void)handler; (void)ctx; return 0; }
u32 vwdt_cfg_read(struct vm *m, u32 off, u32 size) { (void)m; (void)off; (void)size; return 0x25ab8086U; }
void vwdt_cfg_write(struct vm *m, u32 off, u32 size, u32 val) { (void)m; (void)off; (void)size; (void)val; }

/* VM2's 0xCF8 handler, as vm_arch_devices_init registers it */
static mmio_handler_t cfg_fn;
int pio_bus_register(struct vm *m, u64 port, u64 len, mmio_handler_t handler, void *ctx)
{
    (void)len; (void)ctx;
    if (m == &vm[2] && port == 0xCF8U)
        cfg_fn = handler;
    return 0;
}

/* the vdev layer: whose configuration space a read reached */
static u16 read_bdf;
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
    (void)off; (void)size;
    read_bdf = v->p->bdf;
    return 0x11e81234U;
}
void pci_vdev_write(struct pci_vdev *v, u32 off, u32 size, u32 val) { (void)v; (void)off; (void)size; (void)val; }
/* no VFs */
const struct pci_pdev *pci_vdev_vf(const struct pci_vdev *v, u16 vbdf) { (void)v; (void)vbdf; return NULL; }
u32 pci_vdev_vf_read(const struct pci_pdev *vf, u32 off, u32 size) { (void)vf; (void)off; (void)size; return 0U; }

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
    pci_n_pdevs = 6;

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

    printf("vm_x86_pt %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
