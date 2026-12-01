/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef ARM64_EXIT_REASON_H
#define ARM64_EXIT_REASON_H

#include <vcpu_stats.h>

/* ESR_EL2.EC -> generic exit reason (HV-043). */
enum vcpu_exit_reason arm64_exit_reason(u32 ec);

#endif
