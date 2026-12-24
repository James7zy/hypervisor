/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: guest set/way decisions (arch/arm64/vmexit/setway.c). The first
 * set/way op cleans and starts tracking; caches toggling cleans again; caches
 * on stops tracking. A clean goes on across traps of the same instruction.
 * Plus the DC and TVM encodings.
 */
#include <arch/setway.h>
#include "host_test.h"

int tests_run;
int tests_failed;

#define M 0x1ULL
#define C 0x4ULL

int main(void)
{
    TEST_ASSERT(setway_on_dc(false) == (SW_FLUSH | SW_TVM_ON));
    TEST_ASSERT(setway_on_dc(true) == 0U);

    /* Caches off -> off (M alone, C alone): nothing. */
    TEST_ASSERT(setway_on_sctlr(0, 0) == 0U);
    TEST_ASSERT(setway_on_sctlr(0, M) == 0U);
    TEST_ASSERT(setway_on_sctlr(M, C) == 0U);
    /* Off -> on: clean and stop tracking. On -> on: stop tracking only. */
    TEST_ASSERT(setway_on_sctlr(M, M | C) == (SW_FLUSH | SW_TVM_OFF));
    TEST_ASSERT(setway_on_sctlr(M | C, M | C | 0x1000ULL) == SW_TVM_OFF);
    /* On -> off: clean, keep tracking. */
    TEST_ASSERT(setway_on_sctlr(M | C, M) == SW_FLUSH);
    TEST_ASSERT(setway_on_sctlr(M | C, 0) == SW_FLUSH);

    /* A clean split across traps: the instruction at pc is complete only
     * when a chunk reaches the end (next == 0). */
    struct setway_clean c = { 0 };
    const u64 A = 0x40201000ULL, B = 0x40202000ULL;
    const u32 dc = SW_FLUSH | SW_TVM_ON;

    TEST_ASSERT(setway_begin(&c, A, dc) == dc);
    TEST_ASSERT(c.ipa == 0U && c.done == 0U);
    c.done = 0x200000U;                          /* the first chunk's bytes */
    TEST_ASSERT(!setway_advance(&c, 0x40400000ULL));
    TEST_ASSERT(c.ipa == 0x40400000ULL);
    /* The same instruction trapping again goes on from there, with what
     * its first trap decided (TVM is not on until it completes). */
    TEST_ASSERT(setway_begin(&c, A, dc) == dc);
    TEST_ASSERT(setway_begin(&c, A, 0U) == dc);
    TEST_ASSERT(c.ipa == 0x40400000ULL && c.done == 0x200000U);
    /* The last chunk completes it: the next trap at A is a new op. */
    TEST_ASSERT(setway_advance(&c, 0U));
    TEST_ASSERT(setway_begin(&c, A, dc) == dc);
    TEST_ASSERT(c.ipa == 0U && c.done == 0U);
    /* Another instruction between chunks (an interrupt handler's own
     * set/way op or cache toggle) starts afresh, and the interrupted one
     * starts over after it. */
    TEST_ASSERT(!setway_advance(&c, 0x40400000ULL));
    TEST_ASSERT(setway_begin(&c, B, SW_FLUSH) == SW_FLUSH);
    TEST_ASSERT(c.pc == B && c.ipa == 0U);
    TEST_ASSERT(setway_begin(&c, A, dc) == dc);
    TEST_ASSERT(c.pc == A && c.ipa == 0U);
    /* One that needs no clean drops it too, and leaves none under way. */
    TEST_ASSERT(!setway_advance(&c, 0x40400000ULL));
    TEST_ASSERT(setway_begin(&c, B, SW_TVM_OFF) == SW_TVM_OFF);
    TEST_ASSERT(setway_begin(&c, B, SW_FLUSH | SW_TVM_OFF) == (SW_FLUSH | SW_TVM_OFF));
    TEST_ASSERT(c.ipa == 0U);
    TEST_ASSERT(setway_begin(&c, A, dc) == dc && c.pc == A && c.ipa == 0U);
    /* A reset vCPU's (zeroed) has none under way, even for pc 0. */
    c = (struct setway_clean){ 0 };
    TEST_ASSERT(setway_begin(&c, 0U, SW_TVM_OFF) == SW_TVM_OFF);

    /* Exits while a clean is unfinished (setway_void): one from the
     * instruction itself (its next trap, an IRQ while the guest sits on
     * it, an abort fetching it) keeps the clean and delivery off; one from
     * anywhere else voids it, and delivery is on again. */
    const u64 C1 = 0x40300000ULL, C2 = 0x40300400ULL;   /* a guest handler */

    c = (struct setway_clean){ 0 };
    TEST_ASSERT(!setway_void(&c, A));           /* nothing under way */
    TEST_ASSERT(setway_begin(&c, A, dc) == dc && !setway_advance(&c, 0x40400000ULL));
    TEST_ASSERT(!setway_void(&c, A) && !setway_void(&c, A));
    TEST_ASSERT(setway_begin(&c, A, 0U) == dc && c.ipa == 0x40400000ULL);
    TEST_ASSERT(!setway_advance(&c, 0x40600000ULL));
    TEST_ASSERT(setway_void(&c, C1));           /* the guest ran elsewhere */
    TEST_ASSERT(!setway_void(&c, C2) && !setway_void(&c, A));   /* once */
    TEST_ASSERT(setway_begin(&c, A, dc) == dc && c.ipa == 0U && c.done == 0U);
    /* the last chunk: nothing left for an exit to void */
    TEST_ASSERT(setway_advance(&c, 0U) && !setway_void(&c, C1));
    /* an op with no clean (TVM only) leaves nothing under way */
    TEST_ASSERT(setway_begin(&c, B, SW_TVM_OFF) == SW_TVM_OFF && !setway_void(&c, C1));

    /* The guest takes an exception to its own EL1 at A (a Stage-1 abort, a
     * breakpoint); its handler's first exit voids A's clean. A set/way
     * clean of the handler's own at B is held at B the same way, and the
     * return to A voids it in turn; A then starts over. */
    TEST_ASSERT(setway_begin(&c, A, dc) == dc && !setway_advance(&c, 0x40400000ULL));
    TEST_ASSERT(setway_void(&c, B));
    TEST_ASSERT(setway_begin(&c, B, SW_FLUSH) == SW_FLUSH && !setway_advance(&c, 0x40400000ULL));
    TEST_ASSERT(!setway_void(&c, B) && setway_begin(&c, B, 0U) == SW_FLUSH);
    TEST_ASSERT(c.ipa == 0x40400000ULL && setway_advance(&c, 0U));
    TEST_ASSERT(!setway_void(&c, A) && setway_begin(&c, A, dc) == dc && c.ipa == 0U);
    TEST_ASSERT(!setway_advance(&c, 0x40400000ULL) && setway_void(&c, B));
    TEST_ASSERT(setway_begin(&c, B, SW_FLUSH) == SW_FLUSH && !setway_advance(&c, 0x40400000ULL));
    TEST_ASSERT(setway_void(&c, A) && setway_begin(&c, A, dc) == dc && c.ipa == 0U);

    /* CPU_ON, reset, destroy and create zero the cursor (vpsci.c, vm.c),
     * and the load that follows turns delivery on (vgic_init). */
    TEST_ASSERT(!setway_advance(&c, 0x40400000ULL));
    c = (struct setway_clean){ 0 };
    TEST_ASSERT(!setway_void(&c, C1) && setway_begin(&c, A, dc) == dc && c.ipa == 0U);
    /* FWB: the first chunk is the last (stage2_clean_ram returns 0) */
    c = (struct setway_clean){ 0 };
    TEST_ASSERT(setway_begin(&c, A, dc) == dc && setway_advance(&c, 0U) && c.act == 0U);

    /* DC ISW / CSW / CISW; not DC IVAC (CRm 6 Op2 1), CVAC (Op1 3), ZVA. */
    TEST_ASSERT(setway_is_dc(1, 0, 7, 6, 2));
    TEST_ASSERT(setway_is_dc(1, 0, 7, 10, 2));
    TEST_ASSERT(setway_is_dc(1, 0, 7, 14, 2));
    TEST_ASSERT(!setway_is_dc(1, 0, 7, 6, 1));
    TEST_ASSERT(!setway_is_dc(1, 3, 7, 10, 1));
    TEST_ASSERT(!setway_is_dc(1, 3, 7, 4, 1));
    TEST_ASSERT(!setway_is_dc(3, 0, 7, 14, 2));

    /* The eleven TVM registers; not ID regs, ICC regs, or Op1 != 0. */
    u32 n = 0;
    for (u32 enc = 0; enc < 0x1000U; enc++)
        n += setway_is_tvm_reg(3, 0, enc) ? 1U : 0U;
    TEST_ASSERT(n == 11U);
    TEST_ASSERT(setway_is_tvm_reg(3, 0, TVM_SCTLR));
    TEST_ASSERT(setway_is_tvm_reg(3, 0, TVM_CONTEXTIDR));
    TEST_ASSERT(!setway_is_tvm_reg(3, 4, TVM_SCTLR));         /* SCTLR_EL2 */
    TEST_ASSERT(!setway_is_tvm_reg(1, 0, TVM_SCTLR));
    TEST_ASSERT(!setway_is_tvm_reg(3, 0, (12U << 8) | (12U << 4) | 4U)); /* ICC_CTLR */

    printf("setway %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
