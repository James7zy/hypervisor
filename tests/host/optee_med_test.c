/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Host test: the OP-TEE call filter. A fake firmware records what reaches
 * EL3 and answers with canned registers. Memory-free calls are forwarded
 * with their argument registers cleared; GET_SHM_CONFIG is answered here;
 * capabilities are filtered both ways; every other Trusted App / Trusted
 * OS ID -- swept exhaustively -- never reaches the firmware. A guest's
 * calls go out as client VM id + 1; VM_CREATED as the hypervisor, 0.
 */
#include "optee_med.h"
#include "host_test.h"

int tests_run;
int tests_failed;

static u32 fwd_calls;
static u64 fwd_seen[8];
static u16 fwd_client;
static u64 fw_answer[4];

static void fake_fw(u64 *x, u16 client)
{
    fwd_calls++;
    for (u32 i = 0; i < 8U; i++)
        fwd_seen[i] = x[i];
    fwd_client = client;
    for (u32 i = 0; i < 4U; i++)
        x[i] = fw_answer[i];
}

/* x0 = fid, x1..x7 = junk a guest might leave. */
static void load(u64 *x, u32 fid)
{
    x[0] = fid;
    for (u32 i = 1; i < 8U; i++)
        x[i] = 0x1111111111111111ULL * i;
    fwd_calls = 0;
}

static void forwarded_clean(u32 fid)
{
    u64 x[8];

    load(x, fid);
    fw_answer[0] = 0x0; fw_answer[1] = 0xA1; fw_answer[2] = 0xA2; fw_answer[3] = 0xA3;
    TEST_ASSERT(optee_mediate(x, 3, fake_fw));
    TEST_ASSERT(fwd_calls == 1U && fwd_client == 4U && fwd_seen[0] == fid);
    for (u32 i = 1; i < 8U; i++)
        TEST_ASSERT(fwd_seen[i] == 0U);  /* no guest junk reaches EL3; w7's
                                            client ID is the conduit's: VM id + 1 */
    TEST_ASSERT(x[0] == 0U && x[1] == 0xA1U && x[2] == 0xA2U && x[3] == 0xA3U);
}

static void shm_config(void)
{
    u64 x[8];

    load(x, 0xB2000007U);
    TEST_ASSERT(optee_mediate(x, 0, fake_fw));
    TEST_ASSERT(fwd_calls == 0U && x[0] == 7U);   /* ENOTAVAIL, locally */
}

/* guest caps in, OP-TEE caps out: (guest, firmware a0, firmware a1) ->
 * (caps sent, a0 seen, a1 seen). */
static void caps(u64 guest, u64 fa0, u64 fa1, u64 sent, u64 a0, u64 a1)
{
    u64 x[8];

    load(x, 0xB2000009U);
    x[1] = guest;
    fw_answer[0] = fa0; fw_answer[1] = fa1; fw_answer[2] = 0; fw_answer[3] = 0;
    TEST_ASSERT(optee_mediate(x, 1, fake_fw));
    TEST_ASSERT(fwd_calls == 1U && fwd_seen[1] == sent);
    for (u32 i = 2; i < 8U; i++)
        TEST_ASSERT(fwd_seen[i] == 0U);
    TEST_ASSERT(x[0] == a0);
    TEST_ASSERT(x[1] == a1);          /* on failure: the firmware's, untouched */
}

static bool allowed(u32 fid)
{
    return fid == 0xBF00FF01U || fid == 0xBF00FF03U || fid == 0xB2000000U ||
           fid == 0xB2000001U || fid == 0xB2000007U || fid == 0xB2000009U ||
           fid == 0xB200000AU || fid == 0xB200000BU;
}

