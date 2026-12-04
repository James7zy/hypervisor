/* SPDX-License-Identifier: BSD-3-Clause */
/* HSM-011: the collector's reader (misc/debug_tools/hyper_trace/sbuf_reader.c)
 * against a ring this test fills as the hypervisor does in drop mode
 * (hypervisor/debug/sbuf.c sbuf_put): entry, then tail; full drops. */
#include <string.h>
#include "host_test.h"
#include "sbuf_reader.h"

int tests_run;
int tests_failed;

#define NUM 4U                                  /* holds NUM - 1 entries */
#define ELE HV_HSM_SBUF_TRACE_ELE
#define LEN (HV_HSM_SBUF_HEAD + NUM * ELE)

static _Alignas(64) unsigned char mem[HV_HSM_SBUF_HEAD + 2U * HV_HSM_SBUF_LOG_ELE];
static struct hv_hsm_sbuf *const sb = (struct hv_hsm_sbuf *)mem;

static void init(unsigned int ele, unsigned int num)
{
    memset(mem, 0, sizeof(mem));
    sb->magic = HV_HSM_SBUF_MAGIC;
    sb->ele_size = ele;
    sb->ele_num = num;
    sb->size = ele * num;
}

/* The producer: 1 put, 0 full (dropped). */
static int put(unsigned char tag)
{
    unsigned int next = sb->tail + ELE == sb->size ? 0U : sb->tail + ELE;

    if (next == sb->head)
        return 0;
    memset(mem + HV_HSM_SBUF_HEAD + sb->tail, tag, ELE);
    sb->tail = next;
    return 1;
}

static void test_open(void)
{
    struct sbuf_reader r;

    init(ELE, NUM);
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == 0 && r.ele_size == ELE && r.size == NUM * ELE &&
                r.taken == 0 && r.full == 0);
    sb->flags = HV_HSM_SBUF_OVERRUN_CNT_EN;     /* counting alone changes nothing here */
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == 0);
    sb->flags = HV_HSM_SBUF_OVERWRITE_EN;       /* the writer would move head */
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == -1);
    init(ELE, NUM);
    sb->magic ^= 1U;
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == -1);
    init(48U, 2U);                              /* not an entry size of ours */
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == -1);
    init(ELE, 1U);
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == -1);
    init(ELE, NUM);
    sb->size += ELE;                            /* size != num * ele */
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == -1);
    init(ELE, NUM);
    TEST_ASSERT(sbuf_open(&r, sb, LEN - 1U) == -1);     /* past the mapping */
    init(HV_HSM_SBUF_LOG_ELE, 2U);              /* a log buffer, exactly its mapping */
    TEST_ASSERT(sbuf_open(&r, sb, sizeof(mem)) == 0 && r.ele_size == HV_HSM_SBUF_LOG_ELE);
    init(HV_HSM_SBUF_LOG_ELE, 0x40000000U);     /* num * size wraps 32 bits */
    sb->size = HV_HSM_SBUF_LOG_ELE * 0x40000000U;
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == -1);
}

/* In order, across the wrap, until empty; out untouched when empty. */
static void test_order_and_wrap(void)
{
    struct sbuf_reader r;
    unsigned char out[ELE], want[ELE];
    unsigned char tag = 1;

    init(ELE, NUM);
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == 0);
    memset(out, 0xEE, sizeof(out));
    TEST_ASSERT(sbuf_take(&r, out) == 0 && out[0] == 0xEE && sb->head == 0);
    for (int round = 0; round < 5; round++) {   /* 10 entries: head wraps twice */
        TEST_ASSERT(put(tag) == 1 && put((unsigned char)(tag + 1)) == 1);
        for (int k = 0; k < 2; k++, tag++) {
            memset(want, tag, sizeof(want));
            TEST_ASSERT(sbuf_take(&r, out) == 1 && memcmp(out, want, ELE) == 0);
        }
        TEST_ASSERT(sbuf_take(&r, out) == 0 && sb->head == sb->tail);
    }
    TEST_ASSERT(r.taken == 10 && r.full == 0 && sb->head == (10U % NUM) * ELE);
}

/* Full: the producer drops; the reader counts the full ring once per time
 * it finds it so, and drains it whole. */
static void test_full(void)
{
    struct sbuf_reader r;
    unsigned char out[ELE];

    init(ELE, NUM);
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == 0);
    TEST_ASSERT(put(1) == 1 && put(2) == 1 && put(3) == 1 && put(4) == 0);
    TEST_ASSERT(sbuf_take(&r, out) == 1 && out[0] == 1 && r.full == 1);
    TEST_ASSERT(sbuf_take(&r, out) == 1 && out[0] == 2 && r.full == 1);
    TEST_ASSERT(put(5) == 1 && put(6) == 1 && put(7) == 0);    /* full again */
    TEST_ASSERT(sbuf_take(&r, out) == 1 && out[0] == 3 && r.full == 2);
    TEST_ASSERT(sbuf_take(&r, out) == 1 && out[0] == 5);
    TEST_ASSERT(sbuf_take(&r, out) == 1 && out[0] == 6);
    TEST_ASSERT(sbuf_take(&r, out) == 0 && r.taken == 5 && r.full == 2);
}

/* A corrupt head or tail: refused, nothing read, nothing in the buffer
 * written -- also when the header claims a bigger ring after the open. */
static void test_corrupt(void)
{
    static const struct { unsigned int head, tail; } bad[] = {
        { NUM * ELE, 0 }, { NUM * ELE + ELE, ELE }, { ELE / 2U, ELE }, { 0, NUM * ELE },
        { ELE, ELE + 1U }, { 0xFFFFFFE0U, 0 }, { 0, 0xFFFFFFE0U },
    };
    struct sbuf_reader r;
    unsigned char out[ELE], before[LEN];

    for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        init(ELE, NUM);
        TEST_ASSERT(sbuf_open(&r, sb, LEN) == 0);
        TEST_ASSERT(put(9) == 1);
        sb->head = bad[i].head;
        sb->tail = bad[i].tail;
        memcpy(before, mem, LEN);
        memset(out, 0xEE, sizeof(out));
        TEST_ASSERT(sbuf_take(&r, out) == -1);
        TEST_ASSERT(memcmp(before, mem, LEN) == 0 && out[0] == 0xEE && r.taken == 0);
    }
    init(ELE, NUM);
    TEST_ASSERT(sbuf_open(&r, sb, LEN) == 0);
    sb->size = 1U << 20;                        /* the open's geometry stands */
    sb->ele_num = (1U << 20) / ELE;
    sb->head = NUM * ELE;                       /* only head, then only tail, past it */
    sb->tail = 0;
    TEST_ASSERT(sbuf_take(&r, out) == -1 && sb->head == NUM * ELE);
    sb->head = 0;
    sb->tail = NUM * ELE;
    TEST_ASSERT(sbuf_take(&r, out) == -1 && sb->head == 0);
}

int main(void)
{
    test_open();
    test_order_and_wrap();
    test_full();
    test_corrupt();
    printf("hyper_trace %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
