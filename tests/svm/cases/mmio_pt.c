/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "mmio_pt": VM1's half of test-qemu-mmio-pt. QEMU
 * virt's PL061 GPIO is a Stage-2 device window of VM1 only; VM0 runs
 * s2bounds probe 4 on the same page and is parked by its Stage-2 fault
 * (the external abort it is given faults on its missing vector table).
 * Like "survivor", this waits 300 ms first, so the accesses below come
 * after that fault, on the pCPU0 the two VMs share. Unmapped, they would
 * be forwarded to the parked VM0 and never complete.
 */
#include "../svm_lib.h"

#define PL061       0x09030000UL
#define GPIODIR     0x400UL
#define PERIPHID(n) (0xFE0UL + 4UL * (n))

static unsigned int rd(unsigned long off)
{
    return *(volatile unsigned int *)(PL061 + off);
}

void SVM_ENTRY _start(void)
{
    unsigned long start, freq, now;

    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(start) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    do {
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now) :: "memory");
    } while (now - start < freq / 10UL * 3UL);   /* 300 ms */

    /* PrimeCell peripheral ID 0x00041061: the real PL061, not an emulation. */
    if (rd(PERIPHID(0)) == 0x61U && rd(PERIPHID(1)) == 0x10U &&
        rd(PERIPHID(2)) == 0x04U && rd(PERIPHID(3)) == 0x00U)
        svm_puts("SVM: mmio_pt vm1 PL061 id ok\n");
    /* GPIODIR is read/write; pin 3 (the power button input) stays input. */
    *(volatile unsigned int *)(PL061 + GPIODIR) = 0xA5U;
    if (rd(GPIODIR) == 0xA5U)
        svm_puts("SVM: mmio_pt vm1 PL061 GPIODIR write/read ok\n");
    *(volatile unsigned int *)(PL061 + GPIODIR) = 0U;
    svm_done(svm_hvc(PSCI_VERSION, 0));
}
