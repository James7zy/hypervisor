/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * the Service VM's per-pCPU trace and log buffers (ACRN debug/
 * sbuf.c, trace.c, logmsg.c), debug builds only. Design:
 * docs/superpowers/specs/2026-12-03-hv032-sbuf-trace-log-design.md.
 *
 * Each pCPU writes only its own buffers, so a slot has one producer. The
 * producer never waits: it try-locks the slot and drops the entry if the
 * lock is held -- by a registration on another pCPU, or by a put this one
 * interrupted -- so a probe is safe in any context. The buffer is mapped
 * once, at registration (cpu_arch_map_ram_slot): a put is plain stores.
 */
#include <types.h>
#include <cpu.h>
#include <percpu.h>
#include <spinlock.h>
#include <vm.h>
#include <vm_config.h>
#include <printk.h>
#include <hypercall.h>
#include <sbuf.h>
#include <trace.h>

#define PAGE 0x1000ULL

_Static_assert(sizeof(struct trace_entry) == SBUF_TRACE_ELE, "trace entry size");
_Static_assert(NR_CPUS * SBUF_IDS <= CPU_RAM_SLOTS, "one mapping slot per buffer");

struct sbuf_slot {
    u32 busy;                   /* try-lock; registration spins on it */
    u32 ele_size, size;         /* validated at registration */
    u32 dropped;                /* entries not put since registration */
    bool stopped;               /* head or tail was corrupt */
    struct shared_buf *sb;      /* NULL: not registered */
};

static struct sbuf_slot slots[NR_CPUS][SBUF_IDS];
static const u32 ele_of[SBUF_IDS] = { SBUF_TRACE_ELE, SBUF_LOG_ELE };
/* Live registrations. Until the first, no probe or printk touches per-CPU
 * state: early boot prints before this pCPU's percpu is bound (x86: GS
 * base still 0). A registration comes from the running Service VM, after
 * every pCPU is bound. */
static u32 registered;

int sbuf_put(struct shared_buf *sb, u32 ele_size, u32 size, const void *data)
{
    u32 head = __atomic_load_n(&sb->head, __ATOMIC_ACQUIRE);
    u32 tail = __atomic_load_n(&sb->tail, __ATOMIC_RELAXED);
    u32 flags = __atomic_load_n(&sb->flags, __ATOMIC_RELAXED);
    u32 next;

    /* The only guest values used to index: checked first, used as read. */
    if (head >= size || tail >= size || head % ele_size != 0U ||
        tail % ele_size != 0U)
        return -1;
    next = tail + ele_size == size ? 0U : tail + ele_size;
    if (next == head && (flags & SBUF_OVERWRITE_EN) == 0U)
        return 0;
    if (next == head)
        sb->overrun_cnt += flags & SBUF_OVERRUN_CNT_EN;
    __builtin_memcpy((u8 *)sb + SBUF_HEAD_SIZE + tail, data, ele_size);
    __atomic_thread_fence(__ATOMIC_RELEASE);    /* the entry before tail */
    if (next == head)       /* overwrite: the oldest entry goes */
        __atomic_store_n(&sb->head, head + ele_size == size ? 0U : head + ele_size,
                         __ATOMIC_RELAXED);
    __atomic_store_n(&sb->tail, next, __ATOMIC_RELAXED);
    return 1;
}

