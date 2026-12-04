/* SPDX-License-Identifier: BSD-3-Clause */
/* DM-012/AMD: the port I/O table (ranges, directions, widths) and PCI
 * configuration mechanism #1 in front of the PCI core -- Linux's probe
 * (pci_check_type1 / pci_sanity_check) and 1/2/4-byte data-port access. */
#include <errno.h>
#include <stdio.h>
#include "host_test.h"
#include "inout.h"
#include "pci_conf1.h"
#include "pci_core.h"

int tests_run;
int tests_failed;

int vm_inject_msi(struct vmctx *ctx, uint64_t addr, uint32_t data, uint32_t devid)
{
    (void)ctx; (void)addr; (void)data; (void)devid;
    return -ENOSYS;
}
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    return 0;
}
/* H-284: pci_vm_created's window call (vmmapi.c, not linked). */
int vm_set_mmio_window(struct vmctx *ctx, uint64_t base, uint64_t size)
{
    (void)ctx; (void)base; (void)size;
    return 0;
}

static int pio(int write, int port, int bytes, uint32_t val, uint64_t *out)
{
    struct hv_hsm_io_req r = {
        .dir = write ? HV_HSM_IO_DIR_WRITE : HV_HSM_IO_DIR_READ,
        .addr = (uint64_t)port, .size = (uint64_t)bytes, .value = val,
        .type = HV_HSM_IO_TYPE_PORTIO,
    };
    int rc = emulate_inout(NULL, &r);

    if (out)
        *out = r.value;
    return rc;
}

static uint64_t in(int port, int bytes)
{
    uint64_t v = 0xA5A5A5A5A5ULL;

    TEST_ASSERT(pio(0, port, bytes, 0, &v) == 0);
    return v;
}

static void out(int port, int bytes, uint32_t v)
{
    TEST_ASSERT(pio(1, port, bytes, v, NULL) == 0);
}

static int last_port, last_bytes, last_in, calls;

static int h(struct vmctx *ctx, int vcpu, int in_, int port, int bytes, uint32_t *eax, void *arg)
{
    (void)ctx; (void)vcpu; (void)arg;
    last_port = port; last_bytes = bytes; last_in = in_; calls++;
    if (in_)
        *eax = 0xFFFFFF00U | (uint32_t)(port & 0xFF);   /* junk above the width */
    return 0;
}

static void test_table(void)
{
    struct inout_port a = { "a", 0x60, 4, IOPORT_F_IN, h, NULL };
    struct inout_port b = { "b", 0x62, 2, IOPORT_F_INOUT, h, NULL };
    struct inout_port c = { "c", 0x70, 2, IOPORT_F_INOUT, h, NULL };
    uint64_t v;

    TEST_ASSERT(register_inout(&a) == 0);
    TEST_ASSERT(register_inout(&b) == -EEXIST);                       /* 0x62 inside a */
    TEST_ASSERT(register_inout(&(struct inout_port){ "x", 0xFFFF, 2, IOPORT_F_IN, h, NULL }) == -EINVAL);
    TEST_ASSERT(register_inout(&(struct inout_port){ "x", 0x80, 0, IOPORT_F_IN, h, NULL }) == -EINVAL);
    TEST_ASSERT(register_inout(&(struct inout_port){ "x", 0x80, 1, 0, h, NULL }) == -EINVAL);
    TEST_ASSERT(register_inout(&(struct inout_port){ "x", 0x80, 1, IOPORT_F_IN, NULL, NULL }) == -EINVAL);
    TEST_ASSERT(register_inout(&c) == 0);

    /* A 1-byte IN cuts the handler's junk to the width; the port is the
     * request's own, not the range base. */
    TEST_ASSERT(pio(0, 0x61, 1, 0, &v) == 0 && v == 0x61 && last_port == 0x61 && last_bytes == 1);
    TEST_ASSERT(pio(0, 0x62, 2, 0, &v) == 0 && v == 0xFF62);
    /* An IN-only range refuses OUT; a straddling or odd-width access misses. */
    calls = 0;
    TEST_ASSERT(pio(1, 0x60, 1, 0, NULL) == -ESRCH);
    TEST_ASSERT(pio(0, 0x63, 2, 0, NULL) == -ESRCH);
    TEST_ASSERT(pio(0, 0x60, 3, 0, NULL) == -ESRCH);
    TEST_ASSERT(pio(0, 0x60, 8, 0, NULL) == -ESRCH);
    TEST_ASSERT(pio(0, 0x6F, 2, 0, NULL) == -ESRCH);
    TEST_ASSERT(calls == 0);
    /* OUT hands the value over; the request's value stays as it was. */
    TEST_ASSERT(pio(1, 0x71, 1, 0x5A, &v) == 0 && last_in == 0 && v == 0x5A);

    TEST_ASSERT(unregister_inout(&(struct inout_port){ "c", 0x70, 1, 0, h, NULL }) == -ENOENT);
    TEST_ASSERT(unregister_inout(&c) == 0 && unregister_inout(&a) == 0);
    TEST_ASSERT(pio(0, 0x61, 1, 0, NULL) == -ESRCH);
    /* The table fills up. */
    for (int i = 0; i < (int)INOUT_PORTS_MAX; i++)
        TEST_ASSERT(register_inout(&(struct inout_port){ "f", 0x100 + i, 1, IOPORT_F_IN, h, NULL }) == 0);
    TEST_ASSERT(register_inout(&(struct inout_port){ "f", 0x200, 1, IOPORT_F_IN, h, NULL }) == -ENOSPC);
    for (int i = 0; i < (int)INOUT_PORTS_MAX; i++)
        TEST_ASSERT(unregister_inout(&(struct inout_port){ "f", 0x100 + i, 1, 0, NULL, NULL }) == 0);
}

