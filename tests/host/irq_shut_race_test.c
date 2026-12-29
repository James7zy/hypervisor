/* SPDX-License-Identifier: BSD-3-Clause */
/* A guest VM reset and destroyed again and again (vm_lifecycle.c) while
 * the interrupt sources that check irq_shut fire into it from other
 * threads, one per pCPU, under ThreadSanitizer: its vUART's receive
 * (vuart.c), its watchdog's expiry and the throttle window's end from the
 * real timer queues (vwdt.c, virq.c, hv_timer.c), a passed-through line
 * (ptdev.c). Only the arch is faked: what it raises lands in a plain
 * per-VM pending count that the teardown's vcpu_arch_destroy clears.
 * Checked: no data race (a raise not ordered after the teardown by
 * irq_lock is one, on that count), and no raise reaches a VM from its
 * vcpu_arch_destroy until its next vm_arch_create or vm_arch_reset.
 * IRQSHUT_OPS: teardowns; IRQSHUT_SEED. */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <types.h>
#include <vm.h>
#include <vm_config.h>
#include <percpu.h>
#include <mmio.h>
#include <virq.h>
#include <ptdev.h>
#include <vuart.h>
#include <vwdt.h>
#include <hv_timer.h>
#include <io_req.h>

#define RLX   __ATOMIC_RELAXED
#define UART  0x09000000ULL
#define WDT   0x09030000ULL
#define PHYS  80U                 /* the passed-through line, as virt 80 */

struct vm vm[NR_VMS];
const struct vm_config vm_configs[NR_VMS] = {
    [0] = { .nr_vcpus = 1 },                                   /* the Service VM */
    [1] = { .vcpu_pcpu = { 1, 2 }, .nr_vcpus = 2, .vuart_base = UART, .vuart_irq = 33,
            .vwdt_base = WDT, .vwdt_irq = 34 },
};
struct percpu percpu[NR_CPUS];
_Thread_local struct percpu *host_this_percpu;

