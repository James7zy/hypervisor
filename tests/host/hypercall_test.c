/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: generic hypercall dispatch and the derived per-VM state it
 * shares with the EL2 shell's vm_list. Linked against the real hypercall.c and
 * vm.c with no hardware: a caller is a struct vm pointer, which is the point --
 * a guest cannot name itself in an argument register (E2).
 */
#include <hypercall.h>
#include <io_req.h>
#include <irq_owner.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <sched.h>
#include <sbuf.h>
#include <trace.h>
#include <pci.h>
#include <mmio.h>
#include <pgpool.h>
#include <ptdev.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include "host_test.h"
#include "s2_table.h"
#include "npt.h"
#include "../../guest/hsm/hsm_hc.h"   /* the HSM's copy of the error codes */

int tests_run;
int tests_failed;

/* Three VMs: 0 is the Service VM (E3), 1 and 2 are ordinary guests. The
 * Service VM's RAM bounds what MEM_REGION may hand on. VM2 is
 * post-launched (ADR-0038): its RAM goes only inside a 1 MB window. */
const struct vm_config vm_configs[NR_VMS] = {
    /* ram_pa and VM1's page as vm_arch_gpa2hpa below and the real-table
     * cases translate them. */
    [0] = { .mem_base = 0x40000000ULL, .mem_size = 0x10000000ULL, .ram_pa = 0xC0000000ULL,
            .nr_vcpus = 2 },
    [1] = { .mem_base = 0x01000000ULL, .mem_size = 0x1000ULL, .ram_pa = 0x40200000ULL,
            .nr_vcpus = 2 },
    [2] = { .load_order = VM_LOAD_POST_LAUNCHED, .nr_vcpus = 2,
            .mem_base = 0x40000000ULL, .mem_size = 0x100000ULL },
};

static void author_vms(void)
{
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        /* As vm_init leaves every configured slot: created and started
         * (ADR-0037), so pause/resume/MEM_REGION apply. */
        vm[i] = (struct vm){ .id = i, .config = &vm_configs[i],
                             .lc = VM_LC_STARTED };
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            vm[i].vcpu[j].owner    = &vm[i];
            vm[i].vcpu[j].vcpu_idx = j;
            vm[i].vcpu[j].state    = VCPU_OFF;
        }
        /* As vm_init authors the boot vCPU; the sibling stays OFF until the
         * guest's own PSCI CPU_ON. */
        vm[i].vcpu[0].state = VCPU_RUNNABLE;
    }
    /* the Service VM owns the page registry base. */
    io_req_pages_init(NR_VMS);
    vm[0].io_req_base_ipa = 0x09100000ULL;
}

/* hypercall.c pauses/resumes through these two; sched.c cannot be linked here
 * (it would need a real pCPU's queue and arch hooks). The dispatch contract
 * under test is only which code comes back, so the flag flip -- the real
 * vm_pause/vm_resume -- is all this stands in for. */
int sched_vm_pause(struct vm *v) { return vm_pause(v); }
int sched_vm_resume(struct vm *v) { return vm_resume(v); }

/* the arch's device hooks answer what the case sets and record
 * what the generic layer passed; quiesce counts vm_reset's calls. */
static int dev_rc;
static struct vm *dev_vm;
static u64 dev_id;
static bool dev_assigned;
static unsigned n_dev_calls, n_quiesce;
int vm_arch_dev_assign(struct vm *m, u64 dev)
{
    n_dev_calls++; dev_vm = m; dev_id = dev; dev_assigned = true;
    return dev_rc;
}
int vm_arch_dev_deassign(struct vm *m, u64 dev)
{
    n_dev_calls++; dev_vm = m; dev_id = dev; dev_assigned = false;
    return dev_rc;
}
static unsigned n_intx_calls;
int vm_arch_dev_intx(struct vm *m, u64 dev)
{
    n_intx_calls++; dev_vm = m; dev_id = dev;
    return dev_rc;
}
/* what another pCPU does while a reset or destroy is under way: at
 * vm_arch_destroy, at each vCPU's vcpu_arch_destroy (its pending
 * interrupts cleared) and while the devices are quiesced (a function
 * reset, up to about 2 s on hardware) */
static void (*teardown_hook)(struct vm *m);
void vm_arch_dev_quiesce(struct vm *m)
{
    n_quiesce++;
    if (teardown_hook != NULL)
        teardown_hook(m);
}
void vm_arch_reset(struct vm *m) { (void)m; }
bool vm_arch_pmu_ok(void) { return true; }
/* the arch's TEE client registration (vm_set_affinity's tee): what it
 * answers to on, the last request, how many asked on. */
static int tee_rc;
static int tee_last = -1;       /* -1: not asked */
static unsigned n_tee_on;
int vm_arch_tee(struct vm *m, bool on)
{
    (void)m;
    tee_last = on;
    n_tee_on += on ? 1U : 0U;
    return on ? tee_rc : VM_LC_OK;
}

/* VM lifecycle: the arch hooks, and the scheduler's start (its queue
 * and kick are sched_test's). */
static unsigned n_vcpu_reset, n_start;
int vm_arch_create(struct vm *m) { (void)m; return 0; }
static int destroy_rc = VM_LC_ENOSYS;
int vm_arch_destroy(struct vm *m)
{
    if (teardown_hook != NULL)
        teardown_hook(m);
    return destroy_rc;
}
void iommu_vm_release(struct vm *m) { (void)m; }
/* read-only RAM and devices: which VM has a device, and what MEM_REGION
 * recorded. */
static const struct vm *iommu_owner, *ro_vm;
static u32 n_ro;
bool iommu_vm_owns(const struct vm *m) { return m == iommu_owner; }
void iommu_vm_ram_ro(const struct vm *m)
{
    ro_vm = m;
    n_ro++;
}
/* pt DMA: what MEM_REGION asked the IOMMU to follow, the last call. */
static char iommu_call;         /* 'm', 'u'; 0 none */
static u64 iommu_ipa, iommu_len;
void iommu_vm_map(struct vm *m, u64 gpa, u64 len)
{
    (void)m;
    iommu_call = 'm';
    iommu_ipa = gpa;
    iommu_len = len;
}
void iommu_vm_unmap(struct vm *m, u64 gpa, u64 len)
{
    (void)m;
    iommu_call = 'u';
    iommu_ipa = gpa;
    iommu_len = len;
}
void vcpu_arch_destroy(struct vcpu *v)
{
    if (teardown_hook != NULL)
        teardown_hook(v->owner);
}
void vuart_reset(struct vm *m) { (void)m; }
void vwdt_reset(struct vm *m) { (void)m; }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg)
{
    (void)v;
    (void)cfg;
    n_vcpu_reset++;
}
int sched_vm_start(struct vm *v)
{
    n_start++;
    return vm_start(v);
}

/* the arch completion hook and the IO wake are arch/sched symbols.
 * This binary has no hardware; record the calls instead. */
static struct vcpu *completed_vcpu;
static u64 completed_value;
static struct vcpu *woken_vcpu;

void vcpu_arch_io_complete(struct vcpu *v, u64 value)
{
    completed_vcpu = v;
    completed_value = value;
    v->io_wait.active = false;
}

void sched_wake_io(struct vcpu *v)
{
    woken_vcpu = v;
}

/* the arch Stage-2 hooks. Record what the generic layer asked for
 * and let the case choose the outcome; the real translation lives in arch. */
static int mem_region_rc;
static u32 mem_region_op;
static u64 mem_region_ipa, mem_region_pa, mem_region_len;
/* every arch call in order, so a case can see per-page maps and the
 * rollback, not just the last call. */
#define MEM_LOG_MAX 8
static struct { u32 op; u64 ipa, pa, len; } mem_log[MEM_LOG_MAX];
static u32 mem_log_n;
static u32 mem_fail_call;   /* 1-based arch call that fails with EBUSY; 0 = none */

static u32 mem_region_prot;

/* The real tables behind the arch hooks, for the cases where what they
 * refuse matters (a MAP over a mapping, an UNMAP of what is not wholly
 * mapped): arm64's s2_table.c as vm.c's vm_arch_mem_region drives it, or
 * x86's npt.c as svm.c's does -- without the TLBI, the table lock, the
 * firmware-carveout and APIC checks. MOCK keeps the recording stub. */
enum { MOCK, ARM_S2, X86_NPT };
static int tables;
static u64 tbl_mem[64 * 512] __attribute__((aligned(4096)));
static struct pg_pool tbl_pool;
static u64 *tbl_root[NR_VMS];

static int real_region(const struct vm *m, u32 op, u64 ipa, u64 pa, u64 len, u32 prot)
{
    u64 *root = tbl_root[m->id];
    bool flush = false;
    int rc;

    if (tables == ARM_S2) {
        u32 attr = op == HC_MEM_OP_UNMAP ? 0U : s2_attr_from_prot(prot);

        if (attr == S2_ATTR_INVALID)
            return VM_MEM_EINVAL;
        rc = op == HC_MEM_OP_MAP ? s2_map(root, &tbl_pool, ipa, pa, len, attr, &flush) :
             op == HC_MEM_OP_UNMAP ? s2_unmap(root, &tbl_pool, ipa, len, &flush) :
             s2_protect(root, &tbl_pool, ipa, len, attr, &flush);
        return rc == 0 ? 0 : rc == S2_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL;
    }
    u64 attr = op == HC_MEM_OP_UNMAP ? 0U : npt_attr_from_prot(&npt_fmt_svm, prot);

    if (attr == NPT_ATTR_INVALID)
        return VM_MEM_EINVAL;
    rc = op == HC_MEM_OP_MAP ? npt_map(&npt_fmt_svm, &tbl_pool, root, ipa, pa, len, attr, &flush) :
         op == HC_MEM_OP_UNMAP ? npt_unmap(&npt_fmt_svm, &tbl_pool, root, ipa, len, &flush) :
         npt_protect(&npt_fmt_svm, &tbl_pool, root, ipa, len, attr, &flush);
    return rc == 0 ? 0 : rc == NPT_ENOMEM ? VM_MEM_EBUSY : VM_MEM_EINVAL;
}

static int tbl_lookup(u32 id, u64 ipa, u64 *pa)
{
    return tables == ARM_S2 ? s2_lookup(tbl_root[id], ipa, pa) : npt_lookup(tbl_root[id], ipa, pa);
}

int vm_arch_mem_region(struct vm *m, u32 op, u64 ipa, u64 pa, u64 len,
                       u32 prot)
{
    mem_region_prot = prot;
    mem_region_op = op;
    mem_region_ipa = ipa;
    mem_region_pa = pa;
    mem_region_len = len;
    if (mem_log_n < MEM_LOG_MAX) {
        mem_log[mem_log_n].op = op;
        mem_log[mem_log_n].ipa = ipa;
        mem_log[mem_log_n].pa = pa;
        mem_log[mem_log_n].len = len;
    }
    mem_log_n++;
    if (tables != MOCK)
        return real_region(m, op, ipa, pa, len, prot);
    if (mem_fail_call != 0U && mem_log_n == mem_fail_call)
        return VM_MEM_EBUSY;
    return mem_region_rc;
}

/* GPAs at or past caller_ram_end are unmapped in the caller; with
 * gpa_scatter the caller's pages sit at descending PAs (non-contiguous). */
static u64 caller_ram_end = ~0ULL;
static bool gpa_scatter;

int vm_arch_gpa2hpa(struct vm *m, u64 gpa, u64 *pa)
{
    if (tables != MOCK && m != &vm[0])      /* the Service VM keeps its formula */
        return tbl_lookup(m->id, gpa, pa) == 0 ? 0 : VM_MEM_EINVAL;
    if (gpa >= caller_ram_end)
        return VM_MEM_EINVAL;
    *pa = gpa_scatter ? 0xA0000000ULL - (gpa - 0x40000000ULL)
                      : gpa | 0x80000000ULL;
    return 0;
}

/* another pCPU's lifecycle call, landing inside an IRQLINE or
 * INJECT_MSI after its checks */
static void (*race_hook)(struct vm *m);

/* INJECT_MSI's arch half, recording what it got. */
static u64 msi_args[3];
static int msi_rc;
static bool msi_live;
static u32 n_msi;

int vm_arch_inject_msi(struct vm *m, u64 addr, u64 data, u64 devid)
{
    n_msi++;
    if (race_hook != NULL)
        race_hook(m);
    msi_live = vm_any_vcpu_on(m);       /* the vITS it writes still has a guest */
    msi_args[0] = addr;
    msi_args[1] = data;
    msi_args[2] = devid;
    return msi_rc;
}

/* hypercall.c logs a failed MEM_REGION rollback. */
int printk(const char *fmt, ...)
{
    (void)fmt;
    return 0;
}

/* mirror arm64's shared-line range and record the
 * delivery the virq core asks for. */
static u32 injected_intid;

struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq)
{
    if (race_hook != NULL)
        race_hook(m);
    if (virq < 32U || virq > 1019U)
        return NULL;
    return &m->vcpu[0];
}

static bool raise_live;     /* the last raise found a vCPU of its VM on */

void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    (void)flags;
    injected_intid = virq;
    raise_live = vm_any_vcpu_on(v->owner);
}

/* the throttle's clock and window timer. A 1 MHz counter makes a
 * microsecond one count; the timer is never fired here (virq_test does). */
u64 cpu_arch_timer_freq(void) { return 1000000U; }
u64 cpu_arch_now(void) { return 0; }
struct percpu percpu[NR_CPUS];
struct percpu *x86_this_percpu = &percpu[0];
void hv_timer_add(struct hv_timer *t, u32 pcpu, u64 deadline)
{
    (void)t; (void)pcpu; (void)deadline;
}
void hv_timer_del(struct hv_timer *t) { (void)t; }

void vm_arch_ptdev_eoi(struct vm *m, u32 phys)
{
    (void)m; (void)phys;
}

int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)m; (void)phys; (void)virt; (void)level;
    return 0;
}

/* as arm64's: a released line may still be listed HW=1 in its VM */
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)phys; (void)virt;
    return true;
}

static u32 n_settle, settle_gen;
static struct vm *settle_vm;
void vm_arch_ptdev_settle(struct vm *m, u32 gen)
{
    n_settle++;
    settle_vm = m;
    settle_gen = gen;
}

/* no MSI is remapped here, unless a test asks (its slot recorded). */
static int msi_bind_rc = -1;
static u32 msi_bind_k;
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data,
                     u64 *paddr, u32 *pdata)
{
    (void)m; (void)bdf; (void)idx; (void)addr; (void)data; (void)paddr; (void)pdata;
    msi_bind_k = k;
    return msi_bind_rc;
}

void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k)
{
    (void)bdf; (void)idx; (void)k;
}
void sched_wake(struct vcpu *v) { (void)v; }
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }

/* Trace buffers (built as a debug build): the buffer registration's body is
 * sbuf_test's; here only what dispatch adds -- role, arguments, answer --
 * and the hypercall trace event. */
static struct vm *sbuf_vm;
static u64 sbuf_args[3];
static int sbuf_rc;

int sbuf_setup(struct vm *svm, u64 pcpu, u64 id, u64 gpa, u64 *prev)
{
    sbuf_vm = svm;
    sbuf_args[0] = pcpu;
    sbuf_args[1] = id;
    sbuf_args[2] = gpa;
    if (sbuf_rc == 0)
        *prev = HC_SBUF_STOPPED | 7U;
    return sbuf_rc;
}

static u32 traced_id;
static u64 traced_e, traced_f;

void trace_2l(u32 evid, u64 e, u64 f)
{
    traced_id = evid;
    traced_e = e;
    traced_f = f;
}

static void test_ids(void)
{
    /* Shipped call numbers keep their value (E6). The generic layer
     * sees only the number; arm64 puts it on the wire as 0x86000000 | nr. */
    TEST_ASSERT(HC_GUEST_DONE == 0x0001U);
    TEST_ASSERT(HC_VERSION == 0x0000U);
    TEST_ASSERT(HC_VM_QUERY == 0x0100U);
    TEST_ASSERT(HC_VM_PAUSE == 0x0101U);
    TEST_ASSERT(HC_VM_RESUME == 0x0102U);
    TEST_ASSERT(HC_VM_CREATE == 0x0103U && HC_VM_START == 0x0104U);
    TEST_ASSERT(HC_VM_RESET == 0x0105U && HC_VM_DESTROY == 0x0106U);
    TEST_ASSERT(HC_IO_REQ_PAGE == 0x0200U);
    TEST_ASSERT(HC_IO_REQ_DONE == 0x0201U);
    TEST_ASSERT(HC_MOD_IO == 2);
    TEST_ASSERT(HC_VM_MEM_REGION == 0x0300U);
    TEST_ASSERT(HC_VM_GPA2HPA == 0x0301U);
    TEST_ASSERT(HC_SETUP_SBUF == 0x0302U && HC_SBUF_STOPPED == 1ULL << 32 &&
                HC_SBUF_REGISTERED == 1ULL << 33);   /* ABI 1.15 */
    TEST_ASSERT(HC_MOD_MEM == 3);
    TEST_ASSERT(HC_IRQ_OWNER_QUERY == 0x0401U);
    TEST_ASSERT(HC_VM_IRQLINE == 0x0402U);
    TEST_ASSERT(HC_VM_INJECT_MSI == 0x0403U);
    TEST_ASSERT(HC_PTDEV_ASSIGN == 0x0404U);
    TEST_ASSERT(HC_PTDEV_RELEASE == 0x0405U);
    TEST_ASSERT(HC_VM_IRQ_THROTTLE == 0x0406U);
    TEST_ASSERT(HC_MOD_DEV == 5 && HC_DEV_ASSIGN == 0x0500U && HC_DEV_DEASSIGN == 0x0501U);
    TEST_ASSERT(HC_NR(HC_MOD_VM, 1) == 0x0101U);
    TEST_ASSERT(HC_EBUSY == -5);
}

