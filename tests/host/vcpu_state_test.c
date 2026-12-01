/* SPDX-License-Identifier: BSD-3-Clause */
#include <vcpu_state.h>
#include "host_test.h"

/* Legal edges of the slice-A state machine (everything else must reject). */
static void check_edge(enum vcpu_state from, enum vcpu_event ev,
                       enum vcpu_state to)
{
    enum vcpu_state s = from;
    TEST_ASSERT(vcpu_state_step(&s, ev) == 0);
    TEST_ASSERT(s == to);
}

void test_vcpu_state(void)
{
    /* Every legal edge, exactly as pinned in the plan's transition table. */
    check_edge(VCPU_OFF, VCPU_EV_CPU_ON, VCPU_ON_PENDING);
    check_edge(VCPU_ON_PENDING, VCPU_EV_PICK, VCPU_RUNNABLE);
    check_edge(VCPU_RUNNABLE, VCPU_EV_LOAD, VCPU_RUNNING);
    check_edge(VCPU_RUNNING, VCPU_EV_BLOCK, VCPU_BLOCKED);
    check_edge(VCPU_BLOCKED, VCPU_EV_WAKE, VCPU_RUNNABLE);
    check_edge(VCPU_RUNNING, VCPU_EV_BLOCK_IO, VCPU_BLOCKED_IO);
    check_edge(VCPU_BLOCKED_IO, VCPU_EV_WAKE_IO, VCPU_RUNNABLE);
    check_edge(VCPU_RUNNING, VCPU_EV_OFF, VCPU_OFF);
    /* M11 B1: cooperative WFI yield */
    check_edge(VCPU_RUNNING, VCPU_EV_YIELD, VCPU_RUNNABLE);
    check_edge(VCPU_RUNNABLE, VCPU_EV_OFF, VCPU_OFF);
    check_edge(VCPU_BLOCKED, VCPU_EV_OFF, VCPU_OFF);
    check_edge(VCPU_BLOCKED_IO, VCPU_EV_OFF, VCPU_OFF);
    check_edge(VCPU_ON_PENDING, VCPU_EV_OFF, VCPU_OFF); /* SYSTEM_OFF sweep */

    /* HV-023b: an ordinary wake must not release an IO wait, and WAKE_IO must
     * not release a suspend block. */
    enum vcpu_state blocked_io = VCPU_BLOCKED_IO;
    TEST_ASSERT(vcpu_state_step(&blocked_io, VCPU_EV_WAKE) == -1);
    TEST_ASSERT(blocked_io == VCPU_BLOCKED_IO);
    enum vcpu_state blocked = VCPU_BLOCKED;
    TEST_ASSERT(vcpu_state_step(&blocked, VCPU_EV_WAKE_IO) == -1);
    TEST_ASSERT(blocked == VCPU_BLOCKED);

    /* The full matrix minus the legal edges above must reject and leave the
     * state untouched. */
    static const enum vcpu_state states[] = {
        VCPU_OFF, VCPU_ON_PENDING, VCPU_RUNNABLE, VCPU_RUNNING, VCPU_BLOCKED,
        VCPU_BLOCKED_IO,
    };
    static const enum vcpu_event events[] = {
        VCPU_EV_CPU_ON, VCPU_EV_PICK, VCPU_EV_LOAD,
        VCPU_EV_BLOCK, VCPU_EV_WAKE, VCPU_EV_OFF, VCPU_EV_YIELD,
        VCPU_EV_BLOCK_IO, VCPU_EV_WAKE_IO,
    };
    static const int legal[6][9] = {
        /*            CPU_ON PICK LOAD BLOCK WAKE OFF YIELD BLOCK_IO WAKE_IO */
        /* OFF       */ { 1, 0, 0, 0, 0, 0, 0, 0, 0 },
        /* ON_PENDING*/ { 0, 1, 0, 0, 0, 1, 0, 0, 0 },
        /* RUNNABLE  */ { 0, 0, 1, 0, 0, 1, 0, 0, 0 },
        /* RUNNING   */ { 0, 0, 0, 1, 0, 1, 1, 1, 0 },
        /* BLOCKED   */ { 0, 0, 0, 0, 1, 1, 0, 0, 0 },
        /* BLOCKED_IO*/ { 0, 0, 0, 0, 0, 1, 0, 0, 1 },
    };
    for (int i = 0; i < 6; i++) {
        enum vcpu_state stopping = states[i];
        TEST_ASSERT(vcpu_state_stop(&stopping) == states[i]);
        TEST_ASSERT(stopping == VCPU_OFF);
        for (int j = 0; j < 9; j++) {
            if (legal[i][j])
                continue;
            enum vcpu_state s = states[i];
            TEST_ASSERT(vcpu_state_step(&s, events[j]) == -1);
            TEST_ASSERT(s == states[i]);   /* illegal: untouched */
        }
    }

    /* Sweep sampled RUNNABLE, but LOAD wins before OFF: stop must report
     * RUNNING so the caller kicks, rather than reuse the stale sample. */
    enum vcpu_state s = VCPU_RUNNABLE;
    TEST_ASSERT(vcpu_state_step(&s, VCPU_EV_LOAD) == 0);
    TEST_ASSERT(vcpu_state_stop(&s) == VCPU_RUNNING);
    TEST_ASSERT(vcpu_state_step(&s, VCPU_EV_LOAD) == -1);
    TEST_ASSERT(s == VCPU_OFF);
}
