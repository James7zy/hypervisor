/* SPDX-License-Identifier: BSD-3-Clause */
/* HV-019/common: the passthrough interrupt table (see ptdev.h). */
#include <ptdev.h>
#include <virq.h>
#include <irq_owner.h>
#include <spinlock.h>
#include <vm.h>

struct ptdev {
    struct vm *vm;      /* NULL: free slot */
    u32  phys;
    u32  virt;
    bool level;
    bool active;        /* level: delivered, physical source held until EOI */
};

/* ponytail: 16 bindings, linear scan. Enough for the first passthrough
 * devices on QEMU and RK3588; index by physical number when a board needs
 * more or the scan shows up in the interrupt path. */
static struct ptdev table[PTDEV_MAX];
static struct spinlock ptdev_lock = SPINLOCK_INIT;

static struct ptdev *find_phys(u32 phys)
{
    for (u32 i = 0; i < PTDEV_MAX; i++)
        if (table[i].vm != NULL && table[i].phys == phys)
            return &table[i];
    return NULL;
}

static u8 owner_kind(const struct vm *m)
{
    return vm_is_service(m) ? IRQ_OWNER_SERVICE : IRQ_OWNER_USER_VM;
}

int ptdev_assign(struct vm *m, u32 phys, u32 virt, bool level)
{
    struct ptdev *slot = NULL;
    int rc = -1;

    spin_lock(&ptdev_lock);
    for (u32 i = 0; i < PTDEV_MAX && slot == NULL; i++)
        if (table[i].vm == NULL)
            slot = &table[i];
    /* Undo exactly what this call claimed: the line may be another
     * binding's (virq_claim refused it), so only release it after our own
     * claim succeeded. */
    if (slot != NULL &&
        irq_owner_claim(phys, owner_kind(m), (u8)m->id) == 0) {
        if (virq_claim(m, virt, VIRQ_SRC_PTDEV, level) == 0) {
            if (vm_arch_ptdev_bind(m, phys, virt, level) == 0) {
                *slot = (struct ptdev){ m, phys, virt, level, false };
                rc = 0;
            } else {
                (void)virq_release(m, virt, VIRQ_SRC_PTDEV);
            }
        }
        if (rc != 0)
            (void)irq_owner_release(phys, owner_kind(m), (u8)m->id);
    }
    spin_unlock(&ptdev_lock);
    return rc;
}

int ptdev_release(struct vm *m, u32 phys)
{
    int rc = -1;

    /* Both releases under ptdev_lock: the owner table has no lock of its own
     * and assign claims under this one. A racing ptdev_irq then either misses
     * the entry or drives a line PTDEV no longer owns (refused, never
     * re-claimed: see virq_pulse). An active source is NOT let go: the arch
     * quiesces it (unbind), as ACRN masks the pin when it removes a mapping. */
    spin_lock(&ptdev_lock);
    struct ptdev *p = find_phys(phys);
    if (p != NULL && p->vm == m) {
        vm_arch_ptdev_unbind(m, p->phys, p->virt);
        (void)virq_release(m, p->virt, VIRQ_SRC_PTDEV);
        (void)irq_owner_release(p->phys, owner_kind(m), (u8)m->id);
        *p = (struct ptdev){ 0 };
        rc = 0;
    }
    spin_unlock(&ptdev_lock);
    return rc;
}

bool ptdev_irq(u32 phys)
{
    struct ptdev e = { 0 };

    spin_lock(&ptdev_lock);
    struct ptdev *p = find_phys(phys);
    if (p != NULL) {
        if (p->level)
            p->active = true;
        e = *p;
    }
    spin_unlock(&ptdev_lock);
    if (e.vm == NULL)
        return false;
    if (!e.level) {
        (void)virq_pulse(e.vm, e.virt, VIRQ_SRC_PTDEV);
        return true;
    }
    /* Low, then high. With a hardware EOI link (arm64 HW=1) the guest's
     * deactivation frees the source and EL2 never sees an EOI: arriving
     * again proves the last one was taken. A source masked until EOI
     * (x86 IOAPIC) cannot arrive again first, so the low is a no-op. */
    (void)virq_set_level(e.vm, e.virt, VIRQ_SRC_PTDEV, false);
    (void)virq_set_level(e.vm, e.virt, VIRQ_SRC_PTDEV, true);
    return true;
}

void ptdev_eoi(struct vm *m, u32 virt)
{
    u32 phys = 0;
    bool held = false;

    spin_lock(&ptdev_lock);
    for (u32 i = 0; i < PTDEV_MAX; i++)
        if (table[i].vm == m && table[i].virt == virt) {
            held = table[i].active;
            table[i].active = false;
            phys = table[i].phys;
            break;
        }
    /* Under the lock (ptdev -> arch, as bind / unbind): a release racing
     * this EOI must not see its quiesced source re-enabled afterwards. */
    if (held)
        vm_arch_ptdev_eoi(m, phys);
    spin_unlock(&ptdev_lock);
}