static void test_derived_state(void)
{
    struct vm *guest = &vm[1];

    TEST_ASSERT(vm_is_service(&vm[0]));
    TEST_ASSERT(!vm_is_service(guest));
    TEST_ASSERT(vm_online_vcpus(guest) == 1);
    TEST_ASSERT(vm_any_vcpu_on(guest));

    guest->vcpu[1].state = VCPU_BLOCKED;   /* a blocked vCPU is still online */
    TEST_ASSERT(vm_online_vcpus(guest) == 2);
    TEST_ASSERT(vm_any_vcpu_on(&vm[2]));

    vm[2].vcpu[0].state = VCPU_OFF;
    TEST_ASSERT(vm_online_vcpus(&vm[2]) == 0);
    TEST_ASSERT(!vm_any_vcpu_on(&vm[2]));
}

static void test_version(void)
{
    u64 ret = 0xDEADBEEFULL;

    /* Any VM, no arguments used. */
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VERSION, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT(ret == 0x0001000FULL);   /* major<<16 | minor = 1.15 (HC_SBUF_REGISTERED) */
    /* the codes hsm_errno turns into errnos are these */
    TEST_ASSERT(HV_HSM_HC_EINVAL == HC_EINVAL && HV_HSM_HC_EPERM == HC_EPERM &&
                HV_HSM_HC_ENOSYS == HC_ENOSYS && HV_HSM_HC_ENODEV == HC_ENODEV &&
                HV_HSM_HC_EBUSY == HC_EBUSY && HV_HSM_HC_ENOSPC == HC_ENOSPC);
}

static void test_io_req_page(void)
{
    struct vm *service = &vm[0];
    struct vm *guest   = &vm[1];
    u64 ret;

    /* The IPA is in the Service VM's address space: base + id * 4 KB. */
    ret = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_PAGE, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT(ret == 0x09100000ULL);
    ret = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_PAGE, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT(ret == 0x09101000ULL);

    /* Only the Service VM may ask; a refused call writes nothing back. */
    ret = 0xDEADBEEFULL;
    TEST_ASSERT(hypercall_dispatch(guest, HC_IO_REQ_PAGE, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_EPERM);
    TEST_ASSERT(ret == 0xDEADBEEFULL);

    /* No such VM, and the vmid field's width bound. */
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_PAGE, (const u64[]){(u64)NR_VMS, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_PAGE, (const u64[]){0x1FFFFULL, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);

    /* A valid VM whose page was never registered: ENODEV, then restore. */
    io_req_pages_init(1);
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_PAGE, (const u64[]){1, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
    io_req_pages_init(NR_VMS);
}

static void test_io_req_done(void)
{
    struct vm *service = &vm[0];
    struct vm *guest   = &vm[1];
    struct io_req_page *page = io_req_page_get(1);
    struct acrn_mmio_request req = {
        .direction = ACRN_IOREQ_DIR_READ,
        .address = 0x09010000,
        .size = 4,
    };
    struct acrn_io_request *slot;
    u64 ret = 0;

    TEST_ASSERT(page != NULL);
    if (page == NULL)
        return;
    io_req_page_init(page);

    guest->vcpu[0].state = VCPU_BLOCKED_IO;
    guest->vcpu[0].io_wait.active = true;
    guest->vcpu[0].io_wait.is_write = false;
    guest->vcpu[0].io_wait.rt = 3;

    /* no vCPU 1 in a 1-vCPU VM: its slot is nobody's */
    struct vm_config one = *guest->config;
    one.nr_vcpus = 1;
    guest->config = &one;
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){1, 1, 0, 0, 0}, &ret)
                == HC_EINVAL);
    guest->config = &vm_configs[1];

    /* Published but not completed: EBUSY, and the target is untouched. */
    slot = io_req_publish(page, 0, &req, 0);
    TEST_ASSERT(slot != NULL);
    if (slot == NULL)
        return;
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){1, 0, 0, 0, 0}, &ret)
                == HC_EBUSY);
    TEST_ASSERT(guest->vcpu[0].state == VCPU_BLOCKED_IO);

    /* Completion: the retry succeeds, consumes the value and releases. */
    slot->reqs.mmio.value = 0xCAFEF00D;
    __atomic_store_n(&slot->processed, ACRN_IOREQ_STATE_COMPLETE,
                     __ATOMIC_RELEASE);
    completed_vcpu = NULL;
    completed_value = 0;
    woken_vcpu = NULL;
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){1, 0, 0, 0, 0}, &ret)
                == HC_OK);
    TEST_ASSERT(completed_vcpu == &guest->vcpu[0]);
    TEST_ASSERT(completed_value == 0xCAFEF00D);
    TEST_ASSERT(woken_vcpu == &guest->vcpu[0]);
    TEST_ASSERT(io_req_state(slot) == ACRN_IOREQ_STATE_FREE);

    /* Roles and arguments. */
    TEST_ASSERT(hypercall_dispatch(guest, HC_IO_REQ_DONE, (const u64[]){1, 0, 0, 0, 0}, &ret)
                == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){0, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);   /* itself */
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){(u64)NR_VMS, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE,
                                   (const u64[]){1, (u64)VCPUS_PER_VM, 0, 0, 0},
                                   &ret) == HC_EINVAL);

    /* A completed slot without a waiting vCPU is EBUSY, not consumed. */
    guest->vcpu[0].state = VCPU_RUNNING;
    guest->vcpu[0].io_wait.active = false;
    slot = io_req_publish(page, 0, &req, 0);
    TEST_ASSERT(slot != NULL);
    if (slot == NULL)
        return;
    __atomic_store_n(&slot->processed, ACRN_IOREQ_STATE_COMPLETE,
                     __ATOMIC_RELEASE);
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){1, 0, 0, 0, 0}, &ret)
                == HC_EBUSY);
    TEST_ASSERT(io_req_state(slot) == ACRN_IOREQ_STATE_COMPLETE);
    io_req_release(slot);
}

static void test_vm_query(void)
{
    struct vm *service = &vm[0];
    struct vm *guest   = &vm[1];
    u64 ret;

    /* Self query: succeeds for anyone, reports the caller's own word. */
    ret = 0;
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_QUERY, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT((ret & 0xFFFFULL) == 1);          /* bits[15:0]  = vmid */
    TEST_ASSERT(((ret >> 16) & 1ULL) == 0);       /* bit16       = is-service */
    TEST_ASSERT(((ret >> 17) & 0x7FFFULL) == 2);  /* bits[31:17] = online vCPUs */

    /* Querying someone else: a plain guest is refused no matter what it puts
     * in x1, and a refused call writes nothing back. */
    ret = 0;
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_QUERY, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_EPERM);
    TEST_ASSERT(ret == 0);

    /* The Service VM may query others; the word describes the target. */
    ret = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT((ret & 0xFFFFULL) == 1);
    TEST_ASSERT(((ret >> 16) & 1ULL) == 0);
    TEST_ASSERT(((ret >> 17) & 0x7FFFULL) == 2);

    ret = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT((ret & 0xFFFFULL) == 0);
    TEST_ASSERT(((ret >> 16) & 1ULL) == 1);

    /* A VM whose vCPUs are all OFF still answers: vmid, role, count 0. */
    vm[2].vcpu[0].state = VCPU_OFF;
    ret = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){2, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT((ret & 0xFFFFULL) == 2);
    TEST_ASSERT(((ret >> 17) & 0x7FFFULL) == 0);

    /* No such VM: out of range, and the id field's width bound. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){(u64)NR_VMS, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_QUERY, (const u64[]){0x1FFFFULL, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
}

static void test_vm_pause_resume(void)
{
    struct vm *service = &vm[0];
    struct vm *guest   = &vm[1];
    u64 ret = 0;

    /* Service VM only (F4), so a guest is refused before its arguments are
     * looked at -- even when it names itself. */
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_PAUSE, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_RESUME, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_PAUSE, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_EPERM);

    /* Itself: EINVAL. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_EINVAL);

    /* No such VM, and the vmid field's width bound. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, (const u64[]){(u64)NR_VMS, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, (const u64[]){0x1FFFFULL, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);

    /* Pause, read it back out of the query word, pause again: EBUSY. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT(vm_is_paused(guest));
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT((ret & HC_VM_QUERY_PAUSED) != 0);       /* bit32 = paused (F5) */
    TEST_ASSERT((ret & 0xFFFFULL) == 1);          /* lower fields untouched */
    TEST_ASSERT(((ret >> 17) & 0x7FFFULL) == 2);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_EBUSY);

    /* Resume clears it, and a second resume is EBUSY too. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT(!vm_is_paused(guest));
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_OK);
    TEST_ASSERT((ret & HC_VM_QUERY_PAUSED) == 0);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_EBUSY);

    /* ADR-0037: pause, resume and second-stage edits apply to a started VM
     * only -- not to a slot that is merely created (or whose create failed),
     * even one that looks paused. */
    guest->lc = VM_LC_CREATED;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_EINVAL);
    TEST_ASSERT(!vm_is_paused(guest));
    guest->pause_state |= 1ULL;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, (const u64[]){1, 0, 0, 0, 0}, &ret) == HC_EINVAL);
    TEST_ASSERT(vm_is_paused(guest));                /* untouched */
    /* ADR-0038: an EMPTY slot has no tables to edit. */
    guest->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){1, (u64)VM_MEM_R << 2, 0x50000000ULL,
                                                 0x40000000ULL, 0x1000ULL, }, &ret) == HC_EINVAL);
    guest->pause_state &= ~1ULL;
    guest->lc = VM_LC_STARTED;
}

/* ADR-0038: the device model gives a CREATED post-launched VM its RAM
 * before it ever runs -- no pause needed -- and only inside its window; once
 * started, the usual paused-and-quiesced rule applies. */
static void test_post_launched_mem(void)
{
    struct vm *service = &vm[0];
    struct vm *vm2 = &vm[2];
    const u64 rw = (u64)(VM_MEM_R | VM_MEM_W) << 2;
    u64 ret = 0;

    vm2->lc = VM_LC_CREATED;
    mem_region_rc = 0;
    mem_log_n = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x40000000ULL, 0x40000000ULL, 0x2000ULL},
                                   &ret) == HC_OK);
    TEST_ASSERT(mem_log_n == 1 && mem_log[0].len == 0x2000ULL);   /* one contiguous run */
    /* The window's last page is fine; one page past it, or below it, or a
     * length that wraps, is not -- and nothing reaches the arch. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x400FF000ULL, 0x40000000ULL, 0x1000ULL},
                                   &ret) == HC_OK);
    mem_log_n = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x400FF000ULL, 0x40000000ULL, 0x2000ULL},
                                   &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x3FFFF000ULL, 0x40000000ULL, 0x1000ULL},
                                   &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x09000000ULL, 0x40000000ULL, 0x1000ULL},
                                   &ret) == HC_EINVAL);   /* its device region */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x40001000ULL, 0x40000000ULL,
                                                 0xFFFFFFFFFFFFF000ULL}, &ret) == HC_EINVAL);
    /* Longer than the whole window, without wrapping: one page too many. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x40000000ULL, 0x40000000ULL, 0x101000ULL},
                                   &ret) == HC_EINVAL);
    TEST_ASSERT(mem_log_n == 0);
    /* Started and running: back to the paused-and-quiesced rule. */
    vm2->lc = VM_LC_STARTED;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x40000000ULL, 0x40000000ULL, 0x1000ULL},
                                   &ret) == HC_EBUSY);
    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){2, rw, 0x40000000ULL, 0x40000000ULL, 0x1000ULL},
                                   &ret) == HC_EINVAL);
    vm2->lc = VM_LC_STARTED;
}

/* ADR-0037 (ABI 1.2): the lifecycle as the Service VM drives it. */
static void test_vm_lifecycle(void)
{
    struct vm *service = &vm[0];
    struct vm *guest   = &vm[1];
    const u64 g[5] = {1, 0, 0, 0, 0};
    u64 ret = 0;

    /* Service VM only, never on the caller itself. */
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_RESET, g, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(guest, HC_VM_START, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_DESTROY, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, (const u64[]){(u64)NR_VMS, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);

    /* Started: query says so; create/start are not legal; reset needs the
     * VM paused and quiesced. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, g, &ret) == HC_OK);
    TEST_ASSERT(HC_VM_QUERY_LC(ret) == VM_LC_STARTED);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, g, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESET, g, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, g, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESET, g, &ret) == HC_EBUSY);   /* no acks yet */
    for (u32 p = 0; p < NR_CPUS; p++)
        guest->pause_ack[p] = guest->pause_state;
    guest->vcpu[0].launched = true;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESET, g, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, g, &ret) == HC_OK);
    TEST_ASSERT(HC_VM_QUERY_LC(ret) == VM_LC_CREATED && !(ret & HC_VM_QUERY_PAUSED));
    TEST_ASSERT(guest->vcpu[0].state == VCPU_OFF && !guest->vcpu[0].launched);
    TEST_ASSERT(n_vcpu_reset == 1);
    TEST_ASSERT(n_quiesce == 1);    /* its devices quieted, kept */
    /* A completion for an access the reset dropped finds no waiter: it is
     * retired, so the consumer stops retrying, and the slot the
     * consumer completed after the reset freed it is free again. */
    __atomic_store_n(&io_req_page_get(1)->slot[0].processed, ACRN_IOREQ_STATE_COMPLETE,
                     __ATOMIC_RELEASE);
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){1, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
    TEST_ASSERT(io_req_state(&io_req_page_get(1)->slot[0]) == ACRN_IOREQ_STATE_FREE);
    /* Not completed yet (the consumer took it before the reset): still
     * nobody's to wait for, but the slot stays the consumer's until then. */
    __atomic_store_n(&io_req_page_get(1)->slot[0].processed, ACRN_IOREQ_STATE_PROCESSING,
                     __ATOMIC_RELEASE);
    TEST_ASSERT(hypercall_dispatch(service, HC_IO_REQ_DONE, (const u64[]){1, 0, 0, 0, 0}, &ret)
                == HC_ENODEV);
    TEST_ASSERT(io_req_state(&io_req_page_get(1)->slot[0]) == ACRN_IOREQ_STATE_PROCESSING);
    io_req_release(&io_req_page_get(1)->slot[0]);

    /* Start goes through the scheduler (it queues and kicks). */
    n_start = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_OK);
    TEST_ASSERT(guest->vcpu[0].state == VCPU_RUNNABLE && guest->lc == VM_LC_STARTED);
    TEST_ASSERT(n_start == 1);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_EINVAL);

    /* Destroy the arch cannot do yet: refused, nothing changes. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_PAUSE, g, &ret) == HC_OK);
    for (u32 p = 0; p < NR_CPUS; p++)
        guest->pause_ack[p] = guest->pause_state;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_DESTROY, g, &ret) == HC_ENOSYS);
    TEST_ASSERT(guest->lc == VM_LC_STARTED);

    /* The lifeline event and its count ride in the query word. */
    vm_lifeline_post(guest, VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, g, &ret) == HC_OK);
    TEST_ASSERT(HC_VM_QUERY_EVENT(ret) == VM_LIFELINE_GUEST_OFF);
    TEST_ASSERT(HC_VM_QUERY_EVENT_SEQ(ret) == 1);
    TEST_ASSERT((ret & 0xFFFFULL) == 1 && ((ret >> 17) & 0x7FFFULL) == 1);   /* old fields intact */

    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, g, &ret) == HC_OK);
}

/* ABI 1.8: the device model's vCPU affinity -- the argument
 * checks here; which pCPUs are free is vm_lifecycle_test's. Every VM of
 * this fixture is on pCPU0, the Service VM's. */
static void test_vm_set_affinity(void)
{
    struct vm *service = &vm[0], *vm2 = &vm[2];
    u64 ret = 0;
    const u64 rt[5] = { 2, 0x0201, 2, HC_AFFINITY_RT, 0 };     /* vCPU0 on 1, vCPU1 on 2 */

    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_SET_AFFINITY, rt, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 1, 0x0201, 2, 0, 0 }, &ret) == HC_EPERM);
    /* the device model's --reclaim probe, {pCPU0}, the PMU without RT: a static VM's EPERM */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 1, 0x00, 1, HC_AFFINITY_PMU, 0 }, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 0, 0x0201, 2, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, rt, &ret) == HC_EINVAL);  /* EMPTY */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    /* Malformed: another vCPU count, an unknown flag, a byte past the count. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, VCPUS_PER_VM + 1, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, 8, 0 }, &ret) == HC_EINVAL);
    /* the PMU without real-time */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, HC_AFFINITY_PMU, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x030201, 2, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0100, 2, 0, 0 }, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, rt, &ret) == HC_OK);
    TEST_ASSERT(vm2->config->vcpu_pcpu[0] == 1 && vm2->config->vcpu_pcpu[1] == 2);
    /* and a CREATED post-launched VM's EINVAL, its configuration as it was */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x00, 1, HC_AFFINITY_PMU, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(vm2->config->nr_vcpus == 2 && vm2->config->vcpu_pcpu[0] == 1 &&
                vm2->config->vcpu_pcpu[1] == 2 && vm2->config->rt && !vm2->config->pmu &&
                !vm2->config->tee);
    /* a count of 0 or a byte past a count of 1; then one vCPU, on pCPU1:
     * slot 1 forgets pCPU2 (the bytes past the count are 0) */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x01, 0, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 1, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x01, 1, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(vm2->config->nr_vcpus == 1 && vm2->config->vcpu_pcpu[0] == 1 &&
                vm2->config->vcpu_pcpu[1] == 0);
    /* only vCPU0's pCPU is checked: the Service VM's pCPU0 in slot 1 is no
     * clash, nor a real-time pair with vCPU0 -- which is the Service VM's */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x00, 1, HC_AFFINITY_RT, 0 }, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x01, 1, HC_AFFINITY_RT, 0 }, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, rt, &ret) == HC_OK);
    TEST_ASSERT(vm2->config->nr_vcpus == 2 && !vm2->config->pmu);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, HC_AFFINITY_RT | HC_AFFINITY_PMU, 0 },
                                   &ret) == HC_OK);
    TEST_ASSERT(vm2->config->pmu && vm2->config->rt);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT((ret & HC_VM_QUERY_RT) && HC_VM_QUERY_LC(ret) == VM_LC_CREATED);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, rt, &ret) == HC_EINVAL);  /* started */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_QUERY, (const u64[]){ 1, 0, 0, 0, 0 }, &ret) == HC_OK &&
                !(ret & HC_VM_QUERY_RT));
}

