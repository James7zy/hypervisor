/* SPDX-License-Identifier: BSD-3-Clause */
/* x86 test guest "mmio1" (HV-053): "mmio" for VM1, ending in a guest page
 * walk through the device instead of an ADD to it. */
#define MMIO_WALK_FAULT 1
#include "mmio.S"
