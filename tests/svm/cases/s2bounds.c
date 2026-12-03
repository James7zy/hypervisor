/* SPDX-License-Identifier: BSD-3-Clause */
#include "../svm_lib.h"

/* One fatal access per boot; VM1's vCPU0 shares pCPU0 and must finish. */
#if S2_BOUNDS_PROBE == 0
#define PROBE_IPA 0x40080000UL /* HV image below the SVM RAM window. */
#elif S2_BOUNDS_PROBE == 1
#define PROBE_IPA 0x40400000UL /* First byte beyond the SVM RAM window. */
#elif S2_BOUNDS_PROBE == 2
#define PROBE_IPA 0xc0200000UL /* Peer backing PA used as IPA: regression only. */
#elif S2_BOUNDS_PROBE == 3
/* XL-003/ARM: virtio-mmio page 2 is VM1's window only (svm_xvm2 profile). */
#define OWN_WIN   0x0a000000UL
#define PROBE_IPA 0x0a001000UL
#elif S2_BOUNDS_PROBE == 4
/* HV-027/ARM: QEMU virt's PL061, passed through to VM1 only (mmio_pt). */
#define PROBE_IPA 0x09030000UL
#else
#error Invalid S2_BOUNDS_PROBE
#endif

void SVM_ENTRY _start(void)
{
#ifdef OWN_WIN
    /* Its own window must work, or a fault below would prove nothing. */
    if (*(volatile unsigned int *)OWN_WIN == 0x74726976U)   /* "virt" */
        svm_puts("SVM: s2bounds vm0 own device window ok\n");
#endif
    svm_puts("SVM: s2bounds vm0 reading unauthorized IPA\n");
    (void)*(volatile unsigned long *)PROBE_IPA;
    svm_puts("SVM: s2bounds SURVIVED\n");
    svm_done(0);
}