/* ABI 1.13: HC_AFFINITY_TEE makes a VM the device model launches an
 * OP-TEE client. The arch registers it (vm_arch_tee) once every other
 * check passed, and its answer is the call's -- EINVAL without a TEE (x86,
 * no OP-TEE), ENOSPC (1.14) when the TEE has no room, never the EBUSY of a
 * pCPU taken; a refusal changes nothing. Clearing the flag lets the client
 * go; create forgets it. */
static void test_vm_tee(void)
{
    struct vm *service = &vm[0], *vm2 = &vm[2];
    const u64 tee[5] = { 2, 0x0201, 2, HC_AFFINITY_TEE, 0 };
    u64 ret = 0;

    TEST_ASSERT(HC_AFFINITY_TEE == 4ULL);
    vm2->lc = VM_LC_EMPTY;
    tee_rc = VM_LC_OK;
    n_tee_on = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_SET_AFFINITY, tee, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 1, 0x0201, 2, HC_AFFINITY_TEE, 0 }, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_EINVAL);  /* EMPTY */
    TEST_ASSERT(n_tee_on == 0);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(!vm2->config->tee && vm2->config->vcpu_pcpu[0] == 0);
    /* a flag past TEE; a pCPU of the Service VM: nothing registered */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, HC_AFFINITY_TEE | 8, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0100, 2, HC_AFFINITY_TEE, 0 }, &ret) == HC_EBUSY);
    TEST_ASSERT(n_tee_on == 0 && !vm2->config->tee);
    /* the arch refuses: no TEE here, the TEE full -- the affinity not taken */
    tee_rc = VM_LC_EINVAL;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_EINVAL);
    TEST_ASSERT(n_tee_on == 1 && !vm2->config->tee && vm2->config->vcpu_pcpu[0] == 0);
    TEST_ASSERT(HC_ENOSPC == -6 && VM_LC_ENOSPC != VM_LC_EBUSY);
    tee_rc = VM_LC_ENOSPC;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_ENOSPC);
    TEST_ASSERT(n_tee_on == 2 && !vm2->config->tee && vm2->config->vcpu_pcpu[0] == 0);
    /* one vCPU, real-time with the PMU: none of it taken either */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x02, 1,
                                                  HC_AFFINITY_RT | HC_AFFINITY_PMU | HC_AFFINITY_TEE, 0 },
                                   &ret) == HC_ENOSPC);
    TEST_ASSERT(n_tee_on == 3 && !vm2->config->tee && !vm2->config->rt && !vm2->config->pmu &&
                vm2->config->nr_vcpus == vm_configs[2].nr_vcpus && vm2->config->vcpu_pcpu[0] == 0);
    /* the TEE full, a pCPU of the Service VM: still EBUSY, the TEE not asked */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0100, 2, HC_AFFINITY_TEE, 0 }, &ret) == HC_EBUSY);
    TEST_ASSERT(n_tee_on == 3 && !vm2->config->tee);
    tee_rc = VM_LC_OK;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_OK);
    TEST_ASSERT(n_tee_on == 4 && tee_last == 1 && vm2->config->tee &&
                vm2->config->vcpu_pcpu[0] == 1 && vm2->config->vcpu_pcpu[1] == 2);
    TEST_ASSERT(vm_configs[2].tee == false);        /* the board's untouched */
    /* set again, alone or with real-time and the PMU: already a client,
     * so the arch is not asked again (it would print "registered" again) */
    tee_last = -1;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_OK);
    TEST_ASSERT(n_tee_on == 4 && tee_last == -1 && vm2->config->tee);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2,
                                                  HC_AFFINITY_RT | HC_AFFINITY_PMU | HC_AFFINITY_TEE, 0 },
                                   &ret) == HC_OK);
    TEST_ASSERT(vm2->config->tee && vm2->config->rt && vm2->config->pmu);
    TEST_ASSERT(n_tee_on == 4 && tee_last == -1);
    /* cleared: the client let go */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(!vm2->config->tee && tee_last == 0);
    /* started: no change, nothing asked of the arch */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_OK && vm2->config->tee);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    tee_last = -1;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(vm2->config->tee && tee_last == -1);
    /* created again: not a client */
    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(!vm2->config->tee);
}

/* ADR-0038 amendment (ABI 1.9): the PCI MMIO window the device model
 * declares for a CREATED post-launched VM is the only other place MAP may
 * target; create drops it. */
static void test_mmio_window(void)
{
    struct vm *service = &vm[0], *vm2 = &vm[2];
    const u64 rw = (u64)(VM_MEM_R | VM_MEM_W) << 2;
    const u64 win[5] = { 2, 0x10000000ULL, 0x2F000000ULL, 0, 0 };
    const u64 bar[5] = { 2, rw, 0x10100000ULL, 0x40000000ULL, 0x100000ULL };
    u64 ret = 0;

    TEST_ASSERT(HC_VM_SET_MMIO_WINDOW == 0x0108U);
    mem_region_rc = 0;
    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_SET_MMIO_WINDOW, win, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW,
                                   (const u64[]){ 1, 0x10000000ULL, 0x1000ULL, 0, 0 }, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW, win, &ret) == HC_EINVAL);  /* EMPTY */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    /* Undeclared: a BAR address is outside the RAM window, as before 1.9. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, bar, &ret) == HC_EINVAL);
    /* Malformed: unaligned base or size, a window that wraps. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW,
                                   (const u64[]){ 2, 0x10000800ULL, 0x1000ULL, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW,
                                   (const u64[]){ 2, 0x10000000ULL, 0x1800ULL, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW,
                                   (const u64[]){ 2, 0xFFFFFFFFFFFFF000ULL, 0x2000ULL, 0, 0 }, &ret)
                == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW, win, &ret) == HC_OK);
    TEST_ASSERT(vm2->config->mmio_base == 0x10000000ULL && vm2->config->mmio_size == 0x2F000000ULL);
    /* Inside it: the BAR, the window's last page. Straddling its end, or
     * outside both windows (the GIC), or between them: refused before the
     * arch sees anything. RAM stays allowed. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, bar, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, rw, 0x3EFFF000ULL, 0x40000000ULL, 0x1000ULL }, &ret)
                == HC_OK);
    mem_log_n = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, rw, 0x3EFFF000ULL, 0x40000000ULL, 0x2000ULL }, &ret)
                == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, rw, 0x08000000ULL, 0x40000000ULL, 0x1000ULL }, &ret)
                == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, rw, 0x3F000000ULL, 0x40000000ULL, 0x1000ULL }, &ret)
                == HC_EINVAL);
    TEST_ASSERT(mem_log_n == 0);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, rw, 0x40000000ULL, 0x40000000ULL, 0x1000ULL }, &ret)
                == HC_OK);
    /* Size 0 drops it. */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW,
                                   (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, bar, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW, win, &ret) == HC_OK);
    /* Started (its start's pCPU checks are test_vm_set_affinity's): the
     * window is fixed. */
    vm2->lc = VM_LC_STARTED;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW,
                                   (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_EINVAL);
    TEST_ASSERT(vm2->config->mmio_size == 0x2F000000ULL);
    /* The next create drops it (as the slot's EMPTY after a destroy). */
    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(vm2->config->mmio_size == 0 &&
                hypercall_dispatch(service, HC_VM_MEM_REGION, bar, &ret) == HC_EINVAL);
    vm2->lc = VM_LC_STARTED;
}

/* pci_vdev.c's platform, for its BAR mappings (bar_op): a configuration
 * space that reads 0, no SR-IOV, no MSI-X table to trap. */
struct pci_pdev pci_pdevs[PCI_PDEV_MAX];
struct pci_sriov pci_sriovs[PCI_SRIOV_MAX];
struct pci_sriov *pci_sriov_of(u16 bdf) { (void)bdf; return NULL; }
void pci_scan_caps(struct pci_pdev *p) { (void)p; }
void pci_sriov_ctl(struct pci_sriov *s, u16 vbdf, u32 want) { (void)s; (void)vbdf; (void)want; }
void pci_sriov_restore(const struct pci_sriov *s) { (void)s; }
u32 pci_cfg_read(u16 bdf, u32 off, u32 size) { (void)bdf; (void)off; (void)size; return 0; }
void pci_cfg_write(u16 bdf, u32 off, u32 size, u32 val) { (void)bdf; (void)off; (void)size; (void)val; }
u32 pci_bar_read32(u64 pa) { (void)pa; return 0; }
void pci_bar_write32(u64 pa, u32 val) { (void)pa; (void)val; }
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)base; (void)len; (void)h; (void)ctx;
    return 0;
}
int mmio_bus_unregister(struct vm *m, u64 base) { (void)m; (void)base; return 0; }

/* VM2 created, its PCI window declared; VM1 paused and quiesced. */
static const u64 win2[5] = { 2, 0x10000000ULL, 0x2F000000ULL, 0, 0 };

static void own_setup(void)
{
    u64 ret = 0;

    vm[2].lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_CREATE, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_SET_MMIO_WINDOW, win2, &ret) == HC_OK);
    vm[1].pause_state = 1;
    vm[1].pause_ack[0] = 1;
    mem_region_rc = 0;
    mem_log_n = 0;
}

static void own_done(void)
{
    tables = MOCK;
    vm[1].pause_state = 0;
    vm[1].pause_ack[0] = 0;
    vm[2].lc = VM_LC_STARTED;
}

static s64 mr(u32 vmid, u64 op, u64 ipa, u64 src, u64 len)
{
    u64 ret = 0;

    return hypercall_dispatch(&vm[0], HC_VM_MEM_REGION,
                              (const u64[]){ vmid, op, ipa, src, len }, &ret);
}

#define OWN_RW    (HC_MEM_OP_MAP | ((u64)(VM_MEM_R | VM_MEM_W) << 2))
#define OWN_RO    (HC_MEM_OP_PROTECT | ((u64)VM_MEM_R << 2))
#define OWN_UNMAP HC_MEM_OP_UNMAP

/* UNMAP and PROTECT of a post-launched VM take MAP's window check: RAM
 * or the declared PCI window, whole, refused before the arch sees it.
 * What stays allowed is test_mem_region_pt_bar's, on real tables. */
static void test_mem_region_unmap_window(void)
{
    own_setup();
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x08000000ULL, 0, 0x1000ULL) == HC_EINVAL);      /* the GIC */
    TEST_ASSERT(mr(2, OWN_RO, 0x08000000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x60000000ULL, 0, 0x2000ULL) == HC_EINVAL);      /* between and above */
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x3EFFF000ULL, 0, 0x2000ULL) == HC_EINVAL);      /* straddles its end */
    TEST_ASSERT(mr(2, OWN_RO, 0x400FF000ULL, 0, 0x2000ULL) == HC_EINVAL);         /* past the RAM window */
    TEST_ASSERT(mem_log_n == 0);
    own_done();
}

static u64 bar_pages_mapped(u32 vmid, const struct pci_pdev *p)
{
    u64 n = 0, pa = 0;

    for (u32 b = 0; b < 6U; b++)
        for (u64 off = 0; off < p->bar[b].size; off += 0x1000ULL)
            n += tbl_lookup(vmid, p->bar[b].base + off, &pa) == 0 && pa == p->bar[b].base + off;
    return n;
}

/* A device page keeps its attributes: arm64's RAM lookup refuses it (the
 * vITS and OP-TEE read only through Normal-WB RW leaves), x86's write
 * lookup still finds it writable. */
static bool device_kept(u32 vmid, u64 ipa)
{
    u64 pa = 0;

    return tables == ARM_S2 ? s2_lookup_ram(tbl_root[vmid], ipa, &pa) != 0 :
           npt_lookup_access(&npt_fmt_svm, tbl_root[vmid], ipa, true, &pa) == 0;
}

/* What the hypervisor maps itself -- a passed-through function's BARs,
 * GPA = HPA (pci_vdev_assign) -- is not the Service VM's to unmap or
 * re-protect, whole or in part, inside the PCI window or out of it; its
 * release then unmaps every page. The device model's own mappings
 * (RAM, ivshmem's BAR2, VM1's page from the memory-region gate and VM1's
 * own RAM as npt0 edits it) are unchanged. On the real tables of `arch`. */
