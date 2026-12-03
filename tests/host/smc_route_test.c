/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-010 host test: the SMC routing decision, function ID x VM x board.
 * Local is what the hvc conduit answers; only Trusted App / Trusted OS calls
 * from a VM allowed to, on a board whose smc reaches firmware, are
 * forwarded; everything else
 * is denied whatever the VM or the board.
 */
#include "smc_route.h"
#include "host_test.h"

int tests_run;
int tests_failed;

/* The same answer for all four (VM, board) combinations. */
static void always(u32 fid, enum smc_route r)
{
    for (int vm = 0; vm < 2; vm++)
        for (int fw = 0; fw < 2; fw++)
            TEST_ASSERT(smc_route(fid, vm, fw) == r);
}

/* FORWARD only when the VM may and the board has smc firmware. */
static void tee(u32 fid)
{
    TEST_ASSERT(smc_route(fid, true, true) == SMC_FORWARD);
    TEST_ASSERT(smc_route(fid, true, false) == SMC_DENY);
    TEST_ASSERT(smc_route(fid, false, true) == SMC_DENY);
    TEST_ASSERT(smc_route(fid, false, false) == SMC_DENY);
}

int main(void)
{
    /* Arm Architecture: SMCCC_VERSION, ARCH_FEATURES, WORKAROUND_1. */
    always(0x80000000U, SMC_LOCAL);
    always(0x80000001U, SMC_LOCAL);
    always(0x80008000U, SMC_LOCAL);
    /* PSCI, SMC32 and SMC64: power stays with the hypervisor, never EL3. */
    always(0x84000000U, SMC_LOCAL);   /* PSCI_VERSION */
    always(0x84000008U, SMC_LOCAL);   /* SYSTEM_OFF */
    always(0x84000009U, SMC_LOCAL);   /* SYSTEM_RESET */
    always(0xC4000003U, SMC_LOCAL);   /* CPU_ON (SMC64) */
    always(0x84000060U, SMC_LOCAL);   /* FF-A_ERROR: Standard Secure, not the TEE route */
    /* Standard and Vendor Hypervisor: the hypercall ABI and its Call UID. */
    always(0x85000000U, SMC_LOCAL);
    always(0x86000001U, SMC_LOCAL);
    always(0x8600FF01U, SMC_LOCAL);

    /* CPU service, SiP, OEM, reserved: denied even from the Service VM. */
    always(0x81000000U, SMC_DENY);
    always(0x82000000U, SMC_DENY);
    always(0xC2000001U, SMC_DENY);
    always(0x83000000U, SMC_DENY);
    always(0x87000000U, SMC_DENY);
    always(0xAF000000U, SMC_DENY);    /* OEN 47, last reserved */
    /* Yielding calls outside the TEE, PSCI's number included. */
    always(0x04000000U, SMC_DENY);
    always(0x00000000U, SMC_DENY);

    /* Trusted Apps (48-49) and Trusted OS (50-63), fast and yielding. */
    tee(0xB0000000U);   /* OEN 48 */
    tee(0xB1000000U);   /* OEN 49 */
    tee(0xB2000000U);   /* OEN 50 */
    tee(0xBF00FF01U);   /* OEN 63: OP-TEE CALLS_UID */
    tee(0xF2000000U);   /* SMC64 Trusted OS */
    tee(0x32000004U);   /* yielding: OP-TEE CALL_WITH_ARG */
    tee(0x3F000000U);

    /* The whole table, fast SMC32: every OEN gets exactly one answer. */
    for (u32 oen = 0; oen < 64U; oen++) {
        u32 fid = 0x80000000U | (oen << 24);
        enum smc_route r = smc_route(fid, true, true);
        TEST_ASSERT(r == (oen >= 48U ? SMC_FORWARD
                          : (oen == 0U || (oen >= 4U && oen <= 6U)) ? SMC_LOCAL
                          : SMC_DENY));
    }

    printf("smc_route %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
