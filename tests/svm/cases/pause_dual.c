/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Two-vCPU variant of pause_confirm.c (HV-004 T3 scenario 2): the target
 * brings up its own secondary so BOTH target counters must freeze during
 * HOLD on the shared-core profile.
 */
#define PAUSE_CONFIRM_TWO
#include "pause_confirm.c"
