/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef HV_HYPERCALL_H
#define HV_HYPERCALL_H

/* The hypercall ABI itself (call numbers, error codes, dispatch) is generic
 * -- see <hypercall.h>. This header is what the arm64 trap entry includes:
 * the ABI, how arm64 puts a call number on the wire, and the SMCCC constants
 * only this port answers. */
#include <hypercall.h>

/* ADR-0034, an HVC in the SMCCC Vendor Specific Hypervisor Service
 * range (fast, SMC32, owner 6) carries the call number in its low 16 bits.
 * Owner 7 (0x87, the old wire) is no longer ours: NOT_SUPPORTED. */
#define HVC_VENDOR_BASE 0x86000000U
#define HVC_VENDOR_MASK 0xFFFF0000U

/* General Service Query "Call UID" of that range (DEN 0028, 0xFF01): guests
 * identify this hypervisor by w0..w3, the UUID a4d543c5-cc61-4cd5-876c-
 * 3f8376988e3b in KVM's packing (byte 0 in w0 bits 7:0). guest/hsm/hsm_main.c
 * holds the same four words. */
#define SMCCC_VENDOR_HYP_CALL_UID 0x8600FF01U
/* 0xFF00-0xFFFF of every range are SMCCC General Service Queries, never
 * hypercalls: module 0xFF of HC_NR is reserved (only test hooks use it). */
#define SMCCC_VENDOR_HYP_QUERY_MASK 0xFFFFFF00U
#define SMCCC_VENDOR_HYP_QUERIES    0x8600FF00U
#define HYPER_UID_W0 0xc543d5a4U
#define HYPER_UID_W1 0xd54c61ccU
#define HYPER_UID_W2 0x833f6c87U
#define HYPER_UID_W3 0x3b8e9876U

#define SMCCC_NOT_SUPPORTED  (~0ULL)
/* Function ID bit 30: SMC64; clear, an SMC32 call takes W-register arguments */
#define SMCCC_SMC64          (1U << 30)

/* SMCCC v1.x base functions (ARM DEN 0028 A). Answered in handle_hvc before
 * the PSCI dispatch: their service ranges overlap the 0x80/0xC0 calling
 * convention prefixes. */
#define SMCCC_VERSION           0x80000000U
#define SMCCC_ARCH_FEATURES     0x80000001U
#define SMCCC_VERSION_1_1       0x00010001U   /* major<<16 | minor */

#endif /* HV_HYPERCALL_H */