static u64 bad;
#define FZ(c) do { if (!(c) && __atomic_fetch_add(&bad, 1, RLX) < 8U) \
                       printf("FAIL line %d: %s\n", __LINE__, #c); } while (0)

/* ---- the arch: a raise counts on the VM, its teardown clears it ---- */
/* raises among themselves take the vGIC's locks (here one mutex); a
 * raise and the teardown are ordered by irq_lock alone */
static pthread_mutex_t arch_lock = PTHREAD_MUTEX_INITIALIZER;
static u32 pend[NR_VMS];          /* plain: irq_lock must order it */
static bool torn[NR_VMS];         /* vcpu_arch_destroy .. vm_arch_create / reset */
static u64 n_raise;

void vcpu_arch_virq_raise(struct vcpu *v, u32 virq, u32 flags)
{
    (void)virq; (void)flags;
    pthread_mutex_lock(&arch_lock);
    FZ(!torn[v->owner->id]);
    pend[v->owner->id]++;
    pthread_mutex_unlock(&arch_lock);
    __atomic_fetch_add(&n_raise, 1, RLX);
}
int vm_arch_inject_msi(struct vm *m, u64 a, u64 d, u64 id)
{
    (void)a; (void)d; (void)id;
    pthread_mutex_lock(&arch_lock);
    FZ(!torn[m->id]);
    pend[m->id]++;
    pthread_mutex_unlock(&arch_lock);
    return 0;
}
void vcpu_arch_destroy(struct vcpu *v)
{
    torn[v->owner->id] = true;
    pend[v->owner->id] = 0;
}
int vm_arch_create(struct vm *m) { torn[m->id] = false; return 0; }
void vm_arch_reset(struct vm *m) { torn[m->id] = false; }
int vm_arch_destroy(struct vm *m) { (void)m; return 0; }
void vm_arch_dev_quiesce(struct vm *m) { (void)m; }
void vcpu_arch_reset(struct vcpu *v, const struct vm_config *cfg) { (void)v; (void)cfg; }
int vm_arch_tee(struct vm *m, bool on) { (void)m; (void)on; return 0; }
bool vm_arch_pmu_ok(void) { return true; }
struct vcpu *vm_arch_virq_route(struct vm *m, u32 virq) { (void)virq; return &m->vcpu[0]; }
int vm_arch_ptdev_bind(struct vm *m, u32 phys, u32 virt, bool level)
{
    (void)m; (void)phys; (void)virt; (void)level;
    return 0;
}
bool vm_arch_ptdev_unbind(struct vm *m, u32 phys, u32 virt)
{
    (void)m; (void)phys; (void)virt;
    return false;
}
void vm_arch_ptdev_eoi(struct vm *m, u32 phys) { (void)m; (void)phys; }
void vm_arch_ptdev_settle(struct vm *m, u32 gen) { (void)m; (void)gen; }
int vm_arch_msi_bind(struct vm *m, u16 bdf, u32 idx, u32 k, u64 addr, u32 data, u64 *pa, u32 *pd)
{
    (void)m; (void)bdf; (void)idx; (void)k; (void)addr; (void)data; (void)pa; (void)pd;
    return -1;
}
void vm_arch_msi_unbind(u16 bdf, u32 idx, u32 k) { (void)bdf; (void)idx; (void)k; }
void sched_wake(struct vcpu *v) { (void)v; }
u32 vm_arch_msi_settle(struct vm *m, u64 slots) { (void)m; (void)slots; return 0U; }
void iommu_vm_release(struct vm *m) { (void)m; }

/* ---- the rest of the hypervisor ---------------------------------------- */
static u64 clk;
u64 cpu_arch_now(void) { return __atomic_add_fetch(&clk, 1000, RLX); }
u64 cpu_arch_timer_freq(void) { return 62500000ULL; }
void cpu_arch_timer_program(u64 deadline) { (void)deadline; }
void cpu_arch_kick(u32 pcpu) { (void)pcpu; }
void cpu_arch_system_off(void) { FZ(0); }
void *cpu_arch_map_ram(uintptr_t pa, size_t len) { (void)pa; (void)len; return NULL; }
void cpu_arch_unmap_ram(void *va, size_t len) { (void)va; (void)len; }
void cpu_arch_dcache_clean(const void *p, size_t len) { (void)p; (void)len; }
int printk(const char *fmt, ...) { (void)fmt; return 0; }
void console_putc(char c) { (void)c; }
void console_line_drop(void) {}
u32 console_focus;
bool shell_active;
bool vm_is_service(const struct vm *v) { return v->id == 0U; }
void vm_service_upcall(void) {}
bool vm_has_pcpu(const struct vm *v, u32 pcpu)
{
    for (u32 i = 0; i < (u32)v->config->nr_vcpus; i++)
        if (v->config->vcpu_pcpu[i] == pcpu)
            return true;
    return false;
}
/* the teardowns are the Service VM's, on a guest its device model paused */
void vm_pause_query(const struct vm *v, bool *paused, bool *quiesced)
{
    (void)v;
    *paused = true;
    *quiesced = true;
}
bool vm_any_vcpu_on(const struct vm *v)
{
    for (u32 i = 0; i < (u32)VCPUS_PER_VM; i++)
        if (__atomic_load_n(&v->vcpu[i].state, __ATOMIC_ACQUIRE) != VCPU_OFF)
            return true;
    return false;
}

static mmio_handler_t uart_h, wdt_h;
static void *wdt_ctx;
int mmio_bus_register(struct vm *m, u64 base, u64 len, mmio_handler_t h, void *ctx)
{
    (void)m; (void)len;
    if (base == UART)
        uart_h = h;
    else if (base == WDT) {
        wdt_h = h;
        wdt_ctx = ctx;
    }
    return 0;
}

/* ---- the threads -------------------------------------------------------- */
static u32 ops, stop;
/* held while the guest runs a vCPU: a teardown needs it paused (stopped) */
static pthread_mutex_t running = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local u64 rng;
static u32 rnd(u32 n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (u32)(rng % n);
}

static void on(u32 p)
{
    host_this_percpu = &percpu[p];
    rng = rng * 31U + p + 1U;
}

/* the guest on its vCPU0's pCPU: its UART's RX interrupt on, its watchdog
 * armed with a short load, as Linux's drivers do after each boot */
static void guest_regs(void)
{
    struct mmio_access a = { .offset = 0x038, .size = 4, .is_write = true, .data = 0x50 };

    (void)uart_h(&a, NULL);
    a = (struct mmio_access){ .offset = 0x000, .size = 4, .is_write = true, .data = 200 };
    (void)wdt_h(&a, wdt_ctx);
    a.offset = 0x008;
    a.data = 3;                        /* INTEN | RESEN */
    (void)wdt_h(&a, wdt_ctx);
}

/* pCPU1: the guest's console input and its timer interrupt */
static void *guest_main(void *arg)
{
    (void)arg;
    on(1);
    percpu[1].cur_vcpu = &vm[1].vcpu[0];
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        if (rnd(64) == 0U) {
            pthread_mutex_lock(&running);
            if (vm_any_vcpu_on(&vm[1]))
                guest_regs();
            pthread_mutex_unlock(&running);
        }
        vuart_rx(&vm[1], 'x');
        hv_timer_expire(1);
    }
    return NULL;
}

