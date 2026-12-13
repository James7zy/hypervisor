/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * SVM case "wx": EL2's own W^X and its unmapped guest RAM, probed
 * by the svm_wx profile's EL2 hook (tests/svm/wx_hook.h). Every boot runs
 * the non-fatal translation checks, then one access that must fault EL2:
 * WX_PROBE 1 writes text, 2 runs .data, 3 runs the stack, 4 reads this
 * guest's RAM outside the window, 5 overflows EL2's stack. One fatal probe
 * per boot.
 *
 * Run: make test-qemu-wx   (in the `test` aggregate)
 */
#include "../svm_lib.h"

#define SVM_WX_HVC 0x8600FFFCUL
#define SVM_RAM    0x40200000UL       /* IPA == PA for the SVM profile */

#ifndef WX_PROBE
#error WX_PROBE must be 1..5
#endif

void SVM_ENTRY _start(void)
{
    unsigned long first = *(volatile unsigned int *)SVM_RAM;

    if (svm_hvc4(SVM_WX_HVC, 0, first, 0) != 0)
        svm_puts("SVM: wx checks failed\n");
    svm_puts("SVM: wx fatal probe\n");
    (void)svm_hvc4(SVM_WX_HVC, WX_PROBE, 0, 0);
    svm_puts("SVM: wx SURVIVED\n");
    svm_done(0);
}