/* Put one entry into this pCPU's buffer `id`; 1 if it was written. */
static int put(u32 id, const void *data)
{
    struct sbuf_slot *s = &slots[current_vcpu_id()][id];
    int rc = 0;

    if (__atomic_load_n(&s->sb, __ATOMIC_RELAXED) == NULL)
        return 0;                       /* not registered: nothing to count */
    if (__atomic_exchange_n(&s->busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        __atomic_fetch_add(&s->dropped, 1U, __ATOMIC_RELAXED);
        return 0;
    }
    if (s->sb != NULL && !s->stopped) {
        rc = sbuf_put(s->sb, s->ele_size, s->size, data);
        s->stopped = rc < 0;
    }
    if (rc != 1)
        __atomic_fetch_add(&s->dropped, 1U, __ATOMIC_RELAXED);
    __atomic_store_n(&s->busy, 0U, __ATOMIC_RELEASE);
    return rc;
}

void trace_2l(u32 evid, u64 e, u64 f)
{
    if (__atomic_load_n(&registered, __ATOMIC_RELAXED) == 0U)
        return;

    struct trace_entry t = {
        .tsc = cpu_arch_now(), .id = evid, .n_data = 2U,
        .cpu = current_vcpu_id(), .e = e, .f = f,
    };

    (void)put(SBUF_TRACE, &t);
}

bool sbuf_log_on(void)
{
    return __atomic_load_n(&registered, __ATOMIC_RELAXED) != 0U &&
           __atomic_load_n(&slots[current_vcpu_id()][SBUF_LOG].sb,
                           __ATOMIC_RELAXED) != NULL;
}

void sbuf_log_put(const char *msg, u32 len)
{
    char e[SBUF_LOG_ELE];

    /* <=: a message filling its last entry gets an empty one as its end. */
    for (u32 off = 0; off <= len; off += SBUF_LOG_ELE) {
        u32 n = len - off < SBUF_LOG_ELE ? len - off : SBUF_LOG_ELE;

        __builtin_memset(e, 0, sizeof(e));
        __builtin_memcpy(e, msg + off, n);
        if (put(SBUF_LOG, e) != 1)
            break;                      /* ACRN sbuf_put_many: stop at the first */
    }
}

/* [gpa, gpa + len) is svm's own RAM and contiguous in host PA, from *pa. */
static int ram_range(struct vm *svm, u64 gpa, u64 len, u64 *pa)
{
    const struct vm_config *c = svm->config;
    u64 p;

    /* Its second stage also maps EL2's io_req pages and device windows:
     * only configured RAM is the caller's to give (as HC_VM_MEM_REGION). */
    if (gpa < c->mem_base || len > c->mem_size ||
        gpa - c->mem_base > c->mem_size - len)
        return -1;
    for (u64 off = 0; off < len; off += PAGE) {
        if (vm_arch_gpa2hpa(svm, gpa + off, &p) != 0)
            return -1;
        if (off == 0U)
            *pa = p;
        else if (p != *pa + off)
            return -1;
    }
    return 0;
}

/* Read the header at gpa once and check it for buffer id; the whole buffer
 * must be svm's RAM. Its host PA and length in *pa, *len. */
static int check(struct vm *svm, u32 id, u64 gpa, u64 *pa, u64 *len,
                 struct shared_buf *h)
{
    const void *w;

    if ((gpa & (PAGE - 1U)) != 0U || ram_range(svm, gpa, PAGE, pa) != 0 ||
        (w = cpu_arch_map_ram(*pa, sizeof(*h))) == NULL)
        return -1;
    __builtin_memcpy(h, w, sizeof(*h));     /* one snapshot of guest memory */
    cpu_arch_unmap_ram((void *)(uintptr_t)w, sizeof(*h));
    *len = SBUF_HEAD_SIZE + (u64)h->ele_num * h->ele_size;
    if (h->magic != SBUF_MAGIC || h->ele_size != ele_of[id] ||
        h->ele_num < 2U || h->size != *len - SBUF_HEAD_SIZE ||
        *len > CPU_RAM_SLOT_SIZE || h->head >= h->size || h->tail >= h->size ||
        h->head % h->ele_size != 0U || h->tail % h->ele_size != 0U)
        return -1;
    return ram_range(svm, gpa, *len, pa);
}

int sbuf_setup(struct vm *svm, u64 pcpu, u64 id, u64 gpa, u64 *prev)
{
    struct shared_buf h = { 0 };
    struct sbuf_slot *s;
    u64 pa = 0, len = 0, was;
    u32 slot;

    if (pcpu >= (u64)NR_CPUS || id >= SBUF_IDS ||
        (gpa != 0U && check(svm, (u32)id, gpa, &pa, &len, &h) != 0))
        return -1;
    s = &slots[pcpu][id];
    slot = (u32)(pcpu * SBUF_IDS + id);
    while (__atomic_exchange_n(&s->busy, 1U, __ATOMIC_ACQUIRE) != 0U)
        cpu_arch_relax();               /* a put in flight: a few stores */
    was = 0;
    if (s->sb != NULL) {
        was = (u64)__atomic_load_n(&s->dropped, __ATOMIC_RELAXED) |
              (s->stopped ? HC_SBUF_STOPPED : 0U) | HC_SBUF_REGISTERED;
        cpu_arch_unmap_ram_slot(slot);
        __atomic_fetch_sub(&registered, 1U, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&s->sb, gpa == 0U ? NULL :
                     cpu_arch_map_ram_slot(slot, (uintptr_t)pa, len),
                     __ATOMIC_RELAXED);         /* put's unlocked peek */
    if (s->sb != NULL)
        __atomic_fetch_add(&registered, 1U, __ATOMIC_RELAXED);
    s->ele_size = h.ele_size;
    s->size = h.size;
    s->stopped = false;
    __atomic_store_n(&s->dropped, 0U, __ATOMIC_RELAXED);
    __atomic_store_n(&s->busy, 0U, __ATOMIC_RELEASE);
    if (gpa != 0U && s->sb == NULL)
        return -1;      /* not reached: check() met every condition of the map */
    *prev = was;
    if (gpa != 0U)
        printk("[hv] sbuf: pCPU%u %s buffer at 0x%lx, %u entries\n",
               (unsigned)pcpu, id == SBUF_TRACE ? "trace" : "log",
               (unsigned long)gpa, (unsigned)h.ele_num);
    return 0;
}