static void test_mem_region_pt_bar(int arch)
{
    static const struct pci_pdev in_a = { .bdf = 0x08, .bar = { { 0x10200000ULL, 0x4000ULL, false, false } } };
    static const struct pci_pdev in_c = { .bdf = 0x10, .bar = { { 0x10208000ULL, 0x4000ULL, false, false } } };
    static const struct pci_pdev out_b = { .bdf = 0x18, .bar = { { 0x60000000ULL, 0x2000ULL, false, false } } };
    static const struct pci_pdev vm1_e = { .bdf = 0x20, .bar = { { 0x30000000ULL, 0x1000ULL, false, false } } };
    /* its MSI-X table and PBA in its second page: trapped, not mapped */
    static const struct pci_pdev in_x = { .bdf = 0x28, .bar = { { 0x10210000ULL, 0x4000ULL, false, false } },
                                          .msix = 0x50, .msix_n = 1, .msix_tbl = 0x1000U, .msix_pba = 0x1800U };
    const u64 rw = (u64)(VM_MEM_R | VM_MEM_W) << 2;
    const u64 prot_word = arch == ARM_S2 ? (HC_MEM_OP_PROTECT | rw) : OWN_RO;
    struct pci_vdev va, vc, vb, ve, vx;
    bool flush = false;
    u64 pa = 0;

    tables = arch;
    TEST_ASSERT(pg_pool_init(&tbl_pool, tbl_mem, 64) == 0);
    tbl_root[1] = pg_pool_alloc(&tbl_pool);
    tbl_root[2] = pg_pool_alloc(&tbl_pool);
    own_setup();
    /* VM1's own RAM page, as its boot-time tables hold it. */
    TEST_ASSERT((arch == ARM_S2 ?
                 s2_map(tbl_root[1], &tbl_pool, 0x01000000ULL, 0x40200000ULL, 0x1000ULL,
                        s2_attr_from_prot(VM_MEM_R | VM_MEM_W), &flush) :
                 npt_map(&npt_fmt_svm, &tbl_pool, tbl_root[1], 0x01000000ULL, 0x40200000ULL,
                         0x1000ULL, npt_attr_from_prot(&npt_fmt_svm, VM_MEM_R | VM_MEM_W),
                         &flush)) == 0);

    /* The device model's RAM and ivshmem BAR2; the functions' BARs. */
    TEST_ASSERT(mr(2, OWN_RW, 0x40000000ULL, 0x40000000ULL, 0x2000ULL) == HC_OK);
    TEST_ASSERT(mr(2, OWN_RW, 0x10100000ULL, 0x40010000ULL, 0x2000ULL) == HC_OK);
    TEST_ASSERT(pci_vdev_assign(&va, &vm[2], &in_a) == 0 && pci_vdev_assign(&vc, &vm[2], &in_c) == 0 &&
                pci_vdev_assign(&vb, &vm[2], &out_b) == 0 && pci_vdev_assign(&ve, &vm[1], &vm1_e) == 0 &&
                pci_vdev_assign(&vx, &vm[2], &in_x) == 0);
    TEST_ASSERT(bar_pages_mapped(2, &in_x) == 3 && tbl_lookup(2, 0x10211000ULL, &pa) != 0);
    TEST_ASSERT(bar_pages_mapped(2, &in_a) == 4 && bar_pages_mapped(2, &in_c) == 4 &&
                bar_pages_mapped(2, &out_b) == 2 && bar_pages_mapped(1, &vm1_e) == 1);

    /* Whole, in part, in the window, out of it, a static VM's: refused,
     * nothing changed. */
    TEST_ASSERT(mr(2, prot_word, 0x10200000ULL, 0, 0x4000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x10200000ULL, 0, 0x4000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, prot_word, 0x1020A000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x10209000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, prot_word, 0x60000000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x60001000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x60000000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(1, prot_word, 0x30000000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(1, OWN_UNMAP, 0x30000000ULL, 0, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(bar_pages_mapped(2, &in_a) == 4 && bar_pages_mapped(2, &in_c) == 4 &&
                bar_pages_mapped(2, &out_b) == 2 && bar_pages_mapped(1, &vm1_e) == 1);
    TEST_ASSERT(device_kept(2, 0x10200000ULL) && device_kept(2, 0x1020A000ULL) &&
                device_kept(2, 0x60000000ULL) && device_kept(1, 0x30000000ULL));

    /* From the device model's own page below a BAR into the BAR: refused,
     * though the arch would take the whole range. */
    TEST_ASSERT(mr(2, OWN_RW, 0x101FF000ULL, 0x40040000ULL, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x101FF000ULL, 0, 0x2000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, prot_word, 0x101FF000ULL, 0, 0x2000ULL) == HC_EINVAL);
    TEST_ASSERT(bar_pages_mapped(2, &in_a) == 4 && device_kept(2, 0x10200000ULL));
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x101FF000ULL, 0, 0x1000ULL) == HC_OK);
    /* MAP over a BAR, and into the MSI-X page the BAR leaves unmapped:
     * refused, the page stays trapped. */
    TEST_ASSERT(mr(2, OWN_RW, 0x10200000ULL, 0x40060000ULL, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(mr(2, OWN_RW, 0x10211000ULL, 0x40060000ULL, 0x1000ULL) == HC_EINVAL);
    TEST_ASSERT(tbl_lookup(2, 0x10211000ULL, &pa) != 0 && bar_pages_mapped(2, &in_x) == 3);
    /* The same addresses in a VM the function is not assigned to are that
     * VM's own: VM1 at VM2's BAR, VM2 (in its window) at VM1's. */
    TEST_ASSERT(mr(1, OWN_RW, 0x10200000ULL, 0x40050000ULL, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(1, OWN_UNMAP, 0x10200000ULL, 0, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(2, OWN_RW, 0x30000000ULL, 0x40050000ULL, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x30000000ULL, 0, 0x1000ULL) == HC_OK);

    /* Released: nothing of them stays mapped. */
    pci_vdev_release(&va);
    pci_vdev_release(&vc);
    pci_vdev_release(&vb);
    pci_vdev_release(&ve);
    pci_vdev_release(&vx);
    TEST_ASSERT(bar_pages_mapped(2, &in_a) == 0 && bar_pages_mapped(2, &in_c) == 0 &&
                bar_pages_mapped(2, &out_b) == 0 && bar_pages_mapped(1, &vm1_e) == 0 &&
                bar_pages_mapped(2, &in_x) == 0);

    /* Unchanged: the device model's RAM and BAR2, VM1's gate page and
     * its own RAM (npt0's PROTECT, UNMAP). */
    TEST_ASSERT(mr(2, OWN_RO, 0x40000000ULL, 0, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x40000000ULL, 0, 0x2000ULL) == HC_OK);
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x10100000ULL, 0, 0x2000ULL) == HC_OK);
    TEST_ASSERT(mr(1, OWN_RW, 0x08000000ULL, 0x40020000ULL, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(1, OWN_UNMAP, 0x08000000ULL, 0, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(1, OWN_RO, 0x01000000ULL, 0, 0x1000ULL) == HC_OK);
    TEST_ASSERT(mr(1, OWN_UNMAP, 0x01000000ULL, 0, 0x1000ULL) == HC_OK);
    TEST_ASSERT(tbl_lookup(2, 0x40000000ULL, &pa) != 0 && tbl_lookup(2, 0x10100000ULL, &pa) != 0 &&
                tbl_lookup(1, 0x01000000ULL, &pa) != 0);
    own_done();
}

/* pci_vdev_bar_hit itself: a 64-bit BAR above 4 GB by its whole address;
 * an IO BAR and an unimplemented (size 0) one hold no mapping; only the
 * VM the function is assigned to, only while it is. */
static void test_pt_bar_hit(void)
{
    static const struct pci_pdev hi = { .bdf = 0x30, .bar = {
        { 0x800000000ULL, 0x4000ULL, false, true }, { 0 },
        { 0x1000ULL, 0x20ULL, true, false }, { 0x10300000ULL, 0, false, false } } };
    struct pci_vdev v;

    tables = MOCK;
    mem_region_rc = 0;
    TEST_ASSERT(pci_vdev_assign(&v, &vm[2], &hi) == 0);
    TEST_ASSERT(pci_vdev_bar_hit(&vm[2], 0x800003000ULL, 0x1000ULL));
    TEST_ASSERT(pci_vdev_bar_hit(&vm[2], 0x7FFFFF000ULL, 0x2000ULL));
    TEST_ASSERT(!pci_vdev_bar_hit(&vm[2], 0x800004000ULL, 0x1000ULL));
    TEST_ASSERT(!pci_vdev_bar_hit(&vm[2], 0x3000ULL, 0x1000ULL));        /* its low 32 bits */
    TEST_ASSERT(!pci_vdev_bar_hit(&vm[2], 0x1000ULL, 0x1000ULL));        /* the IO BAR's number */
    TEST_ASSERT(!pci_vdev_bar_hit(&vm[2], 0x10300000ULL, 0x1000ULL));    /* the size-0 BAR */
    TEST_ASSERT(!pci_vdev_bar_hit(&vm[1], 0x800003000ULL, 0x1000ULL));   /* another VM */
    TEST_ASSERT(!pci_vdev_bar_hit(&vm[2], 0x800003000ULL, 0));           /* an empty range */
    pci_vdev_release(&v);
    TEST_ASSERT(!pci_vdev_bar_hit(&vm[2], 0x800003000ULL, 0x1000ULL));
}

/* A function whose BAR the second stage refuses -- another mapping is in
 * the way -- is undone: what its assign mapped, and nothing else. The
 * ivshmem BAR2 in the way stays mapped, still the device model's to unmap. */
static void test_pt_assign_undo(int arch)
{
    static const struct pci_pdev clash = { .bdf = 0x28, .bar = {
        { 0x10400000ULL, 0x1000ULL, false, false }, { 0x10300000ULL, 0x2000ULL, false, false } } };
    struct pci_vdev vd;
    u64 pa = 0;

    tables = arch;
    TEST_ASSERT(pg_pool_init(&tbl_pool, tbl_mem, 64) == 0);
    tbl_root[1] = pg_pool_alloc(&tbl_pool);
    tbl_root[2] = pg_pool_alloc(&tbl_pool);
    own_setup();
    TEST_ASSERT(mr(2, OWN_RW, 0x10300000ULL, 0x40030000ULL, 0x2000ULL) == HC_OK);
    TEST_ASSERT(pci_vdev_assign(&vd, &vm[2], &clash) == -1 && vd.p == NULL);
    TEST_ASSERT(tbl_lookup(2, 0x10400000ULL, &pa) != 0);                  /* its own: undone */
    TEST_ASSERT(tbl_lookup(2, 0x10300000ULL, &pa) == 0 && pa == (0x40030000ULL | 0x80000000ULL));
    TEST_ASSERT(tbl_lookup(2, 0x10301000ULL, &pa) == 0 && pa == (0x40031000ULL | 0x80000000ULL));
    TEST_ASSERT(mr(2, OWN_UNMAP, 0x10300000ULL, 0, 0x2000ULL) == HC_OK);
    own_done();
}

static void test_unknown(void)
{
    u64 ret = 0;

    TEST_ASSERT(hypercall_dispatch(&vm[0], 0xFF00U, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_ENOSYS);
    TEST_ASSERT(hypercall_dispatch(&vm[1], 0xFF00U, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_ENOSYS);
    /* HC_GUEST_DONE never returns, so it is not dispatchable: vmexit.c keeps
     * it before the table (E1). */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_GUEST_DONE, (const u64[]){0, 0, 0, 0, 0}, &ret) == HC_ENOSYS);
}

/* only the Service VM edits another VM's Stage-2, only while that
 * VM is paused AND quiesced, and MAP takes a GPA in the caller's space. */
#define HC_MEM_RW (HC_MEM_R | HC_MEM_W)

static void test_mem_region(void)
{
    const u64 map[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL, 0x40001000ULL, 0x1000ULL };
    const u64 unmap[] = { 1, HC_MEM_OP_UNMAP, 0x50000000ULL, 0, 0x1000ULL };
    const u64 self[] = { 0, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL, 0x40001000ULL, 0x1000ULL };
    u64 ret = 0;

    mem_region_rc = 0;
    mem_region_pa = mem_region_ipa = mem_region_len = 0;
    vm[1].pause_state = 0;      /* this case forges pause state below */
    vm[1].pause_ack[0] = 0;

    /* Not the Service VM: the table role refuses before any argument check. */
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_MEM_REGION, map, &ret) == HC_EPERM);

    /* Service VM, but the target is not paused -> EBUSY. */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, map, &ret) == HC_EBUSY);

    /* Paused but not quiesced (an ack lags the epoch) -> still EBUSY. */
    vm[1].pause_state = 1;
    vm[1].pause_ack[0] = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, map, &ret) == HC_EBUSY);

    /* Paused + quiesced: the source GPA is translated in the CALLER's space. */
    vm[1].pause_ack[0] = 1;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, map, &ret) == HC_OK);
    TEST_ASSERT(mem_region_op == (u32)HC_MEM_OP_MAP);
    TEST_ASSERT(mem_region_ipa == 0x50000000ULL);
    TEST_ASSERT(mem_region_pa == (0x40001000ULL | 0x80000000ULL));
    TEST_ASSERT(mem_region_len == 0x1000ULL);

    /* A pool-exhaustion class failure is EBUSY; other arch failures EINVAL. */
    mem_region_rc = VM_MEM_EBUSY;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, unmap, &ret) == HC_EBUSY);
    mem_region_rc = VM_MEM_EINVAL;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, unmap, &ret) == HC_EINVAL);
    mem_region_rc = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, unmap, &ret) == HC_OK);

    /* Self-target is refused: a running caller cannot edit its own tables. */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, self, &ret) == HC_EINVAL);

    /* Unknown op; attributes (ADR-0034): MAP and PROTECT carry
     * R/W/X + memtype and must have R; UNMAP carries none; memtype 3 and
     * bits above the field are refused. The arch sees a2 >> 2. */
    {
        const u64 bad_op[] = { 1, 3, 0x50000000ULL, 0, 0x1000ULL };
        const u64 no_r[]   = { 1, HC_MEM_OP_MAP | HC_MEM_W,
                               0x50000000ULL, 0x40001000ULL, 0x1000ULL };
        const u64 type3[]  = { 1, HC_MEM_OP_MAP | HC_MEM_RW | HC_MEM_TYPE(3),
                               0x50000000ULL, 0x40001000ULL, 0x1000ULL };
        const u64 high[]   = { 1, HC_MEM_OP_MAP | HC_MEM_RW | (1ULL << 7),
                               0x50000000ULL, 0x40001000ULL, 0x1000ULL };
        const u64 um_attr[] = { 1, HC_MEM_OP_UNMAP | HC_MEM_R,
                                0x50000000ULL, 0, 0x1000ULL };
        const u64 wc_x[]   = { 1, HC_MEM_OP_MAP | HC_MEM_RW | HC_MEM_X |
                                  HC_MEM_TYPE(HC_MEM_TYPE_WC),
                               0x50000000ULL, 0x40001000ULL, 0x1000ULL };
        const u64 ro[]     = { 1, HC_MEM_OP_PROTECT | HC_MEM_R,
                               0x50000000ULL, 0, 0x1000ULL };
        const u64 prot_none[] = { 1, HC_MEM_OP_PROTECT,
                                  0x50000000ULL, 0, 0x1000ULL };
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, bad_op, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, no_r, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, type3, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, high, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, um_attr, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, prot_none, &ret) == HC_EINVAL);
        mem_region_prot = 0xFFU;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, wc_x, &ret) == HC_OK);
        TEST_ASSERT(mem_region_prot == (VM_MEM_R | VM_MEM_W | VM_MEM_X | VM_MEM_WC));
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, ro, &ret) == HC_OK);
        TEST_ASSERT(mem_region_prot == VM_MEM_R);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, unmap, &ret) == HC_OK);
        TEST_ASSERT(mem_region_prot == 0U);
    }

    /* GPA2HPA is Service-only and returns the PA through x1. */
    {
        const u64 q[] = { 1, 0x50000000ULL, 0, 0, 0 };
        ret = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_GPA2HPA, q, &ret) == HC_OK);
        TEST_ASSERT(ret == (0x50000000ULL | 0x80000000ULL));
        TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_GPA2HPA, q, &ret) == HC_EPERM);
    }
    /* Restore only what this case forged: the other cases' vCPU states and
     * pause epochs must survive. */
    vm[1].pause_state = 0;
    vm[1].pause_ack[0] = 0;
}

/* MAP translates EVERY page with the caller's Stage-2; a page the
 * caller does not own fails the whole op and the mapped prefix is undone. */
#define PG 0x1000ULL   /* the ABI's 4 KB granule */

/* pt DMA: the IOMMU domain follows a MEM_REGION that changed the second
 * stage -- the whole range once it is mapped, an unmap before the caller
 * may hand the pages on -- and nothing else: not a refused or rolled-back
 * MAP, a failed UNMAP, or a PROTECT. */
static void test_mem_region_iommu(void)
{
    const u64 map[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL, 0x40000000ULL, 3 * 0x1000ULL };
    const u64 unmap[] = { 1, HC_MEM_OP_UNMAP, 0x50001000ULL, 0, 0x2000ULL };
    const u64 ro[] = { 1, HC_MEM_OP_PROTECT | HC_MEM_R, 0x50000000ULL, 0, 0x1000ULL };
    u64 ret = 0;

    vm[1].pause_state = 1;
    vm[1].pause_ack[0] = 1;
    mem_region_rc = 0;
    iommu_call = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, map, &ret) == HC_OK);
    TEST_ASSERT(iommu_call == 'm' && iommu_ipa == 0x50000000ULL && iommu_len == 0x3000ULL);
    iommu_call = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, unmap, &ret) == HC_OK);
    TEST_ASSERT(iommu_call == 'u' && iommu_ipa == 0x50001000ULL && iommu_len == 0x2000ULL);
    iommu_call = 0;
    mem_region_rc = VM_MEM_EINVAL;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, unmap, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, map, &ret) == HC_EINVAL);
    mem_region_rc = 0;
    mem_fail_call = 1;                  /* the one run fails: nothing to undo */
    mem_log_n = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, map, &ret) == HC_EBUSY);
    TEST_ASSERT(mem_log_n == 1);
    mem_fail_call = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, ro, &ret) == HC_OK);
    TEST_ASSERT(iommu_call == 0);
    vm[1].pause_state = 0;
    vm[1].pause_ack[0] = 0;
}

static void test_mem_region_runs(void)
{
    u64 ret = 0;

    vm[1].pause_state = 1;
    vm[1].pause_ack[0] = 1;
    mem_region_rc = 0;

    /* Crossing the caller's RAM end: pages 0-1 owned, page 2 is not. */
    {
        const u64 cross[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                              0x40000000ULL, 3 * PG };
        caller_ram_end = 0x40002000ULL;
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, cross, &ret) == HC_EINVAL);
        TEST_ASSERT(mem_log_n == 2);   /* map p0-p1 (one run), rollback */
        TEST_ASSERT(mem_log[0].op == (u32)HC_MEM_OP_MAP && mem_log[0].len == 2 * PG &&
                    mem_log[0].ipa == 0x50000000ULL &&
                    mem_log[0].pa == (0x40000000ULL | 0x80000000ULL));
        TEST_ASSERT(mem_log[1].op == (u32)HC_MEM_OP_UNMAP &&
                    mem_log[1].ipa == 0x50000000ULL &&
                    mem_log[1].len == 2 * PG);
        caller_ram_end = ~0ULL;
    }

    /* Non-contiguous PAs: each page goes to its own translated PA. */
    {
        const u64 scat[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                             0x40000000ULL, 2 * PG };
        gpa_scatter = true;
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, scat, &ret) == HC_OK);
        TEST_ASSERT(mem_log_n == 2);
        TEST_ASSERT(mem_log[0].ipa == 0x50000000ULL && mem_log[0].pa == 0xA0000000ULL);
        TEST_ASSERT(mem_log[1].ipa == 0x50001000ULL && mem_log[1].pa == 0x9FFFF000ULL);
        TEST_ASSERT(mem_log[1].len == PG);
        gpa_scatter = false;
    }

    /* len = 0, a partial page and an unaligned source never reach the arch. */
    {
        const u64 zero[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL, 0x40000000ULL, 0 };
        const u64 half[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL, 0x40000000ULL, 0x1800ULL };
        const u64 odd[]  = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL, 0x40000800ULL, PG };
        const u64 oddi[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000800ULL, 0x40000000ULL, PG };
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, zero, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, half, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, odd, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, oddi, &ret) == HC_EINVAL);
        TEST_ASSERT(mem_log_n == 0);
    }

    /* Contiguous PAs: the whole range is one arch call, at its first PA. */
    {
        const u64 run[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                            0x40000000ULL, 3 * PG };
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, run, &ret) == HC_OK);
        TEST_ASSERT(mem_log_n == 1 && mem_log[0].ipa == 0x50000000ULL &&
                    mem_log[0].pa == (0x40000000ULL | 0x80000000ULL) &&
                    mem_log[0].len == 3 * PG);
    }

    /* A run ends at 2 MB of IPA even with contiguous PAs; a failure on the
     * second run undoes the whole first one. */
    {
        const u64 edge[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x501FF000ULL,
                             0x40000000ULL, 3 * PG };
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, edge, &ret) == HC_OK);
        TEST_ASSERT(mem_log_n == 2 && mem_log[0].ipa == 0x501FF000ULL && mem_log[0].len == PG &&
                    mem_log[1].ipa == 0x50200000ULL && mem_log[1].len == 2 * PG &&
                    mem_log[1].pa == ((0x40000000ULL | 0x80000000ULL) + PG));
        mem_fail_call = 2;
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, edge, &ret) == HC_EBUSY);
        TEST_ASSERT(mem_log_n == 3 && mem_log[2].op == (u32)HC_MEM_OP_UNMAP &&
                    mem_log[2].ipa == 0x501FF000ULL && mem_log[2].len == PG);
        mem_fail_call = 0;
    }

    /* An arch failure mid-range keeps its code and undoes the prefix; one
     * on the first run has nothing to undo. Scattered PAs: one call a page. */
    {
        const u64 two[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                            0x40000000ULL, 2 * PG };
        gpa_scatter = true;
        mem_fail_call = 2;
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, two, &ret) == HC_EBUSY);
        TEST_ASSERT(mem_log_n == 3);   /* map p0, failed map p1, rollback */
        TEST_ASSERT(mem_log[2].op == (u32)HC_MEM_OP_UNMAP &&
                    mem_log[2].ipa == 0x50000000ULL && mem_log[2].len == PG);
        mem_fail_call = 1;
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, two, &ret) == HC_EBUSY);
        TEST_ASSERT(mem_log_n == 1);
        mem_fail_call = 0;
        gpa_scatter = false;
    }

    /* Mapped in the caller is not enough: its io_req window (EL2's pages), a
     * device window and a range running past its configured RAM are not the
     * caller's to give, so none reaches the arch. */
    {
        const u64 inside[] = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                               0x09100000ULL + PG, PG };
        const u64 into[]   = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                               0x09100000ULL - PG, 2 * PG };
        const u64 dev[]    = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                               0x0a000000ULL, PG };
        const u64 past[]   = { 1, HC_MEM_OP_MAP | HC_MEM_RW, 0x50000000ULL,
                               0x50000000ULL - PG, 2 * PG };
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, inside, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, into, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, dev, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, past, &ret) == HC_EINVAL);
        TEST_ASSERT(mem_log_n == 0);
    }

    vm[1].pause_state = 0;
    vm[1].pause_ack[0] = 0;
}

