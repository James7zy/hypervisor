/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "tee_clients": two OP-TEE clients, under TF-A + OP-TEE only
 * (profile svm_tee_clients, where VM1 is a TEE client). One binary for
 * both VMs; tee.c's client code.
 *   VM1, first boot: a whole session and a TA load by its RPC memory, then
 *   two calls left suspended in an RPC -- both of its OP-TEE threads -- so
 *   a third gets ETHREAD_LIMIT; parks.
 *   VM0: a whole session of its own meanwhile (its threads are its own),
 *   then pauses, resets and starts VM1.
 *   VM1, second boot: a whole session again, which works only if the reset
 *   told OP-TEE (VM_DESTROYED, VM_CREATED) and freed the mediator's slots.
 *   VM0 then destroys VM1 (VM_DESTROYED) and opens one more session.
 * The guest tells its boots apart by a counter in its own RAM (lifecycle.c).
 * Run: see 验收 in docs/superpowers/specs/2026-12-11-arm-optee-clients.md
 * (expect tests/svm/expect/tee_clients.txt).
 */
#define TEE_CLIENTS
#include "tee.c"

#include <hypercall.h>

#define OPTEE_ETHREAD_LIMIT   1UL

static unsigned long fails;

/* Survives a reset (the image is not reloaded): non-zero, so in .data. */
static volatile unsigned long boots = 0x10UL;

static unsigned long hvc2(unsigned long id, unsigned long a1, unsigned long *x1)
{
    register unsigned long r0 __asm__("x0") = id;
    register unsigned long r1 __asm__("x1") = a1;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1) :: "memory");
    *x1 = r1;
    return r0;
}

static unsigned long now(void)
{
    unsigned long c;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

static void wait_ms(unsigned long n)
{
    unsigned long f, end;

    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    end = now() + f / 1000UL * n;
    while (now() < end)
        ;
}

static void tc(int ok, const char *what)
{
    fails += !ok;
    check(ok, what);
}

/* Service VM: `nr` on VM1 must answer 0. */
static void vm1(unsigned long nr, const char *what)
{
    unsigned long x1 = 0;

    tc(hvc2(SVM_HC(nr), 1UL, &x1) == 0UL, what);
}

/* VM1 paused and its vCPUs stopped; 2 s budget. */
static void pause_vm1(void)
{
    unsigned long x1 = 0;
    int quiet = 0;

    vm1(HC_VM_PAUSE, "TC: vm0 VM1 paused\n");
    for (int i = 0; i < 2000 && !quiet; i++) {
        quiet = hvc2(SVM_HC(HC_VM_QUERY), 1UL, &x1) == 0UL &&
                (x1 & HC_VM_QUERY_EXEC_QUIESCED) != 0UL;
        wait_ms(1UL);
    }
    tc(quiet, "TC: vm0 VM1 quiesced\n");
}

/* CALL_WITH_ARG left in its first RPC: the thread stays OP-TEE's. True if
 * OP-TEE did stop in an RPC. */
static int hold(void)
{
    static const unsigned char none[16] = {         /* no such TA */
        0x5e, 0xed, 0x00, 0x01, 0x00, 0x00, 0x40, 0x00,
        0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
    };

    msg(MSG_OPEN_SESSION, 0, 2);
    param(0)[0] = ATTR_VALUE_INPUT | ATTR_META;
    for (unsigned int i = 0; i < 16U; i++)
        ((unsigned char *)&param(0)[1])[i] = none[i];
    param(1)[0] = ATTR_VALUE_INPUT | ATTR_META;
    param(1)[3] = LOGIN_REE_KERNEL;
    smc4(OPTEE_CALL_WITH_ARG, (unsigned long)arg >> 32, (unsigned long)arg & 0xFFFFFFFFUL, 0);
    while (r[0] == OPTEE_RPC_FOREIGN_INTR)
        smc4(OPTEE_RETURN_FROM_RPC, r[1], r[2], r[3]);
    return r[0] >= OPTEE_RPC_ALLOC && r[0] <= OPTEE_RPC_CMD;
}

static void guest(void)
{
    boots++;
    if (boots == 0x11UL) {
        tc(session() == 1, "TC: vm1 boot 1: session opened, invoked, closed\n");
        tc(load_ta(), "TC: vm1 boot 1: OP-TEE asked this VM for a TA\n");
        tc(hold() && hold(), "TC: vm1 boot 1: both threads left in an RPC\n");
        tc(!hold() && r[0] == OPTEE_ETHREAD_LIMIT,
           "TC: vm1 boot 1: a third call: ETHREAD_LIMIT\n");
        svm_done(0x100UL + fails);              /* parks, still running */
    }
    tc(session() == 1, "TC: vm1 boot 2: session opened, invoked, closed\n");
    for (;;)
        __asm__ volatile("wfi");
}

static void service(void)
{
    wait_ms(3000UL);    /* VM1's first boot: a session, two held calls */
    tc(session() == 1, "TC: vm0 session while VM1 holds its threads\n");
    pause_vm1();
    vm1(HC_VM_RESET, "TC: vm0 VM1 reset\n");
    vm1(HC_VM_START, "TC: vm0 VM1 started\n");
    wait_ms(3000UL);    /* VM1's second boot: a session */
    pause_vm1();
    vm1(HC_VM_DESTROY, "TC: vm0 VM1 destroyed\n");
    tc(session() == 1, "TC: vm0 session after VM1 is gone\n");
    svm_done(fails);
}

void SVM_ENTRY _start(void)
{
    unsigned long x1 = 0;

    /* Only the Service VM may query vmid 0 (lifecycle.c). */
    if ((long)hvc2(SVM_HC(HC_VM_QUERY), 0UL, &x1) == HC_EPERM)
        guest();
    else
        service();
}
