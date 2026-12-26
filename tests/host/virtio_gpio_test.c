/* SPDX-License-Identifier: BSD-3-Clause */
/* the virtio-gpio backend driven through the virtio-mmio registers
 * like a guest driver. The gpiochip is a fake behind ioctl
 * (-Wl,--wrap=ioctl); its line request is a pipe, so edge events are
 * written into it and every config, value and line that reaches the chip
 * is known exactly. */
#include <errno.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/gpio.h>
#include <linux/virtio_gpio.h>
#include <linux/virtio_mmio.h>
#include "host_test.h"
#include "mem.h"
#include "virtio.h"
#include "virtio_gpio.h"

int tests_run;
int tests_failed;

#define GMEM 0x10000U
static _Alignas(4096) uint8_t gmem[GMEM];

void *paddr_guest2host(struct vmctx *ctx, uint64_t gpa, size_t len)
{
    (void)ctx;
    if (gpa >= GMEM || len > GMEM - gpa)
        return NULL;
    return gmem + gpa;
}

static int pulses;
int vm_set_gsi_irq(struct vmctx *ctx, uint32_t gsi, uint32_t op)
{
    (void)ctx; (void)gsi; (void)op;
    pulses++;
    return 0;
}

int vm_ioeventfd(struct vmctx *ctx, struct hv_hsm_ioeventfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

int vm_irqfd(struct vmctx *ctx, struct hv_hsm_irqfd *a)
{
    (void)ctx; (void)a;
    return -ENOSYS;
}

/* The loop's source: its callback, run by hand after an event is written. */
static void (*source)(void *);
static int source_fd = -1, source_on;
int dm_add_fd(int fd, void (*cb)(void *), void *arg)
{
    (void)arg;
    source = cb;
    source_fd = fd;
    return 0;
}

void dm_enable_fd(int fd, int on)
{
    TEST_ASSERT(fd == source_fd);
    source_on = on;
}

/* The fake chip on fd CHIP (4 lines); its line request is pipe p[0]. */
#define CHIP 77
static int p[2], busy, fail_config, configs, sets, gets;
static uint64_t chip_bits;                  /* line values, by request index */
static struct gpio_v2_line_request lastreq;
static struct gpio_v2_line_config lastcfg;
static struct gpio_v2_line_values lastset;

int __real_ioctl(int fd, unsigned long req, ...);
int __wrap_ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (fd == CHIP && req == GPIO_GET_CHIPINFO_IOCTL) {
        *(struct gpiochip_info *)arg = (struct gpiochip_info){ .name = "gpiochip0", .lines = 4 };
        return 0;
    }
    if (fd == CHIP && req == GPIO_V2_GET_LINE_IOCTL) {
        struct gpio_v2_line_request *r = arg;
        lastreq = *r;
        if (busy) {
            errno = EBUSY;
            return -1;
        }
        r->fd = p[0];
        return 0;
    }
    if (fd == p[0] && req == GPIO_V2_LINE_SET_CONFIG_IOCTL) {
        configs++;
        if (fail_config) {
            errno = EIO;
            return -1;
        }
        lastcfg = *(struct gpio_v2_line_config *)arg;
        return 0;
    }
    if (fd == p[0] && req == GPIO_V2_LINE_GET_VALUES_IOCTL) {
        struct gpio_v2_line_values *v = arg;
        gets++;
        v->bits = chip_bits & v->mask;
        return 0;
    }
    if (fd == p[0] && req == GPIO_V2_LINE_SET_VALUES_IOCTL) {
        sets++;
        lastset = *(struct gpio_v2_line_values *)arg;
        return 0;
    }
    if (fd == CHIP || fd == p[0]) {
        errno = ENOTTY;
        return -1;
    }
    return __real_ioctl(fd, req, arg);
}

#define IPA 0x0b000c00ULL
#define QS  16U
/* Queue q's rings at 0x1000 * (q + 1); chain c's descriptor i at AT(c, i). */
#define RING(q)   (gmem + 0x1000 * ((q) + 1))
#define DESC(q, i) (((struct vring_desc *)RING(q))[i])
#define AVAIL(q)  ((struct vring_avail *)(RING(q) + 0x100))
#define USED(q)   ((struct vring_used *)(RING(q) + 0x200))
#define AT(c, i)  (gmem + 0x8000 + 0x100 * (c) + 0x20 * (i))