/* HC_VM_IRQLINE drives a virq line (low / high / pulse); only the
 * Service VM, only into a VM that is on, only a line the arch can route.
 * The retired INJECT_IRQ number and the reserved MSI one answer ENOSYS. */
static void test_irqline(void)
{
    const u64 pulse[] = { 1, 40, HC_IRQLINE_PULSE, 0, 0 };
    const u64 sgi[]   = { 1, 15, HC_IRQLINE_PULSE, 0, 0 };
    const u64 over[]  = { 1, 1020, HC_IRQLINE_PULSE, 0, 0 };
    const u64 nodev[] = { (u64)NR_VMS, 40, HC_IRQLINE_PULSE, 0, 0 };
    const u64 badop[] = { 1, 40, 3, 0, 0 };
    const u64 hi41[]  = { 1, 41, HC_IRQLINE_HIGH, 0, 0 };
    const u64 lo41[]  = { 1, 41, HC_IRQLINE_LOW, 0, 0 };
    const u64 pu41[]  = { 1, 41, HC_IRQLINE_PULSE, 0, 0 };
    const u64 hi40[]  = { 1, 40, HC_IRQLINE_HIGH, 0, 0 };
    const u64 zero[]  = { 0, 0, 0, 0, 0 };
    u64 ret = 0;
    enum vcpu_state save0 = vm[1].vcpu[0].state;
    enum vcpu_state save1 = vm[1].vcpu[1].state;

    TEST_ASSERT(hypercall_dispatch(&vm[0], 0x0400U, pulse, &ret) == HC_ENOSYS);
    /* ABI 1.10: INJECT_MSI, Service VM only, never to itself;
     * the arch's answers map one to one. */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI, zero, &ret) == HC_EINVAL);
    {
        const u64 msi[] = { 1, 0x08090040ULL, 7, 0x08, 0 };
        const u64 msi_nodev[] = { (u64)NR_VMS, 0x08090040ULL, 7, 0x08, 0 };

        TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_INJECT_MSI, msi, &ret) == HC_EPERM);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI, msi_nodev, &ret) == HC_ENODEV);
        msi_rc = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI, msi, &ret) == HC_OK &&
                    msi_args[0] == 0x08090040ULL && msi_args[1] == 7 && msi_args[2] == 8);
        msi_rc = VM_MSI_ENODEV;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI, msi, &ret) == HC_ENODEV);
        msi_rc = VM_MSI_EINVAL;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI, msi, &ret) == HC_EINVAL);
        msi_rc = VM_MSI_ENOSYS;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI, msi, &ret) == HC_ENOSYS);
        vm[1].vcpu[0].state = VCPU_OFF;
        vm[1].vcpu[1].state = VCPU_OFF;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI, msi, &ret) == HC_ENODEV);
        vm[1].vcpu[0].state = save0;
        vm[1].vcpu[1].state = save1;
    }

    injected_intid = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, pulse, &ret) == HC_OK);
    TEST_ASSERT(injected_intid == 40);
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_IRQLINE, pulse, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, sgi, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, over, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, nodev, &ret) == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, badop, &ret) == HC_EINVAL);
    /* a 64-bit line number is not truncated into a valid one. */
    {
        const u64 wide[] = { 1, 0x100000028ULL, HC_IRQLINE_PULSE, 0, 0 };
        injected_intid = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, wide, &ret) == HC_EINVAL);
        TEST_ASSERT(injected_intid == 0);
    }

    /* Level: the first HIGH claims 41 as a level line and delivers once;
     * HIGH again does not; LOW then HIGH delivers again. A pulse on a level
     * line, or a level op on the edge line 40, is a caller error. */
    injected_intid = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, hi41, &ret) == HC_OK);
    TEST_ASSERT(injected_intid == 41);
    injected_intid = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, hi41, &ret) == HC_OK);
    TEST_ASSERT(injected_intid == 0);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, lo41, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, hi41, &ret) == HC_OK);
    TEST_ASSERT(injected_intid == 41);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, pu41, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, hi40, &ret) == HC_EINVAL);

    /* A target with every vCPU off is not a delivery target. */
    vm[1].vcpu[0].state = VCPU_OFF;
    vm[1].vcpu[1].state = VCPU_OFF;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE, pulse, &ret) == HC_ENODEV);
    vm[1].vcpu[0].state = save0;   /* later cases expect the authored states */
    vm[1].vcpu[1].state = save1;
}

/* only the Service VM throttles, only another VM that exists and is
 * not EMPTY, only up to one second; the interval lands in the target's virq
 * table in counter units (here a 1 MHz counter: one per microsecond). */
static void test_setup_sbuf(void)
{
    const u64 a[5] = { 1ULL << 32, 1, 0x40001000ULL, 0, 0 };
    u64 ret = 0xDEADBEEFULL;

    /* Service VM only; refused before anything is looked at. */
    sbuf_vm = NULL;
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_SETUP_SBUF, a, &ret) == HC_EPERM);
    TEST_ASSERT(sbuf_vm == NULL && ret == 0xDEADBEEFULL);
    /* The arguments go through whole (sbuf_setup checks all 64 bits). */
    sbuf_rc = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_SETUP_SBUF, a, &ret) == HC_OK);
    TEST_ASSERT(sbuf_vm == &vm[0] && sbuf_args[0] == 1ULL << 32 &&
                sbuf_args[1] == 1U && sbuf_args[2] == 0x40001000ULL);
    TEST_ASSERT(ret == (HC_SBUF_STOPPED | 7U));
    /* Refused: EINVAL, the answer word untouched. */
    sbuf_rc = -1;
    ret = 0xDEADBEEFULL;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_SETUP_SBUF, a, &ret) == HC_EINVAL);
    TEST_ASSERT(ret == 0xDEADBEEFULL);

    /* Every call is a trace event: the caller's vmid and the number,
     * refused and unknown ones included. */
    TEST_ASSERT(traced_id == TRACE_VMEXIT_VMCALL && traced_e == 0U &&
                traced_f == HC_SETUP_SBUF);
    (void)hypercall_dispatch(&vm[1], HC_NR(7, 7), a, &ret);
    TEST_ASSERT(traced_e == 1U && traced_f == HC_NR(7, 7));
}

static void test_irq_throttle(void)
{
    const u64 on[]    = { 1, 500, 0, 0, 0 };
    const u64 off[]   = { 1, 0, 0, 0, 0 };
    const u64 max[]   = { 1, HC_IRQ_THROTTLE_MAX_US, 0, 0, 0 };
    const u64 over[]  = { 1, HC_IRQ_THROTTLE_MAX_US + 1U, 0, 0, 0 };
    const u64 self[]  = { 0, 500, 0, 0, 0 };
    const u64 nodev[] = { (u64)NR_VMS, 500, 0, 0, 0 };
    const u64 wide[]  = { 0x10001ULL, 500, 0, 0, 0 };
    u64 ret = 0;

    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_VM_IRQ_THROTTLE, (const u64[]){2, 500, 0, 0, 0},
                                   &ret) == HC_EPERM);
    TEST_ASSERT(vm[2].virq.thr_period == 0);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, self, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, nodev, &ret) == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, wide, &ret) == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, over, &ret) == HC_EINVAL);
    TEST_ASSERT(vm[0].virq.thr_period == 0 && vm[1].virq.thr_period == 0);

    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, on, &ret) == HC_OK);
    TEST_ASSERT(vm[1].virq.thr_period == 500);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, max, &ret) == HC_OK);
    TEST_ASSERT(vm[1].virq.thr_period == HC_IRQ_THROTTLE_MAX_US);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, off, &ret) == HC_OK);
    TEST_ASSERT(vm[1].virq.thr_period == 0);

    /* An EMPTY slot keeps no throttle for its next guest. */
    vm[1].lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, on, &ret) == HC_EINVAL);
    TEST_ASSERT(vm[1].virq.thr_period == 0);
    vm[1].lc = VM_LC_STARTED;
}

/* the Service VM drives the passthrough table through two calls;
 * the arch hooks are this file's stubs (bind accepts everything). */
static void test_ptdev(void)
{
    const u64 as[]     = { 1, 100, 46, 1, 0 };
    const u64 rel[]    = { 1, 100, 0, 0, 0 };
    const u64 flags[]  = { 1, 101, 47, 2, 0 };
    const u64 bigp[]   = { 1, (u64)IRQ_OWNER_MAX, 47, 0, 0 };
    const u64 widep[]  = { 1, 0x100000064ULL, 47, 0, 0 };
    const u64 bigv[]   = { 1, 101, (u64)VIRQ_MAX, 0, 0 };
    const u64 nodev[]  = { (u64)NR_VMS, 101, 47, 0, 0 };
    const u64 widev[]  = { 0x10001ULL, 101, 47, 0, 0 };
    const u64 line[]   = { 1, 101, 46, 0, 0 };   /* VM1 line 46 is taken */
    const u64 wrong[]  = { 0, 100, 0, 0, 0 };    /* bound to VM1, not VM0 */
    const u64 self[]   = { 0, 102, 48, 0, 0 };
    const u64 selfrel[] = { 0, 102, 0, 0, 0 };
    u64 ret = 0;

    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_PTDEV_ASSIGN, as, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_PTDEV_RELEASE, rel, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, flags, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, bigp, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, widep, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, bigv, &ret) == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, nodev, &ret) == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, widev, &ret) == HC_EINVAL);
    {   /* PCI: a2 the function, a3 0, level too; the arch picks the lines */
        const u64 pci[]    = { 1, 0x300, 0, HC_PTDEV_PCI | HC_PTDEV_LEVEL, 0 };
        const u64 pcivq[]  = { 1, 0x300, 38, HC_PTDEV_PCI | HC_PTDEV_LEVEL, 0 };
        const u64 pciedg[] = { 1, 0x300, 0, HC_PTDEV_PCI, 0 };
        const u64 unk[]    = { 1, 101, 47, 4, 0 };

        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, pcivq, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, pciedg, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, unk, &ret) == HC_EINVAL);
        TEST_ASSERT(n_intx_calls == 0U);
        dev_rc = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, pci, &ret) == HC_OK &&
                    n_intx_calls == 1U && dev_vm == &vm[1] && dev_id == 0x300U);
        dev_rc = VM_DEV_ENODEV;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, pci, &ret) == HC_ENODEV);
        dev_rc = VM_DEV_EINVAL;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, pci, &ret) == HC_EINVAL);
        dev_rc = 0;
        {   /* a BDF past the lines (bus 4 up) is still a device id */
            const u64 bus4[] = { 1, 0x400, 0, HC_PTDEV_PCI | HC_PTDEV_LEVEL, 0 };
            const u64 big[]  = { 1, 0x10000, 0, HC_PTDEV_PCI | HC_PTDEV_LEVEL, 0 };

            TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, bus4, &ret) == HC_OK && dev_id == 0x400U);
            TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, big, &ret) == HC_EINVAL &&
                        n_intx_calls == 4U);
        }
        TEST_ASSERT(irq_owner_query(100) == IRQ_OWNER_UNASSIGNED);  /* nothing of its own bound */
    }

    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, as, &ret) == HC_OK);
    TEST_ASSERT(irq_owner_query(100) == (IRQ_OWNER_USER_VM | (1ULL << 8)));
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, as, &ret) == HC_EINVAL);
    /* A taken virtual line refuses the bind and rolls the physical claim back. */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, line, &ret) == HC_EINVAL);
    TEST_ASSERT(irq_owner_query(101) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, wrong, &ret) == HC_EINVAL);
    TEST_ASSERT(irq_owner_query(100) == (IRQ_OWNER_USER_VM | (1ULL << 8)));
    /* The Service VM may bind a line of its own; it owns it as SERVICE. */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, self, &ret) == HC_OK);
    TEST_ASSERT(irq_owner_query(102) == IRQ_OWNER_SERVICE);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, selfrel, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel, &ret) == HC_OK);
    TEST_ASSERT(irq_owner_query(100) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel, &ret) == HC_EINVAL);
    /* an EMPTY slot has no configuration to route to, and no
     * destroy would ever release the binding. */
    vm[1].lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, as, &ret) == HC_EINVAL);
    TEST_ASSERT(irq_owner_query(100) == IRQ_OWNER_UNASSIGNED);
    vm[1].lc = VM_LC_STARTED;
}

/* a line released from a VM that may still list it HW=1 goes to another
 * VM only once each vCPU of it running has checked (pt_seen); back to the
 * same VM, or once that VM is destroyed, at once. */
static void test_ptdev_drain(void)
{
    const struct vm saved = vm[1];
    struct vcpu *v = &vm[1].vcpu[0];        /* RUNNABLE, current on pCPU 0 */
    const u64 to1[]  = { 1, 110, 50, 1, 0 };
    const u64 to2[]  = { 2, 110, 50, 1, 0 };
    const u64 rel1[] = { 1, 110, 0, 0, 0 };
    const u64 rel2[] = { 2, 110, 0, 0, 0 };
    const u64 g[5]   = { 1, 0, 0, 0, 0 };
    u64 ret = 0;

    percpu[vm_configs[1].vcpu_pcpu[0]].cur_vcpu = v;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to1, &ret) == HC_OK);
    n_settle = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel1, &ret) == HC_OK);
    TEST_ASSERT(n_settle == 1U && settle_vm == &vm[1] && settle_gen == vm[1].pt_gen);  /* asked to check */
    /* VM1's vCPU has not: VM2 must wait, nothing claimed; the caller is
     * asked to check again first (it may be that very vCPU) */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_EBUSY);
    TEST_ASSERT(n_settle == 2U && settle_vm == &vm[1]);
    TEST_ASSERT(irq_owner_query(110) == IRQ_OWNER_UNASSIGNED);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_EBUSY);
    /* back to VM1 at once: its old copy is its own line's */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to1, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel1, &ret) == HC_OK);
    v->pt_seen = vm[1].pt_gen - 1U;                         /* the release before */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_EBUSY);
    v->pt_seen = vm[1].pt_gen;                              /* checked since */
    n_settle = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_OK);
    TEST_ASSERT(irq_owner_query(110) == (IRQ_OWNER_USER_VM | (2ULL << 8)));
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel2, &ret) == HC_OK);
    TEST_ASSERT(n_settle == 2U && settle_vm == &vm[2]);
    /* VM2's vCPUs run nowhere: VM1 has it at once */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to1, &ret) == HC_OK);

    /* not current, or OFF: nothing to wait for (it checks at its load) */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel1, &ret) == HC_OK);
    percpu[vm_configs[1].vcpu_pcpu[0]].cur_vcpu = NULL;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel2, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to1, &ret) == HC_OK);
    percpu[vm_configs[1].vcpu_pcpu[0]].cur_vcpu = v;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel1, &ret) == HC_OK);
    v->state = VCPU_OFF;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel2, &ret) == HC_OK);
    v->state = VCPU_RUNNABLE;

    /* the count wraps */
    vm[1].pt_gen = v->pt_seen = 0xFFFFFFFFU;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to1, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel1, &ret) == HC_OK);
    TEST_ASSERT(vm[1].pt_gen == 0U);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_EBUSY);

    /* Destroy, then at once the line to another VM: no wait, for a line it
     * held (111) nor for one it released unchecked before (110). The DM's
     * PCI INTx path gives no EBUSY back to retry on. */
    {
        const u64 as111[] = { 1, 111, 51, 1, 0 };
        const u64 to2b[]  = { 2, 111, 51, 1, 0 };

        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, as111, &ret) == HC_OK);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_PAUSE, g, &ret) == HC_OK);
        for (u32 p = 0; p < NR_CPUS; p++)
            vm[1].pause_ack[p] = vm[1].pause_state;
        destroy_rc = VM_LC_OK;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_DESTROY, g, &ret) == HC_OK);
        destroy_rc = VM_LC_ENOSYS;
        TEST_ASSERT(vm[1].lc == VM_LC_EMPTY);
        v->state = VCPU_RUNNABLE;           /* as if its pCPU had not yet switched */
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2b, &ret) == HC_OK);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN, to2, &ret) == HC_OK);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE,
                                       (const u64[]){ 2, 111, 0, 0, 0 }, &ret) == HC_OK);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE, rel2, &ret) == HC_OK);
    }
    percpu[vm_configs[1].vcpu_pcpu[0]].cur_vcpu = NULL;
    vm[1] = saved;
    n_quiesce = 0;                          /* the destroy's */
}

