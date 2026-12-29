/* SPDX-License-Identifier: BSD-3-Clause */
/* the passthrough interrupt table (see ptdev.h). */
#include <ptdev.h>
#include <virq.h>
#include <irq_owner.h>
#include <spinlock.h>
#include <percpu.h>
#include <sched.h>
#include <vm.h>
#include <vm_config.h>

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

/* per physical line, under ptdev_lock: the VM it was last released from
 * while that VM may hold a hardware-linked copy (vm id + 1; 0: none), and
 * the pt_gen of that release, which each of its vCPUs must have seen
 * before another VM gets the line (drained). */
static u8  drain_vm[IRQ_OWNER_MAX];
static u32 drain_gen[IRQ_OWNER_MAX];

/* Under ptdev_lock: may `phys` go to `to`? Back to the VM it came from,
 * always: an old copy there only ends that VM's own interrupt early. Else
 * each vCPU of the old owner has checked since (pt_seen), or holds
 * nothing it could act on: OFF and out of its guest (not `leaving`, read
 * after the state: vm_guest_stop writes it first), or ON_PENDING (its next
 * load starts with an empty list), or not its pCPU's current vCPU (it
 * checks at its next load, before its guest runs, and EL2 acts on its saved
 * list only for a line still bound: vgicd_spi_hw) -- what an arch promises
 * by returning true from vm_arch_ptdev_unbind. The fence pairs with that load's
 * (arm64: vgic_restore's): the release's pt_gen update happens before
 * this fence through ptdev_lock, so a load whose fence comes later in the
 * SC order reads it. Only a check: the record stays until another VM's
 * bind has succeeded (ptdev_assign), so a refused assign gives no one the
 * line early. Once true for a record it stays true (pt_seen only moves
 * on, a vCPU switched out checks at its load, one stopped starts again
 * only after its VM's reset). */
static bool drained(const struct vm *to, u32 phys)
{
    if (drain_vm[phys] == 0U || drain_vm[phys] == to->id + 1U)
        return true;

    struct vm *old = &vm[drain_vm[phys] - 1U];

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++) {
        struct vcpu *v = &old->vcpu[i];
        enum vcpu_state st = __atomic_load_n(&v->state, __ATOMIC_ACQUIRE);

        if ((st == VCPU_OFF && __atomic_load_n(&v->leaving, __ATOMIC_ACQUIRE) == 0U) ||
            st == VCPU_ON_PENDING ||
            __atomic_load_n(&percpu[old->config->vcpu_pcpu[i]].cur_vcpu,
                            __ATOMIC_ACQUIRE) != v ||
            (s32)(__atomic_load_n(&v->pt_seen, __ATOMIC_ACQUIRE) - drain_gen[phys]) >= 0)
            continue;
        return false;
    }
    return true;
}

