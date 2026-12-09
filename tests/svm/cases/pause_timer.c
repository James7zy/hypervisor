/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Timer/block/wake variant of pause_confirm.c (scenario 2):
 * the target's progress comes from virtual-timer wakes instead of a spin.
 */
#define PAUSE_CONFIRM_TIMER
#include "pause_confirm.c"
