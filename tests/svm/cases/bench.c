/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "bench" (XL-016): the performance baseline, measured from the
 * guest with CNTVCT; no hypervisor hook. ONE binary for both VMs of
 * svm_dual (as hcall): HC_VM_QUERY of vmid 0 answers only the Service VM.
 *
 * VM1 (alone on pCPU2) times, each N samples after WARM discarded ones:
 *   hcall  HVC HC_VERSION, entry to return;
 *   mmio   a read of the vuart's PL011 FR, emulated at EL2;
 *   virq   the virtual timer: CNTV_CVAL (the trigger) to the entry of
 *          svm_irq_handler -- physical PPI at EL2, HW-linked injection;
 *   ioreq  a read of an unregistered IPA: published to VM0's io_req page,
 *          upcall SPI 96 to VM0, VM0's handler completes it with
 *          HC_IO_REQ_DONE, VM1 resumes with VM0's value.
 * VM0 (the Service VM) only serves the upcall from WFI and stays silent,
 * so VM1's PERF lines reach the console whole.
 *
 * Run: make bench   (NOT in `make test`: timing is no pass/fail on TCG)
 */
#include "../svm_lib.h"

#include <hypercall.h>
#include <io_req.h>

#define WARM      100UL
#define N         2000UL
#define UART_FR   0x09000018UL
#define FWD_IPA   0x09010000UL     /* unregistered for VM1 (mmio_fwd) */
#define FWD_READ  0xCAFEF00DUL
#define UPCALL    96U              /* BOARD_HSM_UPCALL_IRQ */
#define GICD      0x08000000UL
#define VTIMER    27U

static unsigned long samples[N];

static unsigned long now(void)
{
    unsigned long c;

    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(c) :: "memory");
    return c;
}

static void keep(unsigned long i, unsigned long d)
{
    if (i >= WARM)
        samples[i - WARM] = d;
}

/* ---- IRQs: VM1's timer, VM0's io_req upcall ------------------------ */
static struct io_req_page *page;   /* VM1's page, seen by VM0; NULL on VM1 */
static volatile unsigned long irq_at;

void svm_irq_handler(void)
{
    unsigned long t = now(), iar, id;

    __asm__ volatile("mrs %0, ICC_IAR1_EL1" : "=r"(iar));
    id = iar & 0xFFFFFFUL;
    if (id == VTIMER) {                 /* VM1: disarm; the EOI releases the HW line */
        irq_at = t;
        __asm__ volatile("msr CNTV_CTL_EL0, %0\n\tisb" :: "r"(0UL));
    } else if (id == UPCALL && page != NULL) {
        struct acrn_io_request *slot = &page->slot[0];

        if (__atomic_load_n(&slot->processed, __ATOMIC_ACQUIRE) ==
            ACRN_IOREQ_STATE_PENDING) {
            slot->reqs.mmio.value = FWD_READ;
            __atomic_store_n(&slot->processed, ACRN_IOREQ_STATE_COMPLETE,
                             __ATOMIC_RELEASE);
            /* HC_EBUSY: the requester may not have blocked yet. */
            while ((long)svm_hvc4(SVM_HC(HC_IO_REQ_DONE), 1UL, 0UL, 0UL) ==
                   HC_EBUSY)
                ;
        }
    }
    __asm__ volatile("msr ICC_EOIR1_EL1, %0\n\tisb" :: "r"(iar) : "memory");
}

/* ---- VM0: the io_req consumer ------------------------------------- */
static void service(void)
{
    unsigned long ipa;
    register unsigned long r0 __asm__("x0") = SVM_HC(HC_IO_REQ_PAGE);
    register unsigned long r1 __asm__("x1") = 1UL;

    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1) :: "memory");
    ipa = r1;
    if (r0 != 0UL || ipa == 0UL) {
        svm_puts("PERF: vm0 no io_req page\n");
        svm_done(1);
    }
    page = (struct io_req_page *)ipa;

    svm_gic_el1_init();
    __asm__ volatile("msr ICC_CTLR_EL1, %0" :: "r"(0UL));   /* EOI deactivates */
    *(volatile unsigned int *)(GICD + 0x080UL + 4UL * (UPCALL / 32U)) =
        1U << (UPCALL % 32U);                                /* IGROUPR3 */
    *(volatile unsigned char *)(GICD + 0x400UL + UPCALL) = 0xA0U;
    *(volatile unsigned int *)(GICD + 0x100UL + 4UL * (UPCALL / 32U)) =
        1U << (UPCALL % 32U);                                /* ISENABLER3 */
    __asm__ volatile("dsb sy\n\tisb\n\tmsr daifclr, #2" ::: "memory");
    for (;;)
        __asm__ volatile("wfi");        /* idle like an HSM thread */
}

/* ---- VM1: the measurements ---------------------------------------- */
static void guest(void)
{
    unsigned long i, t, f, bad = 0;

    for (i = 0; i < WARM + N; i++) {
        t = now();
        (void)svm_hvc(SVM_HC(HC_VERSION), 0UL);
        keep(i, now() - t);
    }
    svm_perf_report("hcall", samples, N);

    for (i = 0; i < WARM + N; i++) {
        t = now();
        (void)*(volatile unsigned int *)UART_FR;
        keep(i, now() - t);
    }
    svm_perf_report("mmio", samples, N);

    svm_gic_el1_init();
    /* EOI deactivates: no ICC_DIR_EL1, which the vGIC does not emulate
     * and would log once per sample. */
    __asm__ volatile("msr ICC_CTLR_EL1, %0" :: "r"(0UL));
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(f));
    __asm__ volatile("msr daifclr, #2");
    for (i = 0; i < WARM + N; i++) {
        unsigned long cval = now() + f / 20000UL;           /* 50 us ahead */

        irq_at = 0;
        __asm__ volatile("msr CNTV_CVAL_EL0, %0\n\tmsr CNTV_CTL_EL0, %1\n\tisb"
                         :: "r"(cval), "r"(1UL));
        while (irq_at == 0)
            ;                           /* spin, not WFI: time injection only */
        keep(i, irq_at - cval);
    }
    __asm__ volatile("msr daifset, #2");
    svm_perf_report("virq", samples, N);

    for (i = 0; i < WARM + N; i++) {
        t = now();
        unsigned int v = *(volatile unsigned int *)FWD_IPA;
        keep(i, now() - t);
        bad += v != (unsigned int)FWD_READ;
    }
    if (bad == 0UL)
        svm_perf_report("ioreq", samples, N);
    else
        svm_puts("PERF: ioreq returned a wrong value\n");   /* line missing: fails */

    svm_done(0x100UL | (bad != 0UL));
}

void SVM_ENTRY _start(void)
{
    if (svm_hvc(SVM_HC(HC_VM_QUERY), 0) == 0UL)
        service();
    guest();
}
