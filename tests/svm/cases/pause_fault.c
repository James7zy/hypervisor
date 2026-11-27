/* SPDX-License-Identifier: TBD */
/*
 * Controlled-red variant of pause_confirm.c: the Service pauses ITSELF, the
 * hypervisor rejects it, and the external oracle must fail through the guest
 * PHASE_FAIL path. A test target inverts the runner's exit code to assert it.
 */
#define PAUSE_CONFIRM_FAULT
#include "pause_confirm.c"