int main(void)
{
    u64 x[8];

    forwarded_clean(0xBF00FF01U);   /* CALLS_UID */
    forwarded_clean(0xBF00FF03U);   /* CALLS_REVISION */
    forwarded_clean(0xB2000000U);   /* GET_OS_UUID */
    forwarded_clean(0xB2000001U);   /* GET_OS_REVISION */
    forwarded_clean(0xB200000AU);   /* DISABLE_SHM_CACHE */
    forwarded_clean(0xB200000BU);   /* ENABLE_SHM_CACHE */
    shm_config();

    /* unknown guest caps dropped; reserved SHM and unknown OP-TEE caps hidden */
    caps(0xFFFFFFFFULL, 0, 0xFFFFFFFFULL, 0x1, 0, 0x16);
    caps(0x0, 0, 0x5, 0x0, 0, 0x4);
    caps(0x0, 0, 0x1, 0x0, 7, 0x0);               /* no dynamic SHM: ENOTAVAIL */
    caps(0x1, 0xFFFFFFFFULL, 0x4, 0x1, 0xFFFFFFFFULL, 0x4); /* failure passes */
    caps(0x1, 0xFFFFFFFFULL, 0x0, 0x1, 0xFFFFFFFFULL, 0x0); /* ...unfiltered */

    /* VM_CREATED goes out as the hypervisor (client 0) naming VM id + 1 */
    fwd_calls = 0;
    fw_answer[0] = 7; fw_answer[1] = 0; fw_answer[2] = 0; fw_answer[3] = 0;
    TEST_ASSERT(optee_vm_created(2, fake_fw) == 7U);
    TEST_ASSERT(fwd_calls == 1U && fwd_client == 0U && fwd_seen[0] == 0xB200000DU &&
                fwd_seen[1] == 3U);
    for (u32 i = 2; i < 8U; i++)
        TEST_ASSERT(fwd_seen[i] == 0U);

    /* named refusals: memory-carrying, hypervisor-only, unknown, SMC64 */
    static const u32 refused[] = {
        0x32000004U, 0x32000003U, 0x32000012U, 0x32000013U,  /* CALL_WITH_ARG, RPC */
        0xB200000CU, 0xB200000DU, 0xB200000EU,               /* BOOT_SECONDARY, VM_* */
        0xB2000008U, 0xBF00FF00U, 0xB200000FU, 0xB2000010U, 0xB2000011U,
        0xB0000000U, 0x30000000U, 0xB3000000U,               /* Trusted App, other TOS */
        0xF2000000U, 0xF2000009U,                            /* SMC64 forms */
        0xB2010000U, 0xB2FF0009U, 0xBF01FF01U,               /* bits 23:16 set */
    };
    for (u32 i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        load(x, refused[i]);
        TEST_ASSERT(!optee_mediate(x, 0, fake_fw) && fwd_calls == 0U);
        TEST_ASSERT(x[0] == refused[i] && x[1] == 0x1111111111111111ULL);
    }

    /* every Trusted App / Trusted OS ID, fast and yielding, 32 and 64: only
     * the allow-list ever reaches the firmware */
    /* bits 63:32 of x0 are not part of the ID (SMCCC): ignored, not refused */
    load(x, 0xB2000000U);
    x[0] |= 0xFFFFFFFF00000000ULL;
    TEST_ASSERT(optee_mediate(x, 0, fake_fw) && fwd_calls == 1U);

    u32 leaks = 0, passed = 0;
    for (u32 oen = 48; oen < 64U; oen++)
        for (u32 top = 0; top < 4U; top++)
            for (u32 fn = 0; fn < 0x10000U; fn++) {
                u32 fid = (top << 30) | (oen << 24) | fn;

                load(x, fid);
                bool ok = optee_mediate(x, 0, fake_fw);
                if (ok != allowed(fid) || (fwd_calls != 0U) != (ok && fid != 0xB2000007U))
                    leaks++;
                passed += ok ? 1U : 0U;
            }
    TEST_ASSERT(leaks == 0U);
    TEST_ASSERT(passed == 8U);

    printf("optee mediator %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