/* pCPU2: the passed-through device's interrupt, the throttle's timer */
static void *dev_main(void *arg)
{
    (void)arg;
    on(2);
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        (void)ptdev_irq(PHYS);
        hv_timer_expire(2);
    }
    return NULL;
}

/* pCPU0: the Service VM resets or destroys and creates the guest, binds
 * its device again and starts it, throttling its device model's lines */
static void service(void)
{
    struct vm *m = &vm[1];

    on(0);
    for (u32 i = 0; i < ops; i++) {
        pthread_mutex_lock(&running);   /* the device model paused it */
        if (rnd(2) == 0U) {
            FZ(vm_reset(m) == VM_LC_OK);
        } else {
            FZ(vm_destroy(m) == VM_LC_OK);
            FZ(vm_create(m, &vm_configs[1]) == VM_LC_OK);
            FZ(ptdev_assign(m, PHYS, PHYS, false) == 0);
        }
        virq_throttle(m, rnd(2) != 0U ? 2000U : 0U);
        FZ(vm_start(m) == VM_LC_OK);
        pthread_mutex_unlock(&running);
        for (u32 k = rnd(200); k != 0U; k--)
            (void)cpu_arch_now();     /* the guest runs a while */
    }
}

static u64 env(const char *name, u64 dflt)
{
    const char *s = getenv(name);

    return s != NULL ? strtoull(s, NULL, 0) : dflt;
}

int main(void)
{
    pthread_t g, d;
    u64 seed = env("IRQSHUT_SEED", (u64)time(NULL));

    ops = (u32)env("IRQSHUT_OPS", 5000);
    rng = seed;
    for (u32 p = 0; p < NR_CPUS; p++)
        percpu[p].cpu_id = p;
    for (u32 i = 0; i < NR_VMS; i++) {
        vm[i].id = i;
        vm[i].config = &vm_configs[i];
        vm[i].irq_lock = (struct spinlock)SPINLOCK_INIT;
        vm[i].lc_lock = (struct spinlock)SPINLOCK_INIT;
        virq_init(&vm[i]);
    }
    on(0);
    vuart_bus_init();
    vwdt_init();
    FZ(uart_h != NULL && wdt_h != NULL);
    FZ(vm_create(&vm[1], &vm_configs[1]) == VM_LC_OK);
    FZ(ptdev_assign(&vm[1], PHYS, PHYS, false) == 0);
    FZ(vm_start(&vm[1]) == VM_LC_OK);
    FZ(pthread_create(&g, NULL, guest_main, NULL) == 0);
    FZ(pthread_create(&d, NULL, dev_main, NULL) == 0);
    service();
    __atomic_store_n(&stop, 1U, __ATOMIC_RELEASE);
    FZ(pthread_join(g, NULL) == 0);
    FZ(pthread_join(d, NULL) == 0);
    printf("irq_shut_race: seed %llu, %u teardowns, %llu raises\n", (unsigned long long)seed,
           ops, (unsigned long long)n_raise);
    FZ(n_raise != 0U);
    if (bad != 0U) {
        printf("FAIL irq_shut_race: %llu failures\n", (unsigned long long)bad);
        return 1;
    }
    printf("PASS irq_shut_race\n");
    return 0;
}
