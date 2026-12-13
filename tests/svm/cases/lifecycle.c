/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "lifecycle" (ADR-0037): the Service VM
 * resets a running guest and starts it again, and the guest's own
 * SYSTEM_RESET reaches the Service VM as a lifeline event.
 *
 * ONE binary for both VMs (svm_dual and svm_xvm2 profiles). The guest tells
 * its boots apart by a counter in its own RAM: reset rewrites the vCPU, not
 * memory, so the second boot sees the first one's
 * store -- and printing "boot 2" proves the restarted vCPU began at the
 * entry point with fresh registers.
 *
 * Service VM, after the guest's first boot parked:
 *   - started, so START and CREATE are refused (EINVAL), and RESET of a
 *     running VM is refused (EBUSY);
 *   - pause, wait for the quiesce confirmation, RESET: the guest is CREATED,
 *     no vCPU online, no longer paused;
 *   - DESTROY empties the slot (START is then refused), and 300 CREATE/
 *     DESTROY cycles all succeed -- the 256-page table pool would run dry if
 *     a cycle leaked a page; CREATE again;
 *   - START: the guest boots again ("boot 2") and asks for SYSTEM_RESET;
 *   - the query word then carries lifeline event 2 (guest reset) with
 *     sequence 1;
 *   - acting on it -- pause, reset, start a guest whose vCPUs are all OFF --
 *     boots it a third time, and its reset request (SYSTEM_RESET2, warm)
 *     arrives as sequence 2.
 *     Boot 2 programs its virtual GIC; boot 3 finds it at reset values.
 * The verdict rides in HC_GUEST_DONE: (x1=0x0) for VM0, (x1=0x100) for VM1's
 * first boot. Any mismatch fails the expect file.
 *
 * Run: make test-qemu-lifecycle / test-qemu-lifecycle-xvm2
 */
#include "../svm_lib.h"

#include <hypercall.h>

#define PSCI_SYSTEM_RESET 0x84000009UL
#define PSCI_SYSTEM_RESET2_64 0xC4000012UL

static int fails;

/* Survives a reset (the image is not reloaded): non-zero, so in .data. */
static volatile unsigned long boots = 0x10UL;

#define GICD        0x08000000UL
#define GICR_SGI0   (0x080A0000UL + 0x10000UL)   /* vCPU0's SGI frame */
#define GIC_SPI     50U

/* Boot 2 leaves its mark on the virtual GIC; the reset before boot 3 must
 * have wiped it: control, a group, two enables, a route, two priorities
 * and the redistributor's WAKER. */
static void gic_scribble(void)
{
    *(volatile unsigned int *)GICD = 2U;
    *(volatile unsigned int *)(GICD + 0x084UL) = 1U << (GIC_SPI - 32U);   /* IGROUPR1 */
    *(volatile unsigned int *)(GICD + 0x104UL) = 1U << (GIC_SPI - 32U);
    *(volatile unsigned int *)(GICR_SGI0 + 0x100UL) = 1U << 5;            /* ISENABLER0 */
    *(volatile unsigned int *)(GICR_SGI0 - 0x10000UL + 0x14UL) = 0U;      /* WAKER: awake */
    *(volatile unsigned char *)(GICD + 0x400UL + GIC_SPI) = 0x40U;
    *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * GIC_SPI) = 1UL;
    *(volatile unsigned char *)(GICR_SGI0 + 0x400UL + 5UL) = 0x30U;
}

static int gic_fresh(void)
{
    return (*(volatile unsigned int *)GICD & 3U) == 0U &&
           (*(volatile unsigned int *)(GICD + 0x084UL) & (1U << (GIC_SPI - 32U))) == 0U &&
           (*(volatile unsigned int *)(GICR_SGI0 + 0x100UL) & (1U << 5)) == 0U &&
           (*(volatile unsigned int *)(GICR_SGI0 - 0x10000UL + 0x14UL) & 6U) == 6U &&
           (*(volatile unsigned int *)(GICD + 0x104UL) & (1U << (GIC_SPI - 32U))) == 0U &&
           *(volatile unsigned char *)(GICD + 0x400UL + GIC_SPI) == 0xA0U &&
           *(volatile unsigned long *)(GICD + 0x6000UL + 8UL * GIC_SPI) == 0UL &&
           *(volatile unsigned char *)(GICR_SGI0 + 0x400UL + 5UL) == 0xA0U;
}

