/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_HYPERCALL_H
#define HV_HYPERCALL_H

/* The hypercall ABI itself (call numbers, error codes, dispatch) is generic
 * -- see <hypercall.h>. This header is what the arm64 trap entry includes:
 * the ABI, how arm64 puts a call number on the wire, and the SMCCC constants
 * only this port answers. */
#include <hypercall.h>

/* XL-010 (ADR-0034): an HVC in the SMCCC vendor-specific range carries the
 * call number in its low 16 bits (wire values unchanged since HV-005). */
#define HVC_VENDOR_BASE 0x87000000U
#define HVC_VENDOR_MASK 0xFFFF0000U

#define SMCCC_NOT_SUPPORTED  (~0ULL)

/* SMCCC v1.x base functions (ARM DEN 0028 A). Answered in handle_hvc before
 * the PSCI dispatch: their service ranges overlap the 0x80/0xC0 calling
 * convention prefixes. */
#define SMCCC_VERSION           0x80000000U
#define SMCCC_ARCH_FEATURES     0x80000001U
#define SMCCC_VERSION_1_1       0x00010001U   /* major<<16 | minor */

#endif /* HV_HYPERCALL_H */