static uint64_t rd(uint64_t off)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_READ, .addr = IPA + off, .size = 4 };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
    return r.value;
}
static void wr(uint64_t off, uint64_t v)
{
    struct hv_hsm_io_req r = { .dir = HV_HSM_IO_DIR_WRITE, .addr = IPA + off, .size = 4, .value = v };
    TEST_ASSERT(emulate_mem(NULL, &r) == 0);
}

static unsigned next_desc[2];
static void bring_up(void)
{
    const uint32_t ok = VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER |
                        VIRTIO_CONFIG_S_FEATURES_OK;

    memset(gmem, 0, sizeof(gmem));
    next_desc[0] = next_desc[1] = 0;
    wr(VIRTIO_MMIO_STATUS, 0);
    wr(VIRTIO_MMIO_STATUS, VIRTIO_CONFIG_S_ACKNOWLEDGE | VIRTIO_CONFIG_S_DRIVER);
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);                 /* F_IRQ */
    wr(VIRTIO_MMIO_DRIVER_FEATURES_SEL, 1);
    wr(VIRTIO_MMIO_DRIVER_FEATURES, 1);                 /* VERSION_1 */
    wr(VIRTIO_MMIO_STATUS, ok);
    TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_FEATURES_OK);
    for (unsigned q = 0; q < 2; q++) {
        wr(VIRTIO_MMIO_QUEUE_SEL, q);
        wr(VIRTIO_MMIO_QUEUE_NUM, QS);
        wr(VIRTIO_MMIO_QUEUE_DESC_LOW, (uint32_t)(RING(q) - gmem));
        wr(VIRTIO_MMIO_QUEUE_AVAIL_LOW, (uint32_t)((uint8_t *)AVAIL(q) - gmem));
        wr(VIRTIO_MMIO_QUEUE_USED_LOW, (uint32_t)((uint8_t *)USED(q) - gmem));
        wr(VIRTIO_MMIO_QUEUE_READY, 1);
    }
    wr(VIRTIO_MMIO_STATUS, ok | VIRTIO_CONFIG_S_DRIVER_OK);
}

/* Put chain c of n descriptors (len[i], flags fl[i]) on queue q. */
static uint16_t queue(unsigned q, unsigned c, unsigned n, const uint32_t *len, const uint16_t *fl)
{
    uint16_t head = (uint16_t)(next_desc[q] % QS);

    for (unsigned i = 0; i < n; i++) {
        unsigned d = next_desc[q]++ % QS;
        DESC(q, d) = (struct vring_desc){ .addr = (uint64_t)(AT(c, i) - gmem), .len = len[i],
            .flags = (uint16_t)(fl[i] | (i + 1 < n ? VRING_DESC_F_NEXT : 0)),
            .next = (uint16_t)(next_desc[q] % QS) };
    }
    AVAIL(q)->ring[AVAIL(q)->idx % QS] = head;
    AVAIL(q)->idx++;
    return head;
}

static const uint16_t R = 0, W = VRING_DESC_F_WRITE;

/* Used entries since `from` on queue q: how many, and the last's id/len. */
static unsigned used_since(unsigned q, uint16_t from, uint32_t *id, uint32_t *len)
{
    unsigned n = (uint16_t)(USED(q)->idx - from);

    if (n) {
        *id = USED(q)->ring[(USED(q)->idx - 1) % QS].id;
        *len = USED(q)->ring[(USED(q)->idx - 1) % QS].len;
    }
    return n;
}

/* One request on the requestq; *val gets the response's value. Returns
 * its status, or -1 if it did not come back with used length 2. */
static int req(uint16_t type, uint16_t gpio, uint32_t value, uint8_t *val)
{
    uint8_t r[8] = { (uint8_t)type, (uint8_t)(type >> 8), (uint8_t)gpio, (uint8_t)(gpio >> 8),
                     (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16),
                     (uint8_t)(value >> 24) };
    uint16_t u0 = USED(0)->idx, h;
    uint32_t id = 0, len = 0;

    memcpy(AT(0, 0), r, sizeof(r));
    memset(AT(0, 1), 0xEE, 2);
    h = queue(0, 0, 2, (uint32_t[]){ 8, 2 }, (uint16_t[]){ R, W });
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
    if (used_since(0, u0, &id, &len) != 1 || id != h || len != 2)
        return -1;
    if (val)
        *val = AT(0, 1)[1];
    return AT(0, 1)[0];
}