/* the MSI bindings; the index is the slot k. */
struct ptdev_msi {
    struct vm *vm;      /* NULL: free slot */
    u16  bdf;           /* also the guest's DeviceID (arm64: guest BDF = host BDF) */
    u32  idx;
    u64  addr;
    u32  data;
};
static struct ptdev_msi msi[PTDEV_MSI_MAX];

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
        if (!drained(m, phys))          /* a free line: phys < IRQ_OWNER_MAX */
            rc = PTDEV_EBUSY;
        else if (virq_claim(m, virt, VIRQ_SRC_PTDEV, level) == 0) {
            if (vm_arch_ptdev_bind(m, phys, virt, level) == 0) {
                *slot = (struct ptdev){ m, phys, virt, level, false };
                drain_vm[phys] = 0U;    /* m's own release writes the next */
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

/* Both releases under ptdev_lock: the owner table has no lock of its own
 * and assign claims under this one. A racing ptdev_irq then either misses
 * the entry or drives a line PTDEV no longer owns (refused, never
 * re-claimed: see virq_pulse). An active source is NOT let go: the arch
 * quiesces it (unbind), as ACRN masks the pin when it removes a mapping.
 * `unbound`: the caller already quiesced it. `gone`: its VM no longer
 * runs and its vCPUs go OFF before anyone else may bind (ptdev_release_vm),
 * so nobody waits for them. */
static void drop(struct ptdev *p, bool unbound, bool gone)
{
    if (!unbound && vm_arch_ptdev_unbind(p->vm, p->phys, p->virt) && !gone) {
        drain_vm[p->phys] = (u8)(p->vm->id + 1U);
        /* after the unbind: a vCPU that reads this count reads the line
         * unbound too */
        drain_gen[p->phys] = __atomic_add_fetch(&p->vm->pt_gen, 1U, __ATOMIC_RELEASE);
    }
    (void)virq_release(p->vm, p->virt, VIRQ_SRC_PTDEV);
    (void)irq_owner_release(p->phys, owner_kind(p->vm), (u8)p->vm->id);
    *p = (struct ptdev){ 0 };
}

int ptdev_release(struct vm *m, u32 phys)
{
    int rc = -1;

    spin_lock(&ptdev_lock);
    struct ptdev *p = find_phys(phys);
    if (p != NULL && p->vm == m) {
        drop(p, false, false);
        rc = 0;
    }
    spin_unlock(&ptdev_lock);
    return rc;
}

bool ptdev_bound(const struct vm *m, u32 phys)
{
    const struct ptdev *p;
    bool rc;

    spin_lock(&ptdev_lock);
    p = phys != 0U ? find_phys(phys) : NULL;
    rc = p != NULL && p->vm == m;
    spin_unlock(&ptdev_lock);
    return rc;
}

/* Under ptdev_lock: slot k back to free, its remapping entry cleared. */
static void msi_drop(u32 k)
{
    vm_arch_msi_unbind(msi[k].bdf, msi[k].idx, k);
    msi[k] = (struct ptdev_msi){ 0 };
}

/* Every MSI binding of `m` (of `bdf` only, unless `all`). */
static void msi_drop_vm(const struct vm *m, bool all, u16 bdf)
{
    for (u32 k = 0; k < PTDEV_MSI_MAX; k++)
        if (msi[k].vm == m && (all || msi[k].bdf == bdf))
            msi_drop(k);
}

void ptdev_release_vm(struct vm *m)
{
    spin_lock(&ptdev_lock);
    for (u32 i = 0; i < PTDEV_MAX; i++)
        if (table[i].vm == m)
            drop(&table[i], false, true);
    for (u32 i = 0; i < IRQ_OWNER_MAX; i++)     /* nor for the lines it released before */
        if (drain_vm[i] == m->id + 1U)
            drain_vm[i] = 0U;
    msi_drop_vm(m, true, 0);
    spin_unlock(&ptdev_lock);
}

/* The old guest's EOI never comes, so a held source would stay masked
 * (x86) or active (arm64 HW=1, its list register gone with the reset):
 * quiesce it, lower its line, and set it up again for the next guest.
 * On arm64 a source still asserted fires as soon as it is bound again and
 * waits in spi_pend of a vCPU not yet started: the first load keeps it
 * (vgic_init leaves the pending sets alone), and the guest takes it once it
 * enables the SPI. x86 is safe:
 * vioapic_reset masks the pin, and the guest's unmask re-arms the host's. */
void ptdev_reset_vm(struct vm *m)
{
    spin_lock(&ptdev_lock);
    for (u32 i = 0; i < PTDEV_MAX; i++) {
        struct ptdev *p = &table[i];

        if (p->vm != m)
            continue;
        (void)vm_arch_ptdev_unbind(m, p->phys, p->virt);    /* its vCPUs are off */
        if (p->level)
            (void)virq_set_level(m, p->virt, VIRQ_SRC_PTDEV, false);
        p->active = false;
        if (vm_arch_ptdev_bind(m, p->phys, p->virt, p->level) != 0)
            drop(p, true, true);
    }
    /* the next guest starts with MSI off (the shadows were reset,
     * vm_arch_dev_quiesce): nothing of the old bindings is kept. */
    msi_drop_vm(m, true, 0);
    spin_unlock(&ptdev_lock);
}

void ptdev_settle(u32 phys)
{
    struct vm *old = NULL;
    u32 gen = 0U;

    spin_lock(&ptdev_lock);
    if (phys < IRQ_OWNER_MAX && drain_vm[phys] != 0U) {
        old = &vm[drain_vm[phys] - 1U];
        gen = drain_gen[phys];
    }
    spin_unlock(&ptdev_lock);
    if (old != NULL)
        vm_arch_ptdev_settle(old, gen);
}

static void pt_raise(const struct ptdev *e)
{
    if (!e->level) {
        (void)virq_pulse(e->vm, e->virt, VIRQ_SRC_PTDEV);
        return;
    }
    /* Low, then high. With a hardware EOI link (arm64 HW=1) the guest's
     * deactivation frees the source and EL2 never sees an EOI: arriving
     * again proves the last one was taken. A source masked until EOI
     * (x86 IOAPIC) cannot arrive again first, so the low is a no-op. */
    (void)virq_set_level(e->vm, e->virt, VIRQ_SRC_PTDEV, false);
    (void)virq_set_level(e->vm, e->virt, VIRQ_SRC_PTDEV, true);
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
    /* Dropped while its VM is torn down (vm.h, irq_shut); a level source
     * stays held, active, until ptdev_reset_vm or the release. */
    spin_lock(&e.vm->irq_lock);
    if (!e.vm->irq_shut)
        pt_raise(&e);
    spin_unlock(&e.vm->irq_lock);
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

/* What vm_arch_msi_settle returned, without ptdev_lock; m's irq_lock may be
 * held, or the vPCI's vdev_lock (spinlock.h). */
static void msi_wake(struct vm *m, u32 vcpus)
{
    for (; vcpus != 0U; vcpus &= vcpus - 1U)
        sched_wake(&m->vcpu[__builtin_ctz(vcpus)]);
}

int ptdev_msi_set(struct vm *m, u16 bdf, u32 idx, u64 addr, u32 data, u64 *paddr, u32 *pdata)
{
    u32 k = PTDEV_MSI_MAX, free_k = PTDEV_MSI_MAX, wake = 0U;
    int rc = -1;

    spin_lock(&ptdev_lock);
    for (u32 i = 0; i < PTDEV_MSI_MAX; i++) {
        if (msi[i].vm == m && msi[i].bdf == bdf && msi[i].idx == idx)
            k = i;
        else if (msi[i].vm == NULL && free_k == PTDEV_MSI_MAX)
            free_k = i;
    }
    bool fresh = k == PTDEV_MSI_MAX;

    if (fresh)
        k = free_k;
    if (k < PTDEV_MSI_MAX) {
        if (vm_arch_msi_bind(m, bdf, idx, k, addr, data, paddr, pdata) == 0) {
            msi[k] = (struct ptdev_msi){ m, bdf, idx, addr, data };
            rc = fresh ? 1 : 0;
            wake = vm_arch_msi_settle(m, 0ULL);
        } else if (!fresh) {
            msi_drop(k);    /* the old message is not what the guest wants now */
        }
    }
    spin_unlock(&ptdev_lock);
    msi_wake(m, wake);
    return rc;
}

void ptdev_msi_clear(struct vm *m, u16 bdf, u32 idx)
{
    spin_lock(&ptdev_lock);
    for (u32 k = 0; k < PTDEV_MSI_MAX; k++)
        if (msi[k].vm == m && msi[k].bdf == bdf && msi[k].idx == idx)
            msi_drop(k);
    spin_unlock(&ptdev_lock);
}

void ptdev_msi_release_dev(struct vm *m, u16 bdf)
{
    spin_lock(&ptdev_lock);
    msi_drop_vm(m, false, bdf);
    spin_unlock(&ptdev_lock);
}

/* the same bind with the same message, so the arch moves the
 * physical target (a slot in use is never refused: see vm_arch_msi_bind).
 * Under the lock, so it sees only live slots: an unbind before it is not
 * re-mapped, a rebind after it finds the moved target. */
void ptdev_msi_retarget(struct vm *m)
{
    u64 pa;
    u32 pd, wake;

    spin_lock(&ptdev_lock);
    for (u32 k = 0; k < PTDEV_MSI_MAX; k++)
        if (msi[k].vm == m)
            (void)vm_arch_msi_bind(m, msi[k].bdf, msi[k].idx, k, msi[k].addr, msi[k].data,
                                   &pa, &pd);
    wake = vm_arch_msi_settle(m, 0ULL);
    spin_unlock(&ptdev_lock);
    msi_wake(m, wake);
}

void ptdev_msi_unhold(struct vm *m)
{
    spin_lock(&ptdev_lock);
    (void)vm_arch_msi_settle(m, 0ULL);      /* those still held were woken for when they were */
    spin_unlock(&ptdev_lock);
}

/* Edge: nothing waits for the guest's EOI, so no ptdev_eoi half. A message
 * copied just before a rebind is delivered once more, as one already in
 * flight in the hardware would be. */
bool ptdev_msi_irq(u32 k)
{
    struct ptdev_msi e = { 0 };
    u32 wake = 0U;

    if (k >= PTDEV_MSI_MAX)
        return false;
    spin_lock(&ptdev_lock);
    e = msi[k];
    if (e.vm != NULL)
        wake = vm_arch_msi_settle(e.vm, 1ULL << k);
    spin_unlock(&ptdev_lock);
    if (e.vm == NULL)
        return false;
    spin_lock(&e.vm->irq_lock);         /* not while its VM is torn down (vm.h) */
    if (!e.vm->irq_shut) {
        (void)vm_arch_inject_msi(e.vm, e.addr, e.data, e.bdf);  /* refused: the guest's own tables */
        msi_wake(e.vm, wake);
    }
    spin_unlock(&e.vm->irq_lock);
    return true;
}
