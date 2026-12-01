/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * HV-022 / H-167 host test: the per-vCPU statistics contract. The counters
 * and the shell header are generic; the ESR_EL2.EC -> reason table is the
 * arm64 backend's (HV-043), compiled here from its asm-free arch file.
 */
#include <string.h>
#include <vcpu_stats.h>
#include "exit_reason.h"   /* arch/arm64: ESR_EL2.EC -> reason (HV-043) */
#include "host_test.h"

int tests_run;
int tests_failed;

static void test_reasons(void)
{
    TEST_ASSERT(VCPU_EXIT_WFX == 0);
    TEST_ASSERT(VCPU_EXIT_HVC == 1);
    TEST_ASSERT(VCPU_EXIT_SMC == 2);
    TEST_ASSERT(VCPU_EXIT_SYS == 3);
    TEST_ASSERT(VCPU_EXIT_DABT == 4);
    TEST_ASSERT(VCPU_EXIT_IABT == 5);
    TEST_ASSERT(VCPU_EXIT_OTHER == 6);
    TEST_ASSERT(VCPU_EXIT_COUNT == 8);   /* HV-041 added SERROR */

    /* ESR_EL2.EC values (ARM DDI0487). */
    TEST_ASSERT(arm64_exit_reason(0x01) == VCPU_EXIT_WFX);
    TEST_ASSERT(arm64_exit_reason(0x16) == VCPU_EXIT_HVC);
    TEST_ASSERT(arm64_exit_reason(0x17) == VCPU_EXIT_SMC);
    TEST_ASSERT(arm64_exit_reason(0x18) == VCPU_EXIT_SYS);
    TEST_ASSERT(arm64_exit_reason(0x20) == VCPU_EXIT_IABT);
    TEST_ASSERT(arm64_exit_reason(0x24) == VCPU_EXIT_DABT);
    TEST_ASSERT(arm64_exit_reason(0x2f) == VCPU_EXIT_SERROR);   /* HV-041 */
    TEST_ASSERT(arm64_exit_reason(0x00) == VCPU_EXIT_OTHER);
    TEST_ASSERT(arm64_exit_reason(0x3f) == VCPU_EXIT_OTHER);
}

static void test_header(void)
{
    const char *h = VCPU_STATS_HEADER;

    TEST_ASSERT(strncmp(h, "VM VCPU ", 8) == 0);
    TEST_ASSERT(strstr(h, "WFX HVC SMC SYS DABT IABT OTHER SERR MMIO") != NULL);
    TEST_ASSERT(strstr(h, "MMIO IRQH IRQS LINE MAINT KICK") != NULL);
}

static void test_block(void)
{
    struct vcpu_stats s;

    memset(&s, 0, sizeof(s));
    TEST_ASSERT(sizeof(s.exits) / sizeof(s.exits[0]) == VCPU_EXIT_COUNT);
    TEST_ASSERT(s.exits[VCPU_EXIT_DABT] == 0);
    TEST_ASSERT(s.mmio == 0 && s.virq_hw == 0 && s.kick == 0);
}

int main(void)
{
    test_reasons();
    test_header();
    test_block();

    printf("vcpu_stats %s (%d assertions)\n",
           tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