/* Service VM only, never on itself, only a CREATED target; the
 * arch's answer comes back as the matching HC_* code. */
static void test_dev(void)
{
    const u64 a[5] = { 1, 0x09030000ULL, 0, 0, 0 };
    u64 ret = 0;
    u32 lc = vm[1].lc;

    n_dev_calls = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_DEV_ASSIGN, a, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(&vm[1], HC_DEV_DEASSIGN, a, &ret) == HC_EPERM);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_ASSIGN, (const u64[]){0, 1, 0, 0, 0}, &ret)
                == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_ASSIGN, (const u64[]){(u64)NR_VMS, 1, 0, 0, 0},
                                   &ret) == HC_ENODEV);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_ASSIGN, (const u64[]){0x10001ULL, 1, 0, 0, 0},
                                   &ret) == HC_ENODEV);
    for (u32 st = VM_LC_EMPTY; st <= VM_LC_STARTED; st += 2) {   /* EMPTY, STARTED */
        vm[1].lc = st;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_ASSIGN, a, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_DEASSIGN, a, &ret) == HC_EINVAL);
    }
    TEST_ASSERT(n_dev_calls == 0);                  /* the arch never asked */

    vm[1].lc = VM_LC_CREATED;
    dev_rc = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_ASSIGN, a, &ret) == HC_OK);
    TEST_ASSERT(n_dev_calls == 1 && dev_vm == &vm[1] && dev_id == 0x09030000ULL && dev_assigned);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_DEASSIGN, a, &ret) == HC_OK);
    TEST_ASSERT(n_dev_calls == 2 && !dev_assigned);
    const int codes[] = { VM_DEV_ENODEV, VM_DEV_EPERM, VM_DEV_EBUSY, VM_DEV_EINVAL };
    const s64 want[] = { HC_ENODEV, HC_EPERM, HC_EBUSY, HC_EINVAL };
    for (u32 i = 0; i < 4; i++) {
        dev_rc = codes[i];
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_ASSIGN, a, &ret) == want[i]);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_DEV_DEASSIGN, a, &ret) == want[i]);
    }
    dev_rc = 0;
    vm[1].lc = lc;
}

/* An OP-TEE client that ran since it registered may have handed OP-TEE
 * its RAM's PAs, which OP-TEE uses until VM_DESTROYED: while it is STARTED
 * (paused), MEM_REGION refuses with EBUSY whatever would take a RAM page
 * back or change it -- UNMAP, a MAP over it, a PROTECT that lowers it --
 * and the tables are not touched. Its PCI MMIO window (an ivshmem BAR)
 * stays free; a CREATED client (never run, or reset: OP-TEE forgot its
 * last guest) is mapped as before, and so is a VM no longer a client. */
static void stop2(struct vm *vm2)
{
    u64 ret = 0;

    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_PAUSE, (const u64[]){ 2, 0, 0, 0, 0 }, &ret) == HC_OK);
    for (u32 p = 0; p < NR_CPUS; p++)
        vm2->pause_ack[p] = vm2->pause_state;
}

static void test_mem_region_tee(void)
{
    struct vm *service = &vm[0], *vm2 = &vm[2];
    const u64 rwx = (u64)(VM_MEM_R | VM_MEM_W | VM_MEM_X) << 2;
    const u64 tee[5] = { 2, 0x0201, 2, HC_AFFINITY_TEE, 0 };
    const u64 win[5] = { 2, 0x10000000ULL, 0x2F000000ULL, 0, 0 };
    const u64 ram_map[5] = { 2, HC_MEM_OP_MAP | rwx, 0x40000000ULL, 0x40001000ULL, 0x2000ULL };
    const u64 ram_unmap[5] = { 2, HC_MEM_OP_UNMAP, 0x40001000ULL, 0, 0x1000ULL };
    const u64 edge_unmap[5] = { 2, HC_MEM_OP_UNMAP, 0x3FFFF000ULL, 0, 0x2000ULL };   /* its first page */
    const u64 ram_over[5] = { 2, HC_MEM_OP_MAP | rwx, 0x40000000ULL, 0x40008000ULL, 0x1000ULL };
    const u64 ram_ro[5] = { 2, HC_MEM_OP_PROTECT | ((u64)VM_MEM_R << 2), 0x40000000ULL, 0, 0x1000ULL };
    const u64 bar_map[5] = { 2, HC_MEM_OP_MAP | rwx, 0x10100000ULL, 0x40002000ULL, 0x1000ULL };
    const u64 bar_unmap[5] = { 2, HC_MEM_OP_UNMAP, 0x10100000ULL, 0, 0x1000ULL };
    const u64 g[5] = { 2, 0, 0, 0, 0 };
    u64 ret = 0;

    mem_region_rc = 0;
    tee_rc = VM_LC_OK;
    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, g, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_MMIO_WINDOW, win, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_OK && vm2->config->tee);
    /* CREATED: the device model maps its RAM after the affinity */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_map, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_OK);
    stop2(vm2);
    /* started, paused and quiesced: RAM refused, nothing reaches the tables */
    mem_log_n = 0;
    iommu_call = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_unmap, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, edge_unmap, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_over, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_ro, &ret) == HC_EBUSY);
    TEST_ASSERT(mem_log_n == 0 && iommu_call == 0);
    /* its BAR moves as before */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, bar_map, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, bar_unmap, &ret) == HC_OK);
    TEST_ASSERT(mem_log_n == 2 && iommu_call == 'u' && iommu_ipa == 0x10100000ULL);
    /* the window's edges: its last page is RAM, so is a range that wraps
     * onto it; the pages either side of it are not RAM -- nor in the PCI
     * window, so UNMAP refuses them as MAP does */
    mem_log_n = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, HC_MEM_OP_UNMAP, 0x400FF000ULL, 0, 0x1000ULL }, &ret)
                == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, HC_MEM_OP_UNMAP, 0xFFFFFFFFFFFFF000ULL, 0, 0x40002000ULL },
                                   &ret) == HC_EBUSY);
    TEST_ASSERT(mem_log_n == 0);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, HC_MEM_OP_UNMAP, 0x3FFFF000ULL, 0, 0x1000ULL }, &ret)
                == HC_EINVAL);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, HC_MEM_OP_UNMAP, 0x40100000ULL, 0, 0x1000ULL }, &ret)
                == HC_EINVAL);
    TEST_ASSERT(mem_log_n == 0);
    /* reset: CREATED, OP-TEE's partition renewed -- RAM free until it runs */
    vm2->vcpu[0].launched = true;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESET, g, &ret) == HC_OK && vm2->lc == VM_LC_CREATED);
    TEST_ASSERT(vm2->config->tee);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_unmap, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION,
                                   (const u64[]){ 2, HC_MEM_OP_MAP | rwx, 0x40001000ULL, 0x40001000ULL,
                                                  0x1000ULL }, &ret) == HC_OK);
    /* the TEE let go: started again, its RAM is the device model's to edit */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, 0, 0 }, &ret) == HC_OK && !vm2->config->tee);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_OK);
    stop2(vm2);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_unmap, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_ro, &ret) == HC_OK);
    /* a client again, then destroyed (its slot EMPTY) and created anew:
     * not a client, nothing refused */
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, g, &ret) == HC_OK);
    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, g, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY, tee, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_OK);
    stop2(vm2);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_unmap, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, g, &ret) == HC_OK);
    vm2->lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_CREATE, g, &ret) == HC_OK && !vm2->config->tee);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_SET_AFFINITY,
                                   (const u64[]){ 2, 0x0201, 2, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_OK);
    stop2(vm2);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ram_unmap, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, g, &ret) == HC_OK);   /* running again */
}

/* The arch's OP-TEE clients (arm64 vm.c): the Service VM, a device-model
 * one (vm_config.tee) and a static one its board makes a client
 * (vm_config_arch.tee_client), here VM1 while static_client is set. */
static bool static_client;

bool vm_tee_client(const struct vm *m)
{
    return vm_is_service(m) || m->config->tee || (static_client && m->id == 1U);
}

static void pause1(void)
{
    u64 ret = 0;

    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_PAUSE, (const u64[]){ 1, 0, 0, 0, 0 }, &ret) == HC_OK);
    for (u32 p = 0; p < NR_CPUS; p++)
        vm[1].pause_ack[p] = vm[1].pause_state;
}

/* A static client is refused as a device-model one is: no vm_config.tee,
 * yet OP-TEE may hold its RAM's PAs as well. The way in too: while it is
 * CREATED (reset) the Service VM may put a page of its own into the
 * client's RAM window; once the client ran it may have registered that
 * page with OP-TEE, so the page cannot be taken back. A static VM that
 * is no client keeps its freedom. */
static void test_mem_region_static_tee(void)
{
    struct vm *service = &vm[0], *vm1 = &vm[1];
    const u64 rw = (u64)(VM_MEM_R | VM_MEM_W) << 2;
    const u64 unmap[5] = { 1, HC_MEM_OP_UNMAP, 0x01000000ULL, 0, 0x1000ULL };
    const u64 ro[5] = { 1, HC_MEM_OP_PROTECT | ((u64)VM_MEM_R << 2), 0x01000000ULL, 0, 0x1000ULL };
    const u64 give[5] = { 1, HC_MEM_OP_MAP | rw, 0x01000000ULL, 0x40003000ULL, 0x1000ULL };
    const u64 g[5] = { 1, 0, 0, 0, 0 };
    u64 ret = 0;

    mem_region_rc = 0;
    static_client = true;
    TEST_ASSERT(vm1->lc == VM_LC_STARTED && !vm1->config->tee &&
                vm1->config->load_order != VM_LOAD_POST_LAUNCHED);
    pause1();
    mem_log_n = 0;
    iommu_call = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, unmap, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ro, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, give, &ret) == HC_EBUSY);
    TEST_ASSERT(mem_log_n == 0 && iommu_call == 0);

    /* reset (paused): CREATED, OP-TEE forgot it; the Service VM's page goes in */
    vm1->vcpu[0].launched = true;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESET, g, &ret) == HC_OK && vm1->lc == VM_LC_CREATED);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, give, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_START, g, &ret) == HC_OK);
    /* it ran, registered the page; paused, the page cannot come back */
    pause1();
    mem_log_n = 0;
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, unmap, &ret) == HC_EBUSY);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, ro, &ret) == HC_EBUSY);
    TEST_ASSERT(mem_log_n == 0);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, g, &ret) == HC_OK);

    /* no client: as before */
    static_client = false;
    pause1();
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, unmap, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_MEM_REGION, give, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(service, HC_VM_RESUME, g, &ret) == HC_OK);
    TEST_ASSERT(vm1->lc == VM_LC_STARTED);
}

/* One MEM_REGION, `who` having a device: its answer; whether it reached the
 * tables (else nothing at all changed) and was recorded as read-only RAM. */
static bool ro_call(const struct vm *who, const u64 a[5], s64 want, bool recorded)
{
    u64 ret = 0;
    s64 rc;
    bool ok;

    iommu_owner = who;
    mem_log_n = 0;
    iommu_call = 0;
    ro_vm = NULL;
    n_ro = 0;
    rc = hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, a, &ret);
    iommu_owner = NULL;
    ok = rc == want && (mem_log_n != 0U) == (want == HC_OK) && (want == HC_OK || iommu_call == 0) &&
         n_ro == (recorded ? 1U : 0U) && ro_vm == (recorded ? &vm[a[0]] : NULL);
    if (!ok)
        printf("  VM%u op %u prot 0x%x 0x%lx+0x%lx, device of VM%d (-1: none): %ld, want %ld; %u arch calls; "
               "recorded %u times, want %u\n", (unsigned)a[0], (unsigned)(a[1] & 3U), (unsigned)(a[1] >> 2),
               (unsigned long)a[2], (unsigned long)a[4], who == NULL ? -1 : (int)who->id, (long)rc,
               (long)want, (unsigned)mem_log_n, (unsigned)n_ro, recorded ? 1U : 0U);
    return ok;
}

/* A device writes all of its VM's RAM, so a page of it the VM may only read
 * and a device exclude each other: MEM_REGION refuses the page while the
 * VM has a device, before anything changed, and records the one it made,
 * which iommu_assign then refuses the VM for. */
static void test_mem_region_ro_device(void)
{
    const u64 r = (u64)VM_MEM_R << 2, x = (u64)VM_MEM_X << 2, w = (u64)VM_MEM_W << 2;
    const u64 g[5] = { 2, 0, 0, 0, 0 };
    /* DM-launched VM2: RAM 0x40000000+0x100000; a PCI window over the RAM's
     * first two pages and what is below, so that a call may span its edge */
    const u64 win[5] = { 2, 0x3FF00000ULL, 0x102000ULL, 0, 0 };
    /* static VM1: RAM 0x01000000+0x1000 */
    const struct { const char *what; u64 vmid, op, ipa, len; bool ram; } c[] = {
        { "a page",                    2, HC_MEM_OP_MAP,     0x40000000ULL, PG, true },
        { "a page",                    2, HC_MEM_OP_PROTECT, 0x40000000ULL, PG, true },
        { "the last page",             2, HC_MEM_OP_MAP,     0x400FF000ULL, PG, true },
        { "the last page",             2, HC_MEM_OP_PROTECT, 0x400FF000ULL, PG, true },
        { "all of it",                 2, HC_MEM_OP_PROTECT, 0x40000000ULL, 0x100000ULL, true },
        { "into it from below",        2, HC_MEM_OP_MAP,     0x3FFFF000ULL, 2U * PG, true },
        { "into it from below",        2, HC_MEM_OP_PROTECT, 0x3FFFF000ULL, 2U * PG, true },
        { "the page below",            2, HC_MEM_OP_MAP,     0x3FFFF000ULL, PG, false },
        { "the page below",            2, HC_MEM_OP_PROTECT, 0x3FFFF000ULL, PG, false },
        { "a static VM's",             1, HC_MEM_OP_MAP,     0x01000000ULL, PG, true },
        { "a static VM's",             1, HC_MEM_OP_PROTECT, 0x01000000ULL, PG, true },
        { "a static VM's, from below", 1, HC_MEM_OP_PROTECT, 0x00FFF000ULL, 2U * PG, true },
        { "a static VM's, past it",    1, HC_MEM_OP_PROTECT, 0x01000000ULL, 2U * PG, true },
        { "a static VM's, around it",  1, HC_MEM_OP_MAP,     0x00FFF000ULL, 3U * PG, true },
        { "below a static VM's",       1, HC_MEM_OP_MAP,     0x00FFF000ULL, PG, false },
        { "above a static VM's",       1, HC_MEM_OP_PROTECT, 0x01001000ULL, PG, false },
    };
    u64 ret = 0;

    mem_region_rc = 0;
    vm[2].lc = VM_LC_EMPTY;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_CREATE, g, &ret) == HC_OK);
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_SET_MMIO_WINDOW, win, &ret) == HC_OK);
    pause1();
    for (u32 i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        const struct vm *m = &vm[c[i].vmid], *other = &vm[3U - c[i].vmid];
        const u64 src = c[i].op == HC_MEM_OP_MAP ? 0x40004000ULL : 0U;
        const u64 ro[5] = { c[i].vmid, c[i].op | r, c[i].ipa, src, c[i].len };
        const u64 rox[5] = { c[i].vmid, c[i].op | r | x, c[i].ipa, src, c[i].len };
        const u64 rw[5] = { c[i].vmid, c[i].op | r | w, c[i].ipa, src, c[i].len };
        const u64 wc[5] = { c[i].vmid, c[i].op | r | w | (u64)VM_MEM_WC << 2, c[i].ipa, src, c[i].len };
        const u64 dv[5] = { c[i].vmid, c[i].op | r | w | (u64)VM_MEM_DEVICE << 2, c[i].ipa, src, c[i].len };
        const u64 un[5] = { c[i].vmid, HC_MEM_OP_UNMAP, c[i].ipa, 0, c[i].len };
        int failed = tests_failed;

        TEST_ASSERT(ro_call(m, ro, c[i].ram ? HC_EBUSY : HC_OK, false));
        TEST_ASSERT(ro_call(m, rox, c[i].ram ? HC_EBUSY : HC_OK, false));
        /* the same call when it has none, or only another VM has */
        TEST_ASSERT(ro_call(NULL, ro, HC_OK, c[i].ram));
        TEST_ASSERT(ro_call(other, ro, HC_OK, c[i].ram));
        /* writable of any memory type, or taken back: nothing to refuse */
        TEST_ASSERT(ro_call(m, rw, HC_OK, false));
        TEST_ASSERT(ro_call(m, wc, HC_OK, false));
        TEST_ASSERT(ro_call(m, dv, HC_OK, false));
        TEST_ASSERT(ro_call(m, un, HC_OK, false));
        if (tests_failed != failed)
            printf("  read-only RAM and a device: %s\n", c[i].what);
    }
    /* a call that failed made no read-only page: nothing recorded */
    for (u32 vmid = 1; vmid <= 2U; vmid++) {
        const u64 ipa = vm_configs[vmid].mem_base;
        const u64 pr[5] = { vmid, HC_MEM_OP_PROTECT | r, ipa, 0, PG };
        const u64 mp[5] = { vmid, HC_MEM_OP_MAP | r, ipa, 0x40004000ULL, 2U * PG };

        n_ro = 0;
        mem_region_rc = VM_MEM_EINVAL;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, pr, &ret) == HC_EINVAL);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, mp, &ret) == HC_EINVAL);
        mem_region_rc = VM_MEM_EBUSY;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, pr, &ret) == HC_EBUSY);
        mem_region_rc = 0;
        gpa_scatter = true;                     /* two runs: the second fails, the first is undone */
        mem_fail_call = 2;
        mem_log_n = 0;
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_MEM_REGION, mp, &ret) == HC_EBUSY);
        TEST_ASSERT(mem_log_n == 3U && mem_region_op == HC_MEM_OP_UNMAP);
        mem_fail_call = 0;
        gpa_scatter = false;
        TEST_ASSERT(n_ro == 0U);
    }
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_RESUME, (const u64[]){ 1, 0, 0, 0, 0 }, &ret) == HC_OK);
    vm[2].lc = VM_LC_EMPTY;                     /* the window goes with it */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_CREATE, g, &ret) == HC_OK);
    vm[2].lc = VM_LC_STARTED;
}