/* An eventq buffer for `gpio` as chain c; the number of buffers returned. */
static unsigned irqbuf(unsigned c, uint16_t gpio, uint16_t *head)
{
    uint16_t u0 = USED(1)->idx;
    uint32_t id, len;

    memcpy(AT(c, 0), &gpio, 2);
    *AT(c, 1) = 0xEE;
    *head = queue(1, c, 2, (uint32_t[]){ 2, 1 }, (uint16_t[]){ R, W });
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    return used_since(1, u0, &id, &len);
}

static void edge(uint32_t line)
{
    struct gpio_v2_line_event e = { .id = GPIO_V2_LINE_EVENT_RISING_EDGE, .offset = line };
    TEST_ASSERT(write(p[1], &e, sizeof(e)) == (ssize_t)sizeof(e));
    source(NULL);
}

#define OK  VIRTIO_GPIO_STATUS_OK
#define ERR VIRTIO_GPIO_STATUS_ERR
#define IN  GPIO_V2_LINE_FLAG_INPUT
#define OUT GPIO_V2_LINE_FLAG_OUTPUT
#define RISE GPIO_V2_LINE_FLAG_EDGE_RISING

int main(void)
{
    uint8_t allow[VIRTIO_GPIO_LINES], v = 0;
    unsigned long long ok, failed, refused, malformed, events;
    uint32_t id = 0, len = 0;
    uint16_t h, h2, u0;
    int chip;

    setvbuf(stdout, NULL, _IONBF, 0);       /* FAIL lines survive a crash */
    TEST_ASSERT(pipe(p) == 0);

    /* The option: decimal chip, distinct decimal lines below 64. */
    TEST_ASSERT(virtio_gpio_parse("12:0,63", &chip, allow) == 0 && chip == 12 &&
                allow[0] && allow[63] && !allow[1]);
    static const char *bad[] = { "", "0", "0:", "x:1", "0:1,1", "0:64", "0:-1", "0:1,",
                                 "0:,1", "0:1:3", "-1:1", "0:1;2", "0:a" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        TEST_ASSERT(virtio_gpio_parse(bad[i], &chip, allow) == -EINVAL);
    TEST_ASSERT(virtio_gpio_parse("0:5", &chip, allow) == 0);

    /* A line the chip lacks; lines the Service VM uses; then lines 1 and
     * 3 in one input request (bits 0 and 1). */
    const struct virtio_where w = { .ipa = IPA, .irq = 103, .slot = -1 };
    TEST_ASSERT(virtio_gpio_init(NULL, &w, CHIP, allow) == -EINVAL);
    TEST_ASSERT(virtio_gpio_parse("0:3,1", &chip, allow) == 0 && chip == 0);
    busy = 1;
    TEST_ASSERT(virtio_gpio_init(NULL, &w, CHIP, allow) == -EBUSY);
    busy = 0;
    TEST_ASSERT(virtio_gpio_init(NULL, &w, CHIP, allow) == 0);
    TEST_ASSERT(lastreq.num_lines == 2 && lastreq.offsets[0] == 1 && lastreq.offsets[1] == 3 &&
                lastreq.config.flags == IN && lastreq.config.num_attrs == 0 &&
                strcmp(lastreq.consumer, "hyper-dm") == 0);
    TEST_ASSERT(source_fd == p[0] && source_on == 1);
    TEST_ASSERT(virtio_gpio_init(NULL, &(struct virtio_where){ .ipa = IPA + 0x200, .irq = 104,
                                 .slot = -1 }, CHIP, allow) == -EBUSY);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_ID) == 41);
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 0);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);  /* F_IRQ */
    wr(VIRTIO_MMIO_DEVICE_FEATURES_SEL, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_DEVICE_FEATURES) == 1);  /* VERSION_1 */
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG) == 4);           /* ngpio: lines 0-3 */
    TEST_ASSERT(rd(VIRTIO_MMIO_CONFIG + 4) == 0);       /* no names */
    bring_up();
    TEST_ASSERT(configs == 1 && lastcfg.flags == IN && lastcfg.num_attrs == 0);  /* its reset */
    configs = 0;

    /* Direction and values. Linux's direction_output: the value first
     * (kept, the line is an input), then OUT -- one config with line 1's
     * flags and its value. */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_GET_DIRECTION, 1, 0, &v) == OK && v == VIRTIO_GPIO_DIRECTION_IN);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_VALUE, 1, 1, NULL) == OK && sets == 0);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_DIRECTION, 1, VIRTIO_GPIO_DIRECTION_OUT, NULL) == OK);
    TEST_ASSERT(configs == 1 && lastcfg.flags == IN && lastcfg.num_attrs == 2 &&
                lastcfg.attrs[0].attr.id == GPIO_V2_LINE_ATTR_ID_FLAGS &&
                lastcfg.attrs[0].attr.flags == OUT && lastcfg.attrs[0].mask == 1 &&
                lastcfg.attrs[1].attr.id == GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES &&
                lastcfg.attrs[1].attr.values == 1 && lastcfg.attrs[1].mask == 1);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_GET_DIRECTION, 1, 0, &v) == OK && v == VIRTIO_GPIO_DIRECTION_OUT);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_VALUE, 1, 0, NULL) == OK && sets == 1 &&
                lastset.bits == 0 && lastset.mask == 1);
    chip_bits = 2;                                      /* line 3 high */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_GET_VALUE, 3, 0, &v) == OK && v == 1 && gets == 1);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_GET_VALUE, 1, 0, &v) == OK && v == 0 && gets == 2);

    /* Off the list (0, 2) or past ngpio (4, 63): ERR, the chip untouched. */
    for (uint16_t l = 0; l < 64; l++) {
        if (l == 1 || l == 3)
            continue;
        TEST_ASSERT(req(VIRTIO_GPIO_MSG_GET_VALUE, l, 0, &v) == ERR && v == 0);
        TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_DIRECTION, l, VIRTIO_GPIO_DIRECTION_OUT, NULL) == ERR);
    }
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 0xFFFF, 1, NULL) == ERR);
    TEST_ASSERT(configs == 1 && gets == 2 && sets == 1);

    /* Not supported: names, unknown types and values, level interrupts. */
    TEST_ASSERT(req(0x0001, 1, 0, NULL) == ERR);       /* GET_NAMES */
    TEST_ASSERT(req(0x0007, 1, 0, NULL) == ERR);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_DIRECTION, 1, 3, NULL) == ERR);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_VALUE, 1, 2, NULL) == ERR);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 4, NULL) == ERR);   /* LEVEL_HIGH */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 8, NULL) == ERR);   /* LEVEL_LOW */
    TEST_ASSERT(configs == 1 && sets == 1);
    /* An output has no edges: the chip is not asked. */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 1, 1, NULL) == ERR && configs == 1);

    /* A rising edge on line 3: input + rising, line 1 still driven 0. */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 1, NULL) == OK && configs == 2);
    TEST_ASSERT(lastcfg.num_attrs == 3 && lastcfg.attrs[0].attr.flags == OUT &&
                lastcfg.attrs[0].mask == 1 && lastcfg.attrs[1].attr.flags == (IN | RISE) &&
                lastcfg.attrs[1].mask == 2 && lastcfg.attrs[2].attr.values == 0 &&
                lastcfg.attrs[2].mask == 1);
    /* Its buffer is held; the edge returns it VALID (used 1) and interrupts. */
    int p0 = pulses;
    TEST_ASSERT(irqbuf(0, 3, &h) == 0);
    edge(3);
    TEST_ASSERT(used_since(1, (uint16_t)(USED(1)->idx - 1), &id, &len) == 1 && id == h &&
                len == 1 && *AT(0, 1) == VIRTIO_GPIO_IRQ_STATUS_VALID && pulses == p0 + 1);
    /* With no buffer the edge is latched, two coalesce into one report
     * when the buffer comes; the source was drained (still enabled). */
    u0 = USED(1)->idx;
    edge(3);
    edge(3);
    TEST_ASSERT(USED(1)->idx == u0 && source_on == 1);
    TEST_ASSERT(irqbuf(1, 3, &h) == 1 && *AT(1, 1) == VIRTIO_GPIO_IRQ_STATUS_VALID);
    TEST_ASSERT(irqbuf(1, 3, &h) == 0);                 /* held again: nothing pending */
    /* A second buffer for the line, and buffers for lines off the list:
     * used length 0, untouched; the held one stays held. */
    TEST_ASSERT(irqbuf(2, 3, &h2) == 1 && *AT(2, 1) == 0xEE &&
                USED(1)->ring[(USED(1)->idx - 1) % QS].len == 0);
    TEST_ASSERT(irqbuf(2, 2, &h2) == 1 && *AT(2, 1) == 0xEE);
    TEST_ASSERT(irqbuf(2, 9, &h2) == 1 && *AT(2, 1) == 0xEE);
    /* An edge on a line without an interrupt type, or off the list: none. */
    u0 = USED(1)->idx;
    edge(1);
    edge(2);
    edge(99);
    TEST_ASSERT(USED(1)->idx == u0);
    /* IRQ_TYPE NONE hands the held buffer back INVALID, edges off. */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 0, NULL) == OK && configs == 3 &&
                lastcfg.num_attrs == 2);
    TEST_ASSERT(USED(1)->idx == (uint16_t)(u0 + 1) && *AT(1, 1) == VIRTIO_GPIO_IRQ_STATUS_INVALID);
    edge(3);                                            /* from before: dropped */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 3, NULL) == OK && configs == 4 &&
                lastcfg.attrs[1].attr.flags == (IN | RISE | GPIO_V2_LINE_FLAG_EDGE_FALLING));
    TEST_ASSERT(irqbuf(3, 3, &h) == 0);

    /* The chip refuses a config: ERR, and the line keeps its old flags. */
    fail_config = 1;
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_DIRECTION, 1, VIRTIO_GPIO_DIRECTION_IN, NULL) == ERR);
    fail_config = 0;
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_GET_DIRECTION, 1, 0, &v) == OK && v == VIRTIO_GPIO_DIRECTION_OUT);
    /* NONE (the guest freed the line): an input. */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_SET_DIRECTION, 1, VIRTIO_GPIO_DIRECTION_NONE, NULL) == OK &&
                req(VIRTIO_GPIO_MSG_GET_DIRECTION, 1, 0, &v) == OK && v == VIRTIO_GPIO_DIRECTION_IN);

    /* Malformed requests: used 0, nothing written. */
    static const struct { unsigned n; uint32_t len[3]; uint16_t fl[3]; } badc[] = {
        { 1, { 8 }, { R } }, { 2, { 8, 2 }, { W, W } }, { 2, { 8, 2 }, { R, R } },
        { 2, { 7, 2 }, { R, W } }, { 2, { 8, 1 }, { R, W } }, { 2, { 8, 3 }, { R, W } },
    };
    for (unsigned i = 0; i < sizeof(badc) / sizeof(badc[0]); i++) {
        memset(AT(0, 1), 0xEE, 2);
        u0 = USED(0)->idx;
        h = queue(0, 0, badc[i].n, badc[i].len, badc[i].fl);
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, 0);
        TEST_ASSERT(used_since(0, u0, &id, &len) == 1 && id == h && len == 0 &&
                    AT(0, 1)[0] == 0xEE);
    }
    /* Malformed eventq buffers too. */
    u0 = USED(1)->idx;
    queue(1, 4, 2, (uint32_t[]){ 2, 2 }, (uint16_t[]){ R, W });
    queue(1, 4, 1, (uint32_t[]){ 2 }, (uint16_t[]){ R });
    wr(VIRTIO_MMIO_QUEUE_NOTIFY, 1);
    TEST_ASSERT(used_since(1, u0, &id, &len) == 2 && len == 0);

    /* A reset: every line back to a plain input, the held buffer dropped. */
    int c0 = configs;
    bring_up();
    TEST_ASSERT(configs == c0 + 1 && lastcfg.flags == IN && lastcfg.num_attrs == 0);
    edge(3);
    TEST_ASSERT(irqbuf(0, 3, &h) == 0);                 /* no type yet: held, no report */
    /* An edge latched with no buffer does not outlive its interrupt type. */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 1, NULL) == OK);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 0, NULL) == OK);  /* returns buffer 0 */
    edge(3);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 1, NULL) == OK);
    edge(3);                                            /* latched */
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 0, NULL) == OK &&
                req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 1, NULL) == OK);
    TEST_ASSERT(irqbuf(1, 3, &h) == 0);

    virtio_gpio_counts(&ok, &failed, &refused, &malformed, &events);
    TEST_ASSERT(ok == 13 + 5 && failed == 2 && refused == 124 + 1 + 6 + 2 && malformed == 1 + 6 + 2 &&
                events == 2);

    /* A chain the ring code refuses, on either queue: its head past the
     * ring (no used entry: there is no such chain to return), or three
     * descriptors (more than a request or a buffer has). Either puts the
     * device in NEEDS_RESET and raises the configuration change; after a
     * reset requests are answered again. */
    for (unsigned k = 0; k < 4; k++) {
        unsigned q = k / 2;

        bring_up();
        if (k % 2 == 0) {
            AVAIL(q)->ring[0] = QS;
            AVAIL(q)->idx = 1;
        } else {
            queue(q, 0, 3, (uint32_t[]){ 8, 2, 2 }, (uint16_t[]){ R, W, W });
        }
        wr(VIRTIO_MMIO_QUEUE_NOTIFY, q);
        TEST_ASSERT(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET);
        TEST_ASSERT(rd(VIRTIO_MMIO_INTERRUPT_STATUS) & VIRTIO_MMIO_INT_CONFIG);
        TEST_ASSERT(k % 2 || used_since(q, 0, &id, &len) == 0);
    }
    bring_up();
    TEST_ASSERT(!(rd(VIRTIO_MMIO_STATUS) & VIRTIO_CONFIG_S_NEEDS_RESET));
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_GET_DIRECTION, 1, 0, &v) == OK && v == VIRTIO_GPIO_DIRECTION_IN);

    /* An eventq stopped (QUEUE_READY 0) and resized while it holds line
     * 3's buffer: IRQ_TYPE NONE hands that buffer back within the ring the
     * queue was enabled with (QS entries: 6 + 8 * QS bytes of used ring),
     * never past it -- RAM may end right after a guest's used ring. */
    bring_up();
    TEST_ASSERT(irqbuf(0, 3, &h) == 0);                 /* held */
    memset((uint8_t *)USED(1) + 6 + 8 * QS, 0xA5, 0x200 - (6 + 8 * QS));
    wr(VIRTIO_MMIO_QUEUE_SEL, 1);
    wr(VIRTIO_MMIO_QUEUE_READY, 0);
    wr(VIRTIO_MMIO_QUEUE_NUM, 64);
    USED(1)->idx = 63;
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 0, NULL) == OK);
    {
        int clean = 1;

        for (unsigned i = 6 + 8 * QS; i < 0x200; i++)
            clean &= ((uint8_t *)USED(1))[i] == 0xA5;
        TEST_ASSERT(clean);
    }

    /* The same buffer held while the eventq is re-enabled at a used ring
     * outside RAM, which fails and leaves the queue with no rings:
     * IRQ_TYPE NONE still answers the request (today it dereferences the
     * missing used ring: this binary dies here, so it comes last). */
    bring_up();
    TEST_ASSERT(irqbuf(0, 3, &h) == 0);
    wr(VIRTIO_MMIO_QUEUE_SEL, 1);
    wr(VIRTIO_MMIO_QUEUE_READY, 0);
    wr(VIRTIO_MMIO_QUEUE_USED_LOW, GMEM);
    wr(VIRTIO_MMIO_QUEUE_READY, 1);
    TEST_ASSERT(rd(VIRTIO_MMIO_QUEUE_READY) == 0);
    TEST_ASSERT(req(VIRTIO_GPIO_MSG_IRQ_TYPE, 3, 0, NULL) == OK);

    printf("virtio_gpio %s (%d assertions)\n", tests_failed ? "FAIL" : "PASS", tests_run);
    return tests_failed != 0;
}