#define CF8(bus, dev, fn, reg) (0x80000000U | (bus) << 16 | (dev) << 11 | (fn) << 8 | (reg))

static void test_conf1(void)
{
    TEST_ASSERT(x86_pci_init(NULL) == 0);

    /* pci_check_type1: save CF8, write the enable bit, read it back. */
    TEST_ASSERT(in(0xCF8, 4) == 0);
    out(0xCF8, 4, 0x80000000U);
    TEST_ASSERT(in(0xCF8, 4) == 0x80000000U);
    /* The reserved bits 30:24 and 1:0 read 0. */
    out(0xCF8, 4, 0xFFFFFFFFU);
    TEST_ASSERT(in(0xCF8, 4) == 0x80FFFFFCU);
    /* outb(0x01, 0xCFB) (the type 2 probe) changes nothing; narrow reads are ones. */
    out(0xCFB, 1, 0x01);
    TEST_ASSERT(in(0xCF8, 4) == 0x80FFFFFCU);
    TEST_ASSERT(in(0xCF8, 1) == 0xFF && in(0xCFA, 2) == 0xFFFF);

    /* pci_sanity_check: 00:00.0 is a host bridge (class 0x0600). */
    out(0xCF8, 4, CF8(0, 0, 0, 0x08));
    TEST_ASSERT((in(0xCFC, 4) >> 16) == 0x0600);
    TEST_ASSERT(in(0xCFE, 2) == 0x0600);                  /* the upper half */
    TEST_ASSERT(in(0xCFF, 1) == 0x06 && in(0xCFE, 1) == 0x00);
    out(0xCF8, 4, CF8(0, 0, 0, 0x00));
    uint32_t id = (uint32_t)in(0xCFC, 4);
    TEST_ASSERT(id == 0x12751275U);
    TEST_ASSERT(in(0xCFC, 2) == (id & 0xFFFF) && in(0xCFD, 1) == ((id >> 8) & 0xFF));

    /* An empty slot, another bus and a function past 0 read all ones. */
    out(0xCF8, 4, CF8(0, 1, 0, 0x00));
    TEST_ASSERT(in(0xCFC, 4) == 0xFFFFFFFFU);
    out(0xCF8, 4, CF8(1, 0, 0, 0x00));
    TEST_ASSERT(in(0xCFC, 4) == 0xFFFFFFFFU);
    out(0xCF8, 4, CF8(0, 0, 1, 0x00));
    TEST_ASSERT(in(0xCFC, 2) == 0xFFFF);

    /* A data write lands at register + the port's low bits: the interrupt
     * line (0x3C) through CFC, then a 1-byte write at CFD reaches 0x3D, read-only. */
    out(0xCF8, 4, CF8(0, 0, 0, 0x3C));
    out(0xCFC, 1, 0x0B);
    TEST_ASSERT(in(0xCFC, 1) == 0x0B);
    uint64_t pin = in(0xCFD, 1);
    out(0xCFD, 1, 0x7);
    TEST_ASSERT(in(0xCFD, 1) == pin);

    /* With the enable bit clear the data port is an empty bus. */
    out(0xCF8, 4, 0x00000008U);
    TEST_ASSERT(in(0xCFC, 4) == 0xFFFFFFFFU);
    out(0xCFC, 4, 0x12345678U);                            /* dropped */
    out(0xCF8, 4, CF8(0, 0, 0, 0x08));
    TEST_ASSERT((in(0xCFC, 4) >> 16) == 0x0600);

    /* DM-006/AMD: INTx lines rotate over GSI 16-19 by slot and pin, as
     * PCI0's _PRT says (x86_boot_intx_gsi; layout test checks the base). */
    TEST_ASSERT(pci_intx_gsi(0, 0) == 16 && pci_intx_gsi(1, 0) == 17 && pci_intx_gsi(3, 0) == 19 &&
                pci_intx_gsi(4, 0) == 16 && pci_intx_gsi(1, 3) == 16 && pci_intx_gsi(31, 1) == 16 &&
                pci_intx_gsi(30, 2) == 20);                    /* the hypervisor's watchdog */

    /* The DM sets PCI up once; a second init is refused (ports taken). */
    TEST_ASSERT(x86_pci_init(NULL) != 0);
}

int main(void)
{
    test_table();
    test_conf1();
    printf("pci_conf1 %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