static bool held(const struct spinlock *l)
{
    return __atomic_load_n(&l->next, __ATOMIC_RELAXED) !=
           __atomic_load_n(&l->owner, __ATOMIC_RELAXED);
}

/* One thread: a reset or destroy another pCPU makes inside a call that
 * holds the VM's lifecycle lock, or the lock it shuts the device model's
 * lines out with, would wait for it, so it runs after. */
static bool lc_held(const struct vm *m)
{
    return held(&m->lc_lock) || held(&m->irq_lock);
}

static bool reset_late;

static void reset_vm1(void)
{
    u64 ret = 0;

    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_RESET, (const u64[]){ 1, 0, 0, 0, 0 }, &ret) == HC_OK);
}

/* another pCPU resets VM1 inside the call, once */
static void reset_vm1_once(struct vm *m)
{
    if (m != &vm[1])
        return;
    race_hook = NULL;
    if (lc_held(m))
        reset_late = true;
    else
        reset_vm1();
}

static void stop_vm1(void)
{
    u64 ret = 0;

    author_vms();
    destroy_rc = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_PAUSE, (const u64[]){ 1, 0, 0, 0, 0 }, &ret) == HC_OK);
    for (u32 p = 0; p < NR_CPUS; p++)
        vm[1].pause_ack[p] = vm[1].pause_state;
}

/* IRQLINE checks that a vCPU is on and then drives the line, with no
 * lifecycle lock between: a reset (or destroy) that lands in between has
 * already released the device model's lines (dm_lines_off), and the line
 * is then claimed and raised again on the reset VM, which boots with it
 * asserted. The call must take effect before the reset or not at all. */
static void test_irqline_races_reset(void)
{
    u64 ret = 0;

    stop_vm1();
    injected_intid = 0;
    reset_late = false;
    race_hook = reset_vm1_once;
    (void)hypercall_dispatch(&vm[0], HC_VM_IRQLINE,
                             (const u64[]){ 1, 40, HC_IRQLINE_HIGH, 0, 0 }, &ret);
    race_hook = NULL;
    if (reset_late) {
        reset_vm1();
        injected_intid = 0;     /* delivered before the reset, which clears it */
    }
    TEST_ASSERT(vm[1].lc == VM_LC_CREATED);
    TEST_ASSERT(vm[1].virq.line[40].owner != VIRQ_SRC_DM);
    TEST_ASSERT(injected_intid != 40U);         /* nothing into the reset vCPU */
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_START, (const u64[]){ 1, 0, 0, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(vm[1].virq.line[40].asserted == 0U);
}

/* INJECT_MSI: the same window. The arch is asked to deliver to a VM a
 * reset has already put back to CREATED, every vCPU OFF. */
static void test_inject_msi_races_reset(void)
{
    u64 ret = 0;
    s64 rc;

    stop_vm1();
    msi_rc = 0;
    msi_live = true;
    reset_late = false;
    race_hook = reset_vm1_once;
    rc = hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI,
                            (const u64[]){ 1, 0x08090040ULL, 0, 0, 0 }, &ret);
    race_hook = NULL;
    if (reset_late)
        reset_vm1();
    TEST_ASSERT(vm[1].lc == VM_LC_CREATED);
    TEST_ASSERT(rc != HC_OK || msi_live);
}

static s64 mid_line, mid_msi;
static bool mid_bad;
static u32 mid_n;
#define MID_PHYS 112U           /* a passed-through edge line, VM1's 52 */

static void dm_calls(struct vm *m)
{
    u64 ret = 0;

    mid_line = hypercall_dispatch(&vm[0], HC_VM_IRQLINE,
                                  (const u64[]){ m->id, 40, HC_IRQLINE_HIGH, 0, 0 }, &ret);
    mid_msi = hypercall_dispatch(&vm[0], HC_VM_INJECT_MSI,
                                 (const u64[]){ m->id, 0x08090040ULL, 0, 0, 0 }, &ret);
}

/* every source at once: the device model's calls, the passed-through
 * line and MSI arriving on another pCPU, the throttle's window ending
 * with a held edge. Nothing may reach the VM. */
static void sources_mid_teardown(struct vm *m)
{
    u32 n = n_msi;

    mid_n++;
    injected_intid = 0;
    dm_calls(m);
    (void)ptdev_irq(MID_PHYS);
    (void)ptdev_msi_irq(msi_bind_k);
    m->virq.thr_timer.fn(&m->virq.thr_timer);
    if (mid_line != HC_ENODEV || mid_msi != HC_ENODEV || injected_intid != 0U || n_msi != n)
        mid_bad = true;
}

static void stalled(int sig)
{
    (void)sig;
    printf("FAIL %s: a line or MSI call waited for a teardown\n", __FILE__);
    fflush(stdout);
    _exit(1);
}

/* VM1 stopped with a passed-through edge line, a passed-through MSI and
 * a throttle window holding an edge of the device model's line 42. */
static void sources_vm1(void)
{
    u64 ret = 0, pa;
    u32 pd;

    stop_vm1();
    virq_init(&vm[1]);
    msi_rc = 0;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_ASSIGN,
                                   (const u64[]){ 1, MID_PHYS, 52, 0, 0 }, &ret) == HC_OK);
    msi_bind_rc = 0;
    TEST_ASSERT(ptdev_msi_set(&vm[1], 0x0800, 0, 0x08090040ULL, 0, &pa, &pd) == 1);
    msi_bind_rc = -1;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQ_THROTTLE, (const u64[]){ 1, 500, 0, 0, 0 },
                                   &ret) == HC_OK);
    for (u32 i = 0; i < 2U; i++)
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_IRQLINE,
                                       (const u64[]){ 1, 42, HC_IRQLINE_PULSE, 0, 0 }, &ret) == HC_OK);
    TEST_ASSERT(vm[1].virq.thr_pend[1] == 1U << 10);      /* the second, held */
}

/* A reset from another pCPU inside the delivery of a passed-through
 * line, a passed-through MSI or the throttle window's held edge: the
 * delivery comes before it or not at all, never into the reset VM. */
static void test_sources_race_reset(void)
{
    u64 ret = 0;

    for (u32 i = 0; i < 3U; i++) {
        sources_vm1();
        raise_live = msi_live = true;
        reset_late = false;
        race_hook = reset_vm1_once;
        if (i == 0U)
            TEST_ASSERT(ptdev_irq(MID_PHYS));
        else if (i == 1U)
            TEST_ASSERT(ptdev_msi_irq(msi_bind_k));
        else
            vm[1].virq.thr_timer.fn(&vm[1].virq.thr_timer);
        race_hook = NULL;
        if (reset_late)
            reset_vm1();
        TEST_ASSERT(vm[1].lc == VM_LC_CREATED);         /* the delivery got that far */
        TEST_ASSERT(raise_live && msi_live);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE,
                                       (const u64[]){ 1, MID_PHYS, 0, 0, 0 }, &ret) == HC_OK);
    }
}

/* While a reset or destroy runs, from its first step on, the device
 * model's calls (an irqfd's IRQLINE, a vhost signal during pause, reset,
 * start), a passed-through device's interrupts and the throttle's window
 * end deliver nothing: the vCPUs' pending state is cleared early in
 * either, and one landing after that would reach the next guest. The
 * calls are refused at once: the teardown holds the lifecycle lock
 * through a function reset, which they must not wait on, spinning at
 * EL2. Afterwards they are taken again. */
static void test_irq_mid_teardown(void)
{
    static const u32 call[] = { HC_VM_RESET, HC_VM_DESTROY };
    const u64 g1[] = { 1, 0, 0, 0, 0 };
    u64 ret = 0;

    for (u32 i = 0; i < 2U; i++) {
        sources_vm1();
        mid_bad = false;
        mid_n = 0;
        teardown_hook = sources_mid_teardown;
        signal(SIGALRM, stalled);
        alarm(5);               /* a wait in one thread never ends */
        TEST_ASSERT(hypercall_dispatch(&vm[0], call[i], g1, &ret) == HC_OK);
        alarm(0);
        teardown_hook = NULL;
        TEST_ASSERT(mid_n >= 3U && !mid_bad);
        TEST_ASSERT(vm[1].virq.line[40].owner != VIRQ_SRC_DM && vm[1].virq.line[40].asserted == 0U);
        /* and taken again once the VM runs again */
        if (i == 1U)
            TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_CREATE, g1, &ret) == HC_OK);
        TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_START, g1, &ret) == HC_OK);
        dm_calls(&vm[1]);
        TEST_ASSERT(mid_line == HC_OK && mid_msi == HC_OK);
        injected_intid = 0;
        TEST_ASSERT(ptdev_irq(MID_PHYS) == (i == 0U) && injected_intid == (i == 0U ? 52U : 0U));
        if (i == 0U)
            TEST_ASSERT(hypercall_dispatch(&vm[0], HC_PTDEV_RELEASE,
                                           (const u64[]){ 1, MID_PHYS, 0, 0, 0 }, &ret) == HC_OK);
    }
    /* a destroy the arch refuses changes nothing: still taken */
    stop_vm1();
    destroy_rc = VM_LC_ENOSYS;
    TEST_ASSERT(hypercall_dispatch(&vm[0], HC_VM_DESTROY, g1, &ret) != HC_OK);
    dm_calls(&vm[1]);
    TEST_ASSERT(mid_line == HC_OK && mid_msi == HC_OK);
}

/*
 * Seeded random hypercalls (HCFUZZ_SEED, HCFUZZ_STEPS replay a run,
 * HCFUZZ_TRACE prints each call; real arm64 tables). An ordinary guest's call is refused -- VERSION and its own
 * QUERY aside -- and changes nothing; the Service VM's lifecycle calls
 * follow the state machine; MEM_REGION changes the tables only as its op
 * says, only inside the windows, only on a stopped VM; a refusal changes
 * nothing. Half the Service VM's calls are well formed, so each call also
 * succeeds (counted). Lifecycle calls also land inside the calls that run
 * unlocked (race_hook). At the end every VM is destroyed and created again:
 * no table page, line or interrupt kept.
 */

static u64 fz_rng;
static u32 fz_step;
static bool fz_bad, fz_raced, fz_race_ok, fz_trace;
static u32 fz_late_id, fz_late_vm;
static u8 sh_lc[NR_VMS];
static struct { u32 vm; u64 ipa, pa; } sh_map[512];
static u32 sh_n;
static bool sh_lost[NR_VMS];             /* a range too large to follow */
static u8 fz_pt[IRQ_OWNER_MAX];          /* lines a PTDEV_ASSIGN gave */

/* the first failure of each check is printed; the run goes on, so one
 * seed shows every check it breaks */
static u32 fz_seen[64], fz_nseen;
#define FZ(c) do { if (!(c)) fz_fail(__LINE__, #c); } while (0)
static u64 fz_seed;

static void fz_fail(u32 line, const char *what)
{
    fz_bad = true;
    for (u32 i = 0; i < fz_nseen; i++)
        if (fz_seen[i] == line)
            return;
    if (fz_nseen < 64U)
        fz_seen[fz_nseen++] = line;
    printf("FAIL hcfuzz seed %llu step %u line %u: %s\n", (unsigned long long)fz_seed,
           fz_step, line, what);
}

static u64 fz(u64 n)
{
    fz_rng ^= fz_rng << 13;
    fz_rng ^= fz_rng >> 7;
    fz_rng ^= fz_rng << 17;
    return n != 0U ? fz_rng % n : fz_rng;
}

static const u32 fz_ids[] = {
    HC_VERSION, HC_GUEST_DONE, HC_VM_QUERY, HC_VM_PAUSE, HC_VM_RESUME, HC_VM_CREATE,
    HC_VM_START, HC_VM_RESET, HC_VM_DESTROY, HC_VM_SET_AFFINITY, HC_VM_SET_MMIO_WINDOW,
    HC_IO_REQ_PAGE, HC_IO_REQ_DONE, HC_VM_MEM_REGION, HC_VM_GPA2HPA, HC_SETUP_SBUF,
    HC_NR(HC_MOD_IRQ, 0), HC_IRQ_OWNER_QUERY, HC_VM_IRQLINE, HC_VM_INJECT_MSI,
    HC_PTDEV_ASSIGN, HC_PTDEV_RELEASE, HC_VM_IRQ_THROTTLE, HC_DEV_ASSIGN, HC_DEV_DEASSIGN,
    HC_NR(HC_MOD_DEV, 2), 0xFFFFU,
};
#define FZ_N (sizeof(fz_ids) / sizeof(fz_ids[0]))
static unsigned fz_ok[FZ_N], fz_no[FZ_N];

static const u64 fz_vals[] = {
    0, 1, 2, 3, 4, 7, 8, 32, 40, 1019, 1020, 0xFFFF, 0x10000, 0x1000, 0x1001, 0x2000,
    0x01000000, 0x01001000, 0x40000000, 0x40001000, 0x400FF000, 0x40100000, 0x50000000,
    0x10000000, 0x2F000000, 0x0201, 0x09100000, 1ULL << 39, ~0ULL, ~0xFFFULL,
    OWN_RW, OWN_UNMAP, OWN_RO, OWN_RW | (3ULL << 5), HC_AFFINITY_TEE | HC_AFFINITY_RT,
};

static int sh_find(u32 t, u64 ipa)
{
    for (u32 k = 0; k < sh_n; k++)
        if (sh_map[k].vm == t && sh_map[k].ipa == ipa)
            return (int)k;
    return -1;
}

/* the table holds what the shadow says for this page */
static bool page_ok(u32 t, u64 ipa)
{
    u64 pa = 0;
    int k = sh_find(t, ipa), r = s2_lookup(tbl_root[t], ipa, &pa);

    return sh_lost[t] || (k < 0 ? r != 0 : r == 0 && pa == sh_map[k].pa);
}

static bool stopped_now(u32 t)
{
    bool p, q;

    vm_pause_query(&vm[t], &p, &q);
    return p && q;
}

static u64 fz_digest(void)
{
    u64 h = 1469598103934665603ULL;
#define MIX(x) do { const u8 *b_ = (const u8 *)&(x); \
    for (size_t i_ = 0; i_ < sizeof(x); i_++) h = (h ^ b_[i_]) * 1099511628211ULL; } while (0)
    for (u32 i = 0; i < (u32)NR_VMS; i++) {
        const struct vm *m = &vm[i];

        MIX(m->lc); MIX(m->pause_state); MIX(m->pause_ack); MIX(m->restart);
        MIX(m->config); MIX(*m->config); MIX(m->virq.line); MIX(m->virq.thr_period);
        MIX(m->lifeline);
        for (u32 j = 0; j < (u32)VCPUS_PER_VM; j++) {
            MIX(m->vcpu[j].state); MIX(m->vcpu[j].io_wait); MIX(m->vcpu[j].launched);
        }
    }
#undef MIX
    return h;
}

/* the arch's half of a destroy: the tables go, an empty root waits */
static void fz_tables_gone(u32 t)
{
    s2_teardown(tbl_root[t], &tbl_pool);
    sh_lost[t] = false;
    for (u32 k = 0; k < sh_n; )
        if (sh_map[k].vm == t)
            sh_map[k] = sh_map[--sh_n];
        else
            k++;
}

static s64 fz_call(struct vm *c, u32 id, const u64 a[5]);