static unsigned long now(void)
{
    unsigned long c;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

static unsigned long frq(void)
{
    unsigned long f;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    return f;
}

static unsigned long hvc2(unsigned long id, unsigned long a1, unsigned long *x1)
{
    register unsigned long r0 __asm__("x0") = id;
    register unsigned long r1 __asm__("x1") = a1;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1) :: "memory");
    *x1 = r1;
    return r0;
}

static void put_dec(unsigned long v)
{
    char buf[21];
    unsigned int i = sizeof(buf) - 1U;

    buf[i] = '\0';
    do {
        buf[--i] = (char)('0' + (unsigned int)(v % 10UL));
        v /= 10UL;
    } while (v != 0UL);
    svm_puts(&buf[i]);
}

static void put_sdec(long v)
{
    if (v < 0L) {
        svm_puts("-");
        put_dec((unsigned long)-v);
        return;
    }
    put_dec((unsigned long)v);
}

static void line(unsigned long self, const char *what, long v)
{
    svm_puts("LC: vm");
    put_dec(self);
    svm_puts(" ");
    svm_puts(what);
    put_sdec(v);
    svm_puts("\n");
}

static void expect(int ok, const char *what)
{
    if (ok)
        return;
    fails++;
    svm_puts("LC: FAIL ");
    svm_puts(what);
    svm_puts("\n");
}

static void wait_ms(unsigned long n)
{
    unsigned long end = now() + frq() / 1000UL * n;

    while (now() < end)
        ;
}

/* Service VM: issue `nr` on VM1, print and check the answer. */
static long call(const char *what, unsigned long nr, long want)
{
    unsigned long x1 = 0;
    long rc = (long)hvc2(SVM_HC(nr), 1UL, &x1);

    line(0, what, rc);
    expect(rc == want, what);
    return rc;
}

static unsigned long query1(void)
{
    unsigned long x1 = 0;

    expect(hvc2(SVM_HC(HC_VM_QUERY), 1UL, &x1) == 0UL, "query rc");
    return x1;
}

/* Poll VM1's query word until `bit` is set; 2 s budget, never a hang. */
static int wait_bit(unsigned long bit)
{
    unsigned long deadline = now() + frq() * 2UL;

    while (now() < deadline)
        if (query1() & bit)
            return 1;
    return 0;
}

static void guest(void)
{
    unsigned long x1 = 0;

    boots++;
    /* A restart begins while the Service VM is still printing its START
     * answer; the console is shared byte by byte, so let it finish. */
    if (boots != 0x11UL)
        wait_ms(300UL);
    line(1, "boot ", (long)(boots - 0x10UL));
    if (boots == 0x11UL) {
        /* First boot: the lifecycle is the Service VM's alone. */
        line(1, "reset peer rc=", (long)hvc2(SVM_HC(HC_VM_RESET), 0UL, &x1));
        svm_done(0x100UL + (unsigned long)fails);   /* parks, still running */
    }
    if (boots == 0x12UL)
        gic_scribble();
    else
        line(1, "gic fresh ", (long)gic_fresh());
    /* Restarted: ask to be reset; the Service VM hears it on the lifeline.
     * Boot 3 asks through SYSTEM_RESET2's warm type, the reset no other
     * scenario takes. */
    if (boots == 0x12UL)
        svm_hvc(PSCI_SYSTEM_RESET, 0UL);
    else
        svm_hvc(PSCI_SYSTEM_RESET2_64, 0UL);
    for (;;)
        __asm__ volatile("wfi");
}