/* a lifecycle call on t, the shadow's rule checked both ways */
static void fz_lc(u32 id, u32 t)
{
    u64 a[5] = { t, 0, 0, 0, 0 };
    bool paused, q, stop;
    s64 rc;

    vm_pause_query(&vm[t], &paused, &q);
    stop = paused && q;
    rc = fz_call(&vm[0], id, a);
    bool want = id == HC_VM_CREATE ? sh_lc[t] == VM_LC_EMPTY :
                id == HC_VM_START ? sh_lc[t] == VM_LC_CREATED :
                id == HC_VM_RESET ? sh_lc[t] == VM_LC_STARTED && stop :
                id == HC_VM_DESTROY ? sh_lc[t] == VM_LC_CREATED || (sh_lc[t] == VM_LC_STARTED && stop) :
                id == HC_VM_PAUSE ? sh_lc[t] == VM_LC_STARTED && !paused :
                sh_lc[t] == VM_LC_STARTED && paused;            /* RESUME */
    /* a post-launched start may meet a pCPU another VM holds */
    FZ(rc == HC_OK ? want : !want || (id == HC_VM_START && t == 2U));
    if (rc != HC_OK)
        return;
    if (id == HC_VM_CREATE || id == HC_VM_RESET)
        sh_lc[t] = VM_LC_CREATED;
    else if (id == HC_VM_START)
        sh_lc[t] = VM_LC_STARTED;
    else if (id == HC_VM_DESTROY) {
        sh_lc[t] = VM_LC_EMPTY;
        fz_tables_gone(t);
    }
}

/* another pCPU's Service VM thread, inside an IRQLINE or INJECT_MSI */
static void fz_race(struct vm *m)
{
    if (!fz_race_ok || m->id == 0U || fz(4) != 0U || !stopped_now(m->id))
        return;
    fz_race_ok = false;
    if (lc_held(m)) {                   /* it waits for the lock: after the call */
        fz_late_id = fz(2) != 0U ? HC_VM_RESET : HC_VM_DESTROY;
        fz_late_vm = m->id;
        return;
    }
    fz_lc(fz(2) != 0U ? HC_VM_RESET : HC_VM_DESTROY, m->id);
    fz_raced = true;                    /* after: the nested call clears it */
}

/* MEM_REGION from the Service VM: the result against the shadow */
static void fz_mem(const u64 a[5], s64 rc, bool stop_before, u8 lc_before)
{
    u32 t = (u32)a[0];
    u64 op = a[1] & 3U, ipa = a[2], len = a[4], n = len / 0x1000U;
    const struct vm_config *cfg = t < (u32)NR_VMS ? vm[t].config : NULL;
    bool aligned = ((ipa | len) & 0xFFFU) == 0U && len != 0U && ipa + len > ipa;
    u32 mapped = 0;

    /* shortcut: pages are followed for ranges of up to 16 pages (every
     * well-formed call); a larger one that succeeds (a static VM has no
     * window) stops the page checks of its VM until it is destroyed.
     * Widen if such calls should be checked page by page. */
    if (rc != HC_OK) {
        for (u64 i = 0; aligned && n <= 16U && t >= 1U && t < (u32)NR_VMS && i < n; i++)
            FZ(page_ok(t, ipa + i * 0x1000U));
        return;
    }
    FZ(t == 1U || t == 2U);
    FZ(aligned);
    if (t != 1U && t != 2U)
        return;
    if (n > 16U) {
        sh_lost[t] = true;
        return;
    }
    FZ(lc_before == VM_LC_CREATED || (lc_before == VM_LC_STARTED && stop_before));
    if (cfg->load_order == VM_LOAD_POST_LAUNCHED)
        FZ((ipa >= cfg->mem_base && ipa + len <= cfg->mem_base + cfg->mem_size) ||
           (ipa >= cfg->mmio_base && ipa + len <= cfg->mmio_base + cfg->mmio_size));
    for (u64 i = 0; i < n; i++)
        mapped += sh_find(t, ipa + i * 0x1000U) >= 0 ? 1U : 0U;
    FZ(sh_lost[t] || (op == HC_MEM_OP_MAP ? mapped == 0U : mapped == n));
    for (u64 i = 0; i < n; i++) {
        u64 at = ipa + i * 0x1000U, pa = 0;
        int k = sh_find(t, at);

        if (op == HC_MEM_OP_MAP && k < 0 && sh_n < 512U) {
            sh_map[sh_n].vm = t;
            sh_map[sh_n].ipa = at;
            sh_map[sh_n++].pa = (a[3] + i * 0x1000U) | 0x80000000ULL;
        } else if (op == HC_MEM_OP_UNMAP && k >= 0) {
            sh_map[k] = sh_map[--sh_n];
        }
        FZ(page_ok(t, at));
        /* after a failure the shadow follows the table, so one fault is
         * reported once and not again at every later check */
        k = sh_find(t, at);
        if (s2_lookup(tbl_root[t], at, &pa) == 0 && k < 0 && sh_n < 512U) {
            sh_map[sh_n].vm = t;
            sh_map[sh_n].ipa = at;
            sh_map[sh_n++].pa = pa;
        } else if (s2_lookup(tbl_root[t], at, &pa) != 0 && k >= 0) {
            sh_map[k] = sh_map[--sh_n];
        } else if (k >= 0) {
            sh_map[k].pa = pa;
        }
    }
}

/* numbers no table entry serves */
static bool fz_unknown(u32 id)
{
    return id == HC_GUEST_DONE || id == HC_NR(HC_MOD_IRQ, 0) || id == HC_NR(HC_MOD_DEV, 2) ||
           id == 0xFFFFU;
}

/* One call, checked: an ordinary guest's is refused and changes nothing;
 * a Service VM call that is refused changes nothing either, but for
 * IO_REQ_DONE, which retires the slot of a waiter that is gone. */
static s64 fz_call(struct vm *c, u32 id, const u64 a[5])
{
    u64 ret = 0, before = fz_digest();
    u8 lc_before = a[0] < (u64)NR_VMS ? vm[a[0]].lc : VM_LC_EMPTY;
    bool stop_before = a[0] < (u64)NR_VMS && stopped_now((u32)a[0]);
    u32 k = 0;

    while (fz_ids[k] != id)
        k++;
    fz_raced = false;
    fz_race_ok = id == HC_VM_IRQLINE || id == HC_VM_INJECT_MSI;
    s64 rc = hypercall_dispatch(c, id, a, &ret);
    fz_race_ok = false;
    if (fz_late_id != 0U) {
        u32 late = fz_late_id;

        fz_late_id = 0;
        fz_lc(late, fz_late_vm);
        fz_raced = true;
    }
    (rc == HC_OK ? fz_ok : fz_no)[k]++;
    if (fz_trace)
        printf("hcfuzz %u: VM%u %x(%llx %llx %llx %llx %llx) = %lld%s\n", fz_step, c->id, id,
               (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
               (unsigned long long)a[3], (unsigned long long)a[4], (long long)rc,
               fz_raced ? " raced" : "");
    if (!vm_is_service(c)) {
        FZ(rc == HC_OK ? id == HC_VERSION || (id == HC_VM_QUERY && a[0] == c->id) :
           rc == (id == HC_VM_QUERY ? (a[0] < (u64)NR_VMS ? HC_EPERM : HC_ENODEV) :
                  fz_unknown(id) ? HC_ENOSYS : HC_EPERM));
        FZ(fz_digest() == before);
    } else if (rc != HC_OK && id != HC_IO_REQ_DONE && !fz_raced) {
        FZ(fz_digest() == before);
    }
    /* an MSI the arch took reached a VM that still runs */
    if (rc == HC_OK && id == HC_VM_INJECT_MSI)
        FZ(msi_live);
    if (rc == HC_OK && id == HC_PTDEV_ASSIGN && (a[3] & HC_PTDEV_PCI) == 0U)
        fz_pt[a[1]] = 1;
    if (vm_is_service(c) && id == HC_VM_MEM_REGION && !fz_raced)
        fz_mem(a, rc, stop_before, lc_before);
    return rc;
}

/* the Service VM's well-formed arguments for id, target 1 or 2 */
static void fz_plausible(u32 id, u64 a[5])
{
    u32 t = 1U + (u32)fz(2);
    u64 base = t == 1U ? 0x01000000ULL : fz(4) != 0U ? 0x40000000ULL : 0x10000000ULL;

    a[0] = t;
    a[1] = a[2] = a[3] = a[4] = 0;
    switch (id) {
    case HC_VM_SET_AFFINITY:
        a[1] = fz(2) != 0U ? 0x0201 : 0x03;
        a[2] = a[1] == 0x03 ? 1 : 2;
        a[3] = fz(4) == 0U ? HC_AFFINITY_TEE : 0;
        break;
    case HC_VM_SET_MMIO_WINDOW: a[1] = 0x10000000ULL; a[2] = 0x2F000000ULL; break;
    case HC_VM_MEM_REGION:
        /* as the device model does: stop the VM first, mostly */
        if (fz(4) != 0U && sh_lc[t] == VM_LC_STARTED) {
            if ((vm[t].pause_state & 1U) == 0U)
                fz_lc(HC_VM_PAUSE, t);
            for (u32 p = 0; p < NR_CPUS; p++)
                vm[t].pause_ack[p] = vm[t].pause_state;
        }
        a[1] = fz(3) == 0U ? OWN_UNMAP : fz(2) != 0U ? OWN_RW : OWN_RO;
        if (sh_n != 0U && fz(2) != 0U) {        /* a page it holds */
            u32 k = (u32)fz(sh_n);

            if (sh_map[k].vm == t && fz(3) == 0U) {
                /* a MAP that ends on it: refused, after a prefix when the
                 * run splits at 2 MB -- the rollback's case */
                a[1] = OWN_RW;
                a[2] = sh_map[k].ipa - 0x1000U * (1U + fz(3));
                a[3] = 0x40000000ULL + 0x1000U * fz(64);
                a[4] = sh_map[k].ipa + 0x1000U - a[2];
                break;
            }
            if (sh_map[k].vm == t) {
                a[1] = fz(2) != 0U ? OWN_UNMAP : OWN_RO;
                a[2] = sh_map[k].ipa;
                a[3] = 0;
                a[4] = 0x1000U;
                break;
            }
        }
        /* also across a 2 MB line, where MAP splits its run */
        a[2] = base + (fz(2) != 0U ? 0x1000U * fz(8) : 0x1FE000U + 0x1000U * fz(4));
        a[3] = 0x40000000ULL + 0x1000U * fz(64);
        a[4] = 0x1000U * (1U + fz(3));
        break;
    case HC_VM_GPA2HPA: a[1] = base + 0x1000U * fz(8); break;
    case HC_IRQ_OWNER_QUERY: a[0] = 32U + fz(64); break;
    case HC_SETUP_SBUF: a[0] = fz(4); a[1] = fz(2); break;
    case HC_VM_IRQLINE: a[1] = 32U + fz(8); a[2] = fz(3); break;
    case HC_PTDEV_ASSIGN: a[1] = 40U + fz(4); a[2] = 40U + fz(4); a[3] = fz(2); break;
    case HC_PTDEV_RELEASE: a[1] = 40U + fz(4); break;
    case HC_VM_IRQ_THROTTLE: a[1] = fz(1000); break;
    default: break;
    }
}

/* the invariants between calls */
static void fz_check(void)
{
    for (u32 t = 0; t < (u32)NR_VMS; t++)
        /* only inside a reset or destroy, and after a destroy till the next create */
        FZ(!vm[t].irq_shut || (vm[t].lc == VM_LC_EMPTY && t != 0U));
    for (u32 t = 1; t < (u32)NR_VMS; t++) {
        FZ(vm[t].lc == sh_lc[t]);
        /* create, reset and destroy release the device model's lines
         * (dm_lines_off), and a VM with no vCPU on takes none */
        for (u32 i = 0; sh_lc[t] != VM_LC_STARTED && i < VIRQ_MAX; i++)
            FZ(vm[t].virq.line[i].owner != VIRQ_SRC_DM);
    }
    for (u32 k = 0; k < sh_n; k++)
        FZ(page_ok(sh_map[k].vm, sh_map[k].ipa));
}

static void test_fuzz(void)
{
    const char *s = getenv("HCFUZZ_SEED"), *n = getenv("HCFUZZ_STEPS");
    u32 steps = n != NULL ? (u32)strtoul(n, NULL, 0) : 200000U, used;

    fz_seed = s != NULL ? strtoull(s, NULL, 0) : 1U;
    fz_trace = getenv("HCFUZZ_TRACE") != NULL;
    fz_rng = fz_seed * 0x9E3779B97F4A7C15ULL + 1U;
    author_vms();
    tables = ARM_S2;
    TEST_ASSERT(pg_pool_init(&tbl_pool, tbl_mem, 64) == 0);
    tbl_root[1] = pg_pool_alloc(&tbl_pool);
    tbl_root[2] = pg_pool_alloc(&tbl_pool);
    used = tbl_pool.used;
    destroy_rc = dev_rc = msi_rc = sbuf_rc = tee_rc = 0;
    caller_ram_end = ~0ULL;
    gpa_scatter = false;
    for (u32 t = 0; t < (u32)NR_VMS; t++)
        sh_lc[t] = VM_LC_STARTED;
    race_hook = fz_race;
    for (fz_step = 0; fz_step < steps; fz_step++) {
        u32 t = 1U + (u32)fz(2), r = (u32)fz(16);
        u64 a[5];

        if (r == 0U) {                  /* its pCPUs reach their safe point */
            for (u32 p = 0; p < NR_CPUS; p++)
                vm[t].pause_ack[p] = vm[t].pause_state;
        } else if (r == 1U && sh_lc[t] == VM_LC_STARTED &&
                   vm[t].vcpu[0].state != VCPU_OFF) {   /* vCPU0 waits on the DM */
            vm[t].vcpu[0].state = VCPU_BLOCKED_IO;
            vm[t].vcpu[0].io_wait.active = true;
            io_req_page_get(t)->slot[0].processed = ACRN_IOREQ_STATE_COMPLETE;
        } else if (r < 6U) {
            static const u32 lc[] = { HC_VM_CREATE, HC_VM_START, HC_VM_RESET, HC_VM_DESTROY,
                                      HC_VM_PAUSE, HC_VM_RESUME };
            fz_lc(lc[fz(6)], t);
        } else {
            u32 id = fz_ids[fz(FZ_N)];
            struct vm *c = fz(4) == 0U ? &vm[t] : &vm[0];

            if (vm_is_service(c) && fz(2) != 0U) {
                fz_plausible(id, a);
            } else {
                for (u32 i = 0; i < 5U; i++)
                    a[i] = fz(8) != 0U ? fz_vals[fz(sizeof(fz_vals) / sizeof(fz_vals[0]))] : fz(0);
            }
            if (id == HC_VM_CREATE || id == HC_VM_START || id == HC_VM_RESET ||
                id == HC_VM_DESTROY || id == HC_VM_PAUSE || id == HC_VM_RESUME) {
                if (vm_is_service(c) && (a[0] == 1U || a[0] == 2U)) {
                    fz_lc(id, (u32)a[0]);
                    fz_check();
                    continue;
                }
            }
            if (fz_call(c, id, a) == HC_OK && id == HC_IO_REQ_DONE)
                vm[a[0]].vcpu[a[1]].state = VCPU_RUNNABLE;   /* sched_wake_io's part */
        }
        fz_check();
    }
    race_hook = NULL;
    /* every VM goes, every VM comes back: nothing kept */
    for (u32 t = 1; t < (u32)NR_VMS; t++) {
        if (sh_lc[t] == VM_LC_STARTED && !stopped_now(t)) {
            if (!(vm[t].pause_state & 1U))
                fz_lc(HC_VM_PAUSE, t);
            for (u32 p = 0; p < NR_CPUS; p++)
                vm[t].pause_ack[p] = vm[t].pause_state;
        }
        if (sh_lc[t] != VM_LC_EMPTY)
            fz_lc(HC_VM_DESTROY, t);
        FZ(sh_lc[t] == VM_LC_EMPTY);
        fz_lc(HC_VM_CREATE, t);
        FZ(sh_lc[t] == VM_LC_CREATED);
    }
    fz_check();
    FZ(tbl_pool.used == used);
    for (u32 i = 0; i < IRQ_OWNER_MAX; i++)
        if (fz_pt[i] != 0U)
            FZ((irq_owner_query(i) & 3U) != HC_IRQ_OWNER_USER_VM);
    printf("hcfuzz seed %llu, %u steps, calls that succeeded:", (unsigned long long)fz_seed, fz_step);
    for (u32 k = 0; k < FZ_N; k++) {
        printf(" %x:%u/%u", fz_ids[k], fz_ok[k], fz_ok[k] + fz_no[k]);
        /* every call of the table succeeds at least once; the others never */
        FZ(steps < 10000U || (fz_unknown(fz_ids[k]) ? fz_ok[k] == 0U : fz_ok[k] != 0U));
    }
    printf("\n");
    TEST_ASSERT(!fz_bad);
}

int main(void)
{
    test_ids();
    author_vms();
    test_derived_state();
    test_mem_region();
    test_mem_region_iommu();
    test_mem_region_runs();
    test_irqline();
    test_ptdev();
    test_ptdev_drain();
    test_dev();
    test_irq_throttle();
    test_setup_sbuf();
    test_version();
    test_io_req_page();
    test_io_req_done();
    test_vm_query();
    test_vm_pause_resume();
    test_vm_lifecycle();
    test_post_launched_mem();
    test_vm_set_affinity();
    test_vm_tee();
    test_mmio_window();
    test_mem_region_tee();
    test_mem_region_static_tee();
    test_mem_region_ro_device();
    test_mem_region_unmap_window();
    test_mem_region_pt_bar(ARM_S2);
    test_mem_region_pt_bar(X86_NPT);
    test_pt_assign_undo(ARM_S2);
    test_pt_assign_undo(X86_NPT);
    test_pt_bar_hit();
    test_unknown();
    test_irqline_races_reset();
    test_inject_msi_races_reset();
    test_irq_mid_teardown();
    test_sources_race_reset();
    test_fuzz();

    printf("hypercall %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