static void service(void)
{
    unsigned long w;

    wait_ms(1000UL);   /* the guest's first boot prints and parks */

    w = query1();
    line(0, "peer lc=", (long)HC_VM_QUERY_LC(w));
    expect(HC_VM_QUERY_LC(w) == 2UL, "started");
    call("start running rc=", HC_VM_START, HC_EINVAL);
    call("create running rc=", HC_VM_CREATE, HC_EINVAL);
    call("reset running rc=", HC_VM_RESET, HC_EBUSY);

    call("pause rc=", HC_VM_PAUSE, 0L);
    line(0, "peer quiesced=", (long)wait_bit(HC_VM_QUERY_EXEC_QUIESCED));
    call("reset rc=", HC_VM_RESET, 0L);
    w = query1();
    line(0, "after reset lc=", (long)HC_VM_QUERY_LC(w));
    line(0, "after reset online=", (long)((w >> 17) & 0x7FFFUL));
    expect(HC_VM_QUERY_LC(w) == 1UL && !(w & HC_VM_QUERY_PAUSED), "created");
    expect(((w >> 17) & 0x7FFFUL) == 0UL, "no vCPU online");
    /* destroy empties the slot; create/destroy 300 times. The
     * table pool has 256 pages, so leaking even one per cycle runs it dry
     * and a create fails. */
    call("destroy rc=", HC_VM_DESTROY, 0L);
    w = query1();
    line(0, "after destroy lc=", (long)HC_VM_QUERY_LC(w));
    expect(HC_VM_QUERY_LC(w) == 0UL, "empty");
    call("start empty rc=", HC_VM_START, HC_EINVAL);
    {
        unsigned long x1 = 0, ok = 0;

        for (int i = 0; i < 300; i++) {
            if (hvc2(SVM_HC(HC_VM_CREATE), 1UL, &x1) == 0UL &&
                hvc2(SVM_HC(HC_VM_DESTROY), 1UL, &x1) == 0UL)
                ok++;
        }
        line(0, "create/destroy cycles ok=", (long)ok);
        expect(ok == 300UL, "cycles");
    }
    call("create rc=", HC_VM_CREATE, 0L);

    call("start rc=", HC_VM_START, 0L);
    /* Silent while the guest boots again and asks for its reset. */
    {
        unsigned long deadline = now() + frq() * 3UL;

        do {
            w = query1();
        } while (HC_VM_QUERY_EVENT_SEQ(w) == 0UL && now() < deadline);
    }
    wait_ms(200UL);   /* let the hypervisor's SYSTEM_RESET line finish */
    line(0, "lifeline event=", (long)HC_VM_QUERY_EVENT(w));
    line(0, "lifeline seq=", (long)HC_VM_QUERY_EVENT_SEQ(w));
    expect(HC_VM_QUERY_EVENT(w) == 2UL && HC_VM_QUERY_EVENT_SEQ(w) == 1UL,
           "lifeline");

    /* Act on it as a device model would: the guest's vCPUs are all OFF
     * now, and pause, reset and start bring it back ("boot 3"), whose own
     * reset request is the next lifeline event. */
    call("lifeline pause rc=", HC_VM_PAUSE, 0L);
    line(0, "lifeline quiesced=", (long)wait_bit(HC_VM_QUERY_EXEC_QUIESCED));
    call("lifeline reset rc=", HC_VM_RESET, 0L);
    call("lifeline start rc=", HC_VM_START, 0L);
    {
        unsigned long deadline = now() + frq() * 3UL;

        do {
            w = query1();
        } while (HC_VM_QUERY_EVENT_SEQ(w) < 2UL && now() < deadline);
    }
    wait_ms(200UL);
    line(0, "lifeline seq=", (long)HC_VM_QUERY_EVENT_SEQ(w));
    /* boot 3 asked through SYSTEM_RESET2: still a guest reset (event 2) */
    expect(HC_VM_QUERY_EVENT(w) == 2UL && HC_VM_QUERY_EVENT_SEQ(w) == 2UL,
           "second lifeline");

    /* Destroy a STARTED VM: paused and quiesced first, then gone. */
    call("final destroy running rc=", HC_VM_DESTROY, HC_EBUSY);
    call("final pause rc=", HC_VM_PAUSE, 0L);
    line(0, "final quiesced=", (long)wait_bit(HC_VM_QUERY_EXEC_QUIESCED));
    call("final destroy rc=", HC_VM_DESTROY, 0L);
    w = query1();
    line(0, "final lc=", (long)HC_VM_QUERY_LC(w));
    expect(HC_VM_QUERY_LC(w) == 0UL, "final empty");

    svm_done((unsigned long)fails);
}

void SVM_ENTRY _start(void)
{
    unsigned long x1 = 0;

    /* Only the Service VM may query vmid 0 from elsewhere; a guest is
     * refused (vmid 0 is the Service VM, E3). */
    if ((long)hvc2(SVM_HC(HC_VM_QUERY), 0UL, &x1) == HC_EPERM)
        guest();
    else
        service();
}
