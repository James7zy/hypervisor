// SPDX-License-Identifier: GPL-2.0-only
/*
 * hsm_test — HSM userspace smoke test, run by the Linux gate under
 * console focus: version, VM query, pause/resume (VM0 only), and the negative
 * paths (flags MBZ, unknown vmid, repeated pause/resume, pause self, role
 * denial). Prints a fixed block the gate matches exactly; any failure exits
 * non-zero.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "hsm_uapi.h"

#define HSM_DEV "/dev/acrn_hsm"

static int fail(const char *vm, const char *what)
{
    printf("HSM: vm%s %s failed: %s\n", vm, what, strerror(errno));
    return 1;
}

static int query(int fd, unsigned int vmid, unsigned int flags,
                 unsigned long long *state)
{
    struct hv_hsm_vm_query q = { .vmid = vmid, .flags = flags, .state = 0 };
    int rc = ioctl(fd, HV_HSM_IOCTL_VM_QUERY, &q);

    if (state != NULL)
        *state = q.state;
    return rc;
}

static int pause_vm(int fd, unsigned int vmid)
{
    return ioctl(fd, HV_HSM_IOCTL_VM_PAUSE, &vmid);
}

static int resume_vm(int fd, unsigned int vmid)
{
    return ioctl(fd, HV_HSM_IOCTL_VM_RESUME, &vmid);
}

/* one lifecycle ioctl, its result as -errno. */
static int vm_op(int fd, unsigned long cmd, unsigned int vmid)
{
    return ioctl(fd, cmd, &vmid) < 0 ? -errno : 0;
}

static unsigned long long lc_state(int fd, unsigned int vmid)
{
    unsigned long long s = 0;

    (void)query(fd, vmid, 0, &s);
    return s;
}

/* Pause `vmid` and wait (2 s at most) for the quiesce confirmation. */
static int pause_quiesced(int fd, unsigned int vmid)
{
    for (int i = 0; i < 200; i++) {
        if (lc_state(fd, vmid) & HV_HSM_VM_QUERY_QUIESCED)
            return 1;
        usleep(10000);
    }
    return 0;
}

/*
 * drive VM `t`'s lifecycle as a device model would after its guest
 * powered off (the lifeline event). `entry` is its static entry IPA: before
 * START the boot code there is replaced by a branch-to-self through the
 * peer RAM window, so the restarted VM runs harmless code -- the way the DM
 * will load a real image. One fixed line per step.
 */
static int lifecycle_cmd(int fd, unsigned int t, unsigned long long entry)
{
    unsigned long long s = lc_state(fd, t);
    struct hv_hsm_vm_ram r = { .vmid = t };

    int rc;

    printf("HSM: vm0 lifeline event %llu seq %llu lc %llu\n",
           HV_HSM_VM_QUERY_EVENT(s), HV_HSM_VM_QUERY_EVENT_SEQ(s), HV_HSM_VM_QUERY_LC(s));
    /* Each call's result in a local first: printf's argument order is
     * unspecified, and the query after it must see the call's effect. */
    rc = vm_op(fd, HV_HSM_IOCTL_VM_RESET, t);
    printf("HSM: vm0 reset running rc %d\n", rc);
    rc = vm_op(fd, HV_HSM_IOCTL_VM_START, t);
    printf("HSM: vm0 start running rc %d\n", rc);
    rc = vm_op(fd, HV_HSM_IOCTL_VM_DESTROY, 0);
    printf("HSM: vm0 destroy self rc %d\n", rc);

    /* While an io_req consumer serves the VM, reset and destroy would drop
     * requests it still owes: the HSM refuses them even when the VM is
     * paused and quiesced. Stopping the consumer lifts that. */
    if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_ATTACH, &t) < 0)
        return fail("0", "attach");
    rc = pause_vm(fd, t) < 0 ? -errno : 0;
    printf("HSM: vm0 attached pause rc %d quiesced %d\n", rc, pause_quiesced(fd, t));
    rc = vm_op(fd, HV_HSM_IOCTL_VM_DESTROY, t);
    printf("HSM: vm0 destroy attached rc %d\n", rc);
    rc = vm_op(fd, HV_HSM_IOCTL_VM_RESET, t);
    printf("HSM: vm0 reset attached rc %d\n", rc);
    {
        unsigned long long handled = 0;

        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &handled) < 0)
            return fail("0", "io_req stop");
    }

    rc = vm_op(fd, HV_HSM_IOCTL_VM_DESTROY, t);
    printf("HSM: vm0 destroy rc %d lc %llu\n", rc, HV_HSM_VM_QUERY_LC(lc_state(fd, t)));
    rc = vm_op(fd, HV_HSM_IOCTL_VM_START, t);
    printf("HSM: vm0 start empty rc %d\n", rc);
    /* CREATE logs the hypervisor's launch line: let our own output reach
     * the wire first, or the two interleave byte by byte. */
    fflush(stdout);
    tcdrain(1);
    rc = vm_op(fd, HV_HSM_IOCTL_VM_CREATE, t);
    printf("HSM: vm0 create rc %d lc %llu\n", rc, HV_HSM_VM_QUERY_LC(lc_state(fd, t)));

    /* b . (0x14000000) at the entry, through a shared non-exec mapping of
     * the target's RAM. ponytail: no cache maintenance -- QEMU does not
     * model caches; the DM cleans the D-cache to PoC and invalidates the
     * I-cache before START on real hardware. */
    if (ioctl(fd, HV_HSM_IOCTL_VM_RAM, &r) < 0 || entry < r.gpa ||
        entry - r.gpa >= r.size)
        return fail("0", "vm_ram");
    long pg = sysconf(_SC_PAGESIZE);
    unsigned long long off = (entry - r.gpa) & ~(unsigned long long)(pg - 1);
    int wfd = open(HSM_DEV, O_RDWR);    /* a writable shared mapping needs it */
    unsigned int *p = wfd < 0 ? MAP_FAILED :
        mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE, MAP_SHARED, wfd, (off_t)off);
    if (p == MAP_FAILED) {
        if (wfd >= 0)
            close(wfd);
        return fail("0", "mmap");
    }
    p[(entry - r.gpa - off) / 4] = 0x14000000U;
    munmap(p, (size_t)pg);
    close(wfd);

    rc = vm_op(fd, HV_HSM_IOCTL_VM_START, t);
    s = lc_state(fd, t);
    printf("HSM: vm0 start rc %d lc %llu online %llu\n", rc, HV_HSM_VM_QUERY_LC(s),
           HV_HSM_VM_QUERY_ONLINE(s));
    rc = vm_op(fd, HV_HSM_IOCTL_VM_PAUSE, t);
    printf("HSM: vm0 final pause rc %d quiesced %d\n", rc, pause_quiesced(fd, t));
    rc = vm_op(fd, HV_HSM_IOCTL_VM_DESTROY, t);
    printf("HSM: vm0 final destroy rc %d lc %llu\n", rc, HV_HSM_VM_QUERY_LC(lc_state(fd, t)));
    return 0;
}

/* Memory-region subcommands. VM0 owns the control plane (pause/region/resume) and
 * VM1 only reads the mapped page, so the read-back proves the target's TLB
 * sees the new mapping. */
/* SET_IRQLINE pulses VM1's line 45 (unclaimed, Linux never
 * enables it); its console line 33 belongs to the vuart and a bad op is
 * refused; IRQ_OWNER reports EL2 as the owner of physical 33. */
/* be the userspace device model for VM1's test device --
 * wait for a request, emulate it, complete it -- n times, then stop. */
static int dm_cmd(int fd, unsigned long n)
{
    unsigned int vmid = 1, slots = 0;
    unsigned long long handled = 0;

    if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_ATTACH, &vmid) < 0)
        return -1;
    for (unsigned long i = 0; i < n; i++) {
        struct hv_hsm_io_req r;

        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_WAIT, &r) < 0)
            return -1;
        if (r.addr != HV_HSM_IO_TEST_IPA || r.size != 4 || r.slot >= 32)
            return -1;
        slots |= 1U << r.slot;
        if (r.dir == HV_HSM_IO_DIR_READ)
            r.value = HV_HSM_IO_READ_MAGIC;
        else if ((unsigned int)r.value != HV_HSM_IO_WRITE_MAGIC)
            return -1;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_COMPLETE, &r) < 0)
            return -1;
    }
    /* The last COMPLETE's DONE goes out from the HSM's thread after it
     * returns: STOP says EBUSY until then, so retry briefly. */
    for (int tries = 1000; ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &handled) < 0;
         tries--) {
        if (errno != EBUSY || tries == 0)
            return -1;
        usleep(1000);
    }
    printf("HSM: vm0 dm handled %llu slots 0x%x\n", handled, slots);
    return 0;
}

/* n probes (one read + one write each, both forwarded to
 * the Service VM's DM); report wall time per request -- an upper bound on
 * the io_req round trip (it includes ioremap/iounmap and the ioctl). */
static int rtt_cmd(int fd, unsigned long n)
{
    struct timespec a, b;
    unsigned int v;

    if (n == 0)
        return -1;

    clock_gettime(CLOCK_MONOTONIC, &a);
    for (unsigned long i = 0; i < n; i++)
        if (ioctl(fd, HV_HSM_IOCTL_IO_PROBE, &v) < 0)
            return -1;
    clock_gettime(CLOCK_MONOTONIC, &b);
    long long ns = (b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec);
    printf("HSM: vm1 io_req rtt %lld us\n", ns / (long long)(2 * n) / 1000);
    return 0;
}

/* Owner of physical `irq` as (owner | vmid << 8), or -1. */
static long owner_of(int fd, unsigned int irq)
{
    struct hv_hsm_irq_owner o = { .irq = irq };

    if (ioctl(fd, HV_HSM_IOCTL_IRQ_OWNER, &o) < 0)
        return -1;
    return (long)(o.owner | o.vmid << 8);
}

/* bind physical SPI 100 to VM1's line 46 (level) and unbind it;
 * a second bind, a PPI (23) and a second unbind are refused. The owner
 * table is read back after each step (3 = user VM, vmid 1). */
/* ADR-0040: the event-fd registration's refusals, printed as the
 * errno each step got. A second open of the device stands in for another
 * DM. VM1 (a static VM) is only registered, never driven. */
static int evfd_cmd(int fd, const char *vm)
{
    int efd = eventfd(0, EFD_NONBLOCK), fd2 = open(HSM_DEV, O_RDONLY);
    struct hv_hsm_vm_event_fd e = { .vmid = 8, .fd = efd };
    int r[6];

    if (efd < 0 || fd2 < 0)
        return -1;
#define TRY(f, ev) (ioctl(f, HV_HSM_IOCTL_SETUP_VM_EVENT_FD, &(ev)) < 0 ? -errno : 0)
    r[0] = TRY(fd, e);                          /* vmid out of range */
    e.vmid = 1;
    e.fd = -1;
    r[1] = TRY(fd, e);                          /* nothing to drop */
    e.fd = efd;
    r[2] = TRY(fd, e);                          /* registered */
    r[3] = TRY(fd2, e);                         /* again: taken */
    e.fd = -1;
    r[4] = TRY(fd2, e);                         /* another file's */
    r[5] = TRY(fd, e);                          /* its own: dropped */
#undef TRY
    printf("HSM: vm%s evfd range %d none %d set %d again %d other %d drop %d\n", vm,
           r[0], r[1], r[2], r[3], r[4], r[5]);
    close(fd2);
    close(efd);
    return 0;
}

/* ioeventfd / irqfd refusals, printed as the errno each step got.
 * VM 3 is EMPTY, so nothing fires; the HSM keeps no VM object. A
 * second open of the device stands in for another DM. Exits with seven
 * ioeventfds and one irqfd registered: closing the file must drop them. */
static int iofd_cmd(int fd, const char *vm)
{
    int efd = eventfd(0, EFD_NONBLOCK), efd2 = eventfd(0, EFD_NONBLOCK);
    int fd2 = open(HSM_DEV, O_RDONLY);
    struct hv_hsm_ioeventfd a = { .vmid = 8, .fd = efd, .len = 4, .addr = 0x0b000050,
                                  .flags = HV_HSM_IOEVENTFD_FLAG_DATAMATCH };
    struct hv_hsm_irqfd q = { .vmid = 8, .fd = efd2, .virq = 100 };
    int r[22], fill = 0;

    if (efd < 0 || efd2 < 0 || fd2 < 0)
        return -1;
#define IOFD(f) (ioctl(f, HV_HSM_IOCTL_IOEVENTFD, &a) < 0 ? -errno : 0)
#define IRQFD(f) (ioctl(f, HV_HSM_IOCTL_IRQFD, &q) < 0 ? -errno : 0)
    r[0] = IOFD(fd);                            /* vmid out of range */
    a.vmid = 3;
    a.len = 3;
    r[1] = IOFD(fd);                            /* length 3 */
    a.len = 4;
    a.addr += 2;
    r[2] = IOFD(fd);                            /* not aligned */
    a.addr -= 2;
    a.data = 1ULL << 32;
    r[3] = IOFD(fd);                            /* data wider than 4 bytes */
    a.data = 0;
    a.flags |= 0x1U;
    r[4] = IOFD(fd);                            /* ACRN's port I/O flag */
    a.flags = HV_HSM_IOEVENTFD_FLAG_DATAMATCH;
    a.fd = fd;
    r[5] = IOFD(fd);                            /* not an eventfd */
    a.fd = efd;
    r[6] = IOFD(fd);                            /* registered: data 0 */
    r[7] = IOFD(fd2);                           /* the same, from another file */
    a.flags = 0;
    r[8] = IOFD(fd);                            /* any data at that address */
    a.flags = HV_HSM_IOEVENTFD_FLAG_DATAMATCH;
    for (a.data = 1; a.data < 8; a.data++)      /* data 1..7: eight in all */
        fill += IOFD(fd) == 0;
    r[9] = IOFD(fd);                            /* a ninth */
    a.data = 0;
    a.flags |= HV_HSM_IOEVENTFD_FLAG_DEASSIGN;
    r[10] = IOFD(fd2);                          /* another file's */
    a.fd = efd2;
    r[11] = IOFD(fd);                           /* another eventfd's */
    a.fd = efd;
    a.len = 2;
    r[12] = IOFD(fd);                           /* another length */
    a.len = 4;
    r[13] = IOFD(fd);                           /* its own: dropped */
    r[14] = IOFD(fd);                           /* again */
    r[15] = IRQFD(fd);                          /* vmid out of range */
    q.vmid = 3;
    q.fd = -1;
    r[16] = IRQFD(fd);                          /* no such fd */
    q.fd = efd2;
    q.flags = 4;
    r[17] = IRQFD(fd);                          /* unknown flag */
    q.flags = 0;
    r[18] = IRQFD(fd);                          /* registered */
    r[19] = IRQFD(fd2);                         /* that eventfd again */
    q.flags = HV_HSM_IRQFD_FLAG_DEASSIGN;
    r[20] = IRQFD(fd);                          /* dropped */
    r[21] = IRQFD(fd);                          /* again */
    q.flags = HV_HSM_IRQFD_FLAG_LEVEL;
    if (IRQFD(fd) != 0)                         /* a level one, left for the close */
        return -1;
#undef IOFD
#undef IRQFD
    printf("HSM: vm%s ioeventfd range %d len %d align %d wide %d pio %d notfd %d set %d "
           "dup %d any %d fill %d full %d other %d otherfd %d otherlen %d drop %d again %d\n",
           vm, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], fill, r[9], r[10],
           r[11], r[12], r[13], r[14]);
    printf("HSM: vm%s irqfd range %d badfd %d flags %d set %d dup %d drop %d again %d\n",
           vm, r[15], r[16], r[17], r[18], r[19], r[20], r[21]);
    close(fd2);
    close(efd2);
    close(efd);
    return 0;
}

static int ptdev_cmd(int fd)
{
    struct hv_hsm_ptdev_intr p = { .vmid = 1, .phys = 100, .virq = 46,
                                   .flags = HV_HSM_PTDEV_LEVEL };

    if (ioctl(fd, HV_HSM_IOCTL_SET_PTDEV_INTR, &p) < 0 ||
        owner_of(fd, 100) != (3 | 1 << 8))
        return -1;
    errno = 0;
    if (ioctl(fd, HV_HSM_IOCTL_SET_PTDEV_INTR, &p) >= 0 || errno != EINVAL)
        return -1;
    p.phys = 23;
    errno = 0;
    if (ioctl(fd, HV_HSM_IOCTL_SET_PTDEV_INTR, &p) >= 0 || errno != EINVAL ||
        owner_of(fd, 23) != 0)
        return -1;
    p.phys = 100;
    if (ioctl(fd, HV_HSM_IOCTL_RESET_PTDEV_INTR, &p) < 0 ||
        owner_of(fd, 100) != 0)
        return -1;
    errno = 0;
    if (ioctl(fd, HV_HSM_IOCTL_RESET_PTDEV_INTR, &p) >= 0 || errno != EINVAL)
        return -1;
    printf("HSM: vm0 ptdev ok\n");
    return 0;
}

static int irqline_cmd(int fd)
{
    struct hv_hsm_irqline l = { .vmid = 1, .virq = 45,
                                .op = HV_HSM_IRQLINE_PULSE };
    struct hv_hsm_irq_owner o = { .irq = 33 };

    if (ioctl(fd, HV_HSM_IOCTL_SET_IRQLINE, &l) < 0)
        return -1;
    l.virq = 33;
    errno = 0;
    if (ioctl(fd, HV_HSM_IOCTL_SET_IRQLINE, &l) >= 0 || errno != EINVAL)
        return -1;
    l.virq = 45;
    l.op = 3;
    errno = 0;
    if (ioctl(fd, HV_HSM_IOCTL_SET_IRQLINE, &l) >= 0 || errno != EINVAL)
        return -1;
    if (ioctl(fd, HV_HSM_IOCTL_IRQ_OWNER, &o) < 0 || o.owner != 1)
        return -1;
    printf("HSM: vm0 irqline ok\n");
    return 0;
}

static int mem_cmd(int fd, unsigned int self, int argc, char **argv)
{
    const char *c = argv[2];
    struct hv_hsm_mem_region r = { 0 };
    unsigned long long arg = argc > 3 ? strtoull(argv[3], NULL, 0) : 0;

    r.vmid = 1;
    r.ipa = HV_HSM_MEM_IPA;
    r.len = 4096;

    /* mem-remap: a second MAP while the page is mapped, no UNMAP first. */
    if (!strcmp(c, "mem-setup") || !strcmp(c, "mem-swap") ||
        !strcmp(c, "mem-teardown") || !strcmp(c, "mem-remap")) {
        if (self != 0)
            return -EPERM;
        if (pause_vm(fd, 1) < 0)
            return -1;

        if (strcmp(c, "mem-swap") == 0 || strcmp(c, "mem-teardown") == 0) {
            r.op = HV_HSM_MEM_OP_UNMAP;
            if (ioctl(fd, HV_HSM_IOCTL_MEM_REGION, &r) < 0) {
                resume_vm(fd, 1);
                return -1;
            }
        }
        if (strcmp(c, "mem-teardown") != 0) {
            r.op = HV_HSM_MEM_OP_MAP;
            r.pattern = strcmp(c, "mem-setup") == 0 ? 0x11111111ULL :
                        strcmp(c, "mem-remap") == 0 ? 0x33333333ULL : 0x22222222ULL;
            if (ioctl(fd, HV_HSM_IOCTL_MEM_REGION, &r) < 0) {
                int e = errno;

                resume_vm(fd, 1);
                errno = e;
                return -1;
            }
        }
        if (resume_vm(fd, 1) < 0)
            return -1;
        printf("HSM: vm0 %s ok\n", c);
        return 0;
    }

    if (!strcmp(c, "mem-check")) {
        struct hv_hsm_mem_check ch = { .gpa = HV_HSM_MEM_IPA,
                                       .expect = (unsigned int)arg };

        if (ioctl(fd, HV_HSM_IOCTL_MEM_CHECK, &ch) < 0) {
            int e = errno;

            printf("HSM: vm1 mem-check got %x\n", ch.got);  /* who wrote the page */
            errno = e;
            return -1;
        }
        printf("HSM: vm1 mem-check %x ok\n", ch.got);
        return 0;
    }

    /* The module's page is mapped at HV_HSM_MEM_IPA; a device-model page
     * (SET_MEMSEG) goes in next to it, then MEM_REGION is asked to UNMAP
     * that one -- not the module's -- and UNSET_MEMSEG takes it back. */
    if (!strcmp(c, "mem-other")) {
        struct hv_hsm_memseg m = { .vmid = 1, .user_vm_pa = HV_HSM_MEM_IPA + 0x1000ULL,
                                   .len = 4096 };
        unsigned int *buf = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
        int set, unmap, unset;

        if (self != 0)
            return -EPERM;
        if (buf == MAP_FAILED)
            return -1;
        for (unsigned int i = 0; i < 1024U; i++)
            buf[i] = 0x55555555U;
        m.vma_base = (unsigned long long)(uintptr_t)buf;
        if (pause_vm(fd, 1) < 0 || !pause_quiesced(fd, 1)) {
            resume_vm(fd, 1);
            return -1;
        }
        set = ioctl(fd, HV_HSM_IOCTL_SET_MEMSEG, &m) < 0 ? -errno : 0;
        r.op = HV_HSM_MEM_OP_UNMAP;
        r.ipa = m.user_vm_pa;
        unmap = ioctl(fd, HV_HSM_IOCTL_MEM_REGION, &r) < 0 ? -errno : 0;
        m.vma_base = 0;
        unset = ioctl(fd, HV_HSM_IOCTL_UNSET_MEMSEG, &m) < 0 ? -errno : 0;
        if (resume_vm(fd, 1) < 0)
            return -1;
        printf("HSM: vm0 mem-other set=%d unmap=%d unset=%d\n", set, unmap, unset);
        return 0;
    }

    /* Fill and free 32 MB: a page the module freed is likely reused now. */
    if (!strcmp(c, "mem-churn")) {
        size_t n = 32U << 20;
        unsigned int *p = mmap(NULL, n, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED)
            return -1;
        for (size_t i = 0; i < n / sizeof(*p); i++)
            p[i] = 0x44444444U;
        munmap(p, n);
        printf("HSM: vm0 mem-churn ok\n");
        return 0;
    }

    if (!strcmp(c, "gpa2hpa")) {
        struct hv_hsm_gpa2hpa q = { .vmid = 1, .gpa = 0x40000000ULL };

        if (ioctl(fd, HV_HSM_IOCTL_GPA2HPA, &q) < 0)
            return -1;
        printf("HSM: vm0 gpa2hpa 0x%llx\n", q.hpa);
        return 0;
    }
    return -EINVAL;
}

/* one VM_SET_AFFINITY per argument -- "3,2" puts vCPU0 on pCPU3
 * and vCPU1 on pCPU2, an "rt" suffix asks for real-time, a "tee" one for
 * an OP-TEE client, any other suffix -EINVAL unsent -- printed as "SPEC=rc",
 * and for an accepted one ":rt" and the query's real-time bit. */
static int affinity_cmd(int fd, const char *vm, unsigned int vmid, int n, char **spec)
{
    printf("HSM: vm%s affinity", vm);
    for (int i = 0; i < n; i++) {
        struct hv_hsm_vm_affinity a = { .vmid = vmid };
        unsigned long long st = 0;
        const char *p = spec[i];
        char *end;
        int rc;

        while (*p >= '0' && *p <= '9' && a.nr_vcpus < 8) {
            a.pcpus |= (strtoull(p, &end, 10) & 0xFFULL) << (8 * a.nr_vcpus++);
            p = *end == ',' ? end + 1 : end;
        }
        a.flags = strcmp(p, "rt") == 0 ? HV_HSM_AFFINITY_RT :
                  strcmp(p, "tee") == 0 ? HV_HSM_AFFINITY_TEE : 0;
        /* any other text after the pCPUs is a malformed spec, never sent */
        rc = *p != '\0' && a.flags == 0 ? -EINVAL :
             ioctl(fd, HV_HSM_IOCTL_VM_SET_AFFINITY, &a) < 0 ? -errno : 0;
        printf(" %s=%d", spec[i], rc);
        if (rc == 0) {
            if (query(fd, vmid, 0, &st) < 0)
                return -1;
            printf(":rt%llu", HV_HSM_VM_QUERY_RT(st));
        }
    }
    printf("\n");
    return 0;
}

/* ADR-0038 amendment (ABI 1.9): one call per argument, printed as
 * "ARG=rc" -- win@BASE+SIZE sets the VM's PCI MMIO window, map@GPA and
 * unmap@GPA SET / UNSET an 8 KB region of one buffer at GPA. */
static int memseg_cmd(int fd, const char *vm, unsigned int vmid, int n, char **arg)
{
    void *buf = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

    if (buf == MAP_FAILED)
        return -1;
    printf("HSM: vm%s memseg", vm);
    for (int i = 0; i < n; i++) {
        struct hv_hsm_mmio_window w = { .vmid = vmid };
        struct hv_hsm_memseg m = { .vmid = vmid, .len = 0x2000 };
        char *p = strchr(arg[i], '@'), *end;
        int rc;

        if (p == NULL)
            return -1;
        if (!strncmp(arg[i], "win@", 4)) {
            w.base = strtoull(p + 1, &end, 0);
            w.size = *end == '+' ? strtoull(end + 1, NULL, 0) : 0;
            rc = ioctl(fd, HV_HSM_IOCTL_VM_SET_MMIO_WINDOW, &w);
        } else {
            m.user_vm_pa = strtoull(p + 1, NULL, 0);
            if (!strncmp(arg[i], "map@", 4))
                m.vma_base = (unsigned long long)(uintptr_t)buf;
            rc = ioctl(fd, m.vma_base != 0 ? HV_HSM_IOCTL_SET_MEMSEG :
                                             HV_HSM_IOCTL_UNSET_MEMSEG, &m);
        }
        printf(" %s=%d", arg[i], rc < 0 ? -errno : 0);
    }
    printf("\n");
    return 0;
}

int main(int argc, char **argv)
{
    const char *vm = argc > 1 ? argv[1] : "?";
    unsigned int self = (unsigned int)strtoul(vm, NULL, 10);
    unsigned int ver = 0;
    unsigned long long st = 0;
    int fd;

    fd = open(HSM_DEV, O_RDONLY);
    if (fd < 0)
        return fail(vm, "open");

    /* Gate stop step: after both VMs, ask the consumer for its count. */
    if (argc > 2 && strcmp(argv[2], "stop") == 0) {
        unsigned long long handled = 0;

        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &handled) < 0) {
            close(fd);
            return fail(vm, "io_req stop");
        }
        printf("HSM: vm0 io_req handled %llu\n", handled);
        close(fd);
        return 0;
    }

    if (argc > 3 && (!strcmp(argv[2], "dm") || !strcmp(argv[2], "rtt"))) {
        unsigned long n = strtoul(argv[3], NULL, 0);
        int rc = !strcmp(argv[2], "dm") ? dm_cmd(fd, n) : rtt_cmd(fd, n);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    /* the whole lifecycle on a powered-off VM, and a single call. */
    if (argc > 4 && !strcmp(argv[2], "lifecycle")) {
        int rc = lifecycle_cmd(fd, (unsigned int)strtoul(argv[3], NULL, 0),
                               strtoull(argv[4], NULL, 0));

        close(fd);
        return rc;
    }
    if (argc > 4 && !strcmp(argv[2], "vmop")) {
        static const struct { const char *name; unsigned long cmd; } ops[] = {
            { "create", HV_HSM_IOCTL_VM_CREATE }, { "start", HV_HSM_IOCTL_VM_START },
            { "reset", HV_HSM_IOCTL_VM_RESET }, { "destroy", HV_HSM_IOCTL_VM_DESTROY },
            { "pause", HV_HSM_IOCTL_VM_PAUSE },     /* a VM its DM left */
        };
        for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
            if (!strcmp(argv[3], ops[i].name))
                printf("HSM: vm%s %s rc %d\n", vm, argv[3],
                       vm_op(fd, ops[i].cmd, (unsigned int)strtoul(argv[4], NULL, 0)));
        close(fd);
        return 0;
    }

    /* vmid N's lifecycle state (0 EMPTY, 1 CREATED, 2 STARTED). */
    if (argc > 3 && !strcmp(argv[2], "lc")) {
        unsigned int t = (unsigned int)strtoul(argv[3], NULL, 0);

        printf("HSM: vm%s lc %u %llu\n", vm, t, HV_HSM_VM_QUERY_LC(lc_state(fd, t)));
        close(fd);
        return 0;
    }

    /* hold vmid N's power-event registration until a signal ends us:
     * a device model's registration that nobody drops. */
    if (argc > 3 && !strcmp(argv[2], "event")) {
        struct hv_hsm_vm_event_fd e = { .vmid = (unsigned int)strtoul(argv[3], NULL, 0),
                                        .fd = eventfd(0, EFD_CLOEXEC) };
        int rc = ioctl(fd, HV_HSM_IOCTL_SETUP_VM_EVENT_FD, &e) < 0 ? -errno : 0;

        printf("HSM: vm%s event %u rc %d\n", vm, e.vmid, rc);
        fflush(stdout);
        while (rc == 0)
            pause();
        close(fd);
        return 0;
    }

    /* one ASSIGN / DEASSIGN_DEVICE, its result as -errno. */
    if (argc > 5 && !strcmp(argv[2], "dev")) {
        struct hv_hsm_dev d = { .vmid = (unsigned int)strtoul(argv[4], NULL, 0),
                                .dev = strtoull(argv[5], NULL, 0) };
        unsigned long cmd = !strcmp(argv[3], "assign") ? HV_HSM_IOCTL_ASSIGN_DEVICE :
                            HV_HSM_IOCTL_DEASSIGN_DEVICE;
        int rc = ioctl(fd, cmd, &d) < 0 ? -errno : 0;

        printf("HSM: vm%s %s %u 0x%llx rc %d\n", vm, argv[3], d.vmid, d.dev, rc);
        close(fd);
        return 0;
    }

    if (argc > 4 && !strcmp(argv[2], "affinity")) {
        int rc = affinity_cmd(fd, vm, (unsigned int)strtoul(argv[3], NULL, 0),
                              argc - 4, argv + 4);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    if (argc > 4 && !strcmp(argv[2], "memseg")) {
        int rc = memseg_cmd(fd, vm, (unsigned int)strtoul(argv[3], NULL, 0),
                            argc - 4, argv + 4);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    /* complete a slot this fd never took -- the HSM must refuse. */
    if (argc > 3 && !strcmp(argv[2], "steal")) {
        struct hv_hsm_io_req r = { .slot = (unsigned int)strtoul(argv[3], NULL, 0) };
        int rc = ioctl(fd, HV_HSM_IOCTL_IO_REQ_COMPLETE, &r) < 0 ? -errno : 0;

        printf("HSM: vm%s steal rc %d\n", vm, rc);
        close(fd);
        return 0;
    }

    /* one probe (a read and a write) against whatever DM is
     * attached; report the ioctl result, -EIO when the read value is not
     * the test magic (the real DM has no device there yet). */
    if (argc > 2 && !strcmp(argv[2], "probe")) {
        unsigned int v = 0;
        int rc = ioctl(fd, HV_HSM_IOCTL_IO_PROBE, &v) < 0 ? -errno : 0;

        printf("HSM: vm%s probe rc %d\n", vm, rc);
        close(fd);
        return 0;
    }

    /* the peer RAM window the HSM can map (Service VM only). */
    if (argc > 2 && !strcmp(argv[2], "vmram")) {
        struct hv_hsm_vm_ram r = { .vmid = 1 };

        if (ioctl(fd, HV_HSM_IOCTL_VM_RAM, &r) < 0)
            printf("HSM: vm%s vmram rc %d\n", vm, -errno);
        else
            printf("HSM: vm%s vmram gpa 0x%llx size 0x%llx\n", vm, r.gpa, r.size);
        close(fd);
        return 0;
    }

    if (argc > 2 && !strcmp(argv[2], "evfd")) {
        int rc = evfd_cmd(fd, vm);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    if (argc > 2 && !strcmp(argv[2], "iofd")) {
        int rc = iofd_cmd(fd, vm);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    if (argc > 2 && !strcmp(argv[2], "ptdev")) {
        int rc = ptdev_cmd(fd);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    if (argc > 2 && !strcmp(argv[2], "irqline")) {
        int rc = irqline_cmd(fd);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    /* Memory-region subcommands run one step and return. */
    if (argc > 2) {
        int rc = mem_cmd(fd, self, argc, argv);

        close(fd);
        return rc < 0 ? fail(vm, argv[2]) : 0;
    }

    if (ioctl(fd, HV_HSM_IOCTL_VERSION, &ver) < 0) {
        close(fd);
        return fail(vm, "version ioctl");
    }
    printf("HSM: vm%s version %u.%u\n", vm,
           (ver >> 16) & 0xffffU, ver & 0xffffU);

    if (query(fd, self, 0, &st) < 0 || (st & 0xffffULL) != self) {
        close(fd);
        return fail(vm, "query self");
    }
    printf("HSM: vm%s query self ok\n", vm);

    if (self == 0) {
        if (query(fd, 1, 0, &st) < 0 || (st & 0xffffULL) != 1) {
            close(fd);
            return fail(vm, "query peer");
        }
        printf("HSM: vm0 query peer ok\n");

        if (pause_vm(fd, 1) < 0) {
            close(fd);
            return fail(vm, "pause peer");
        }
        if (query(fd, 1, 0, &st) < 0 ||
            !(st & HV_HSM_VM_QUERY_PAUSED)) {
            close(fd);
            return fail(vm, "paused bit");
        }
        errno = 0;
        if (pause_vm(fd, 1) >= 0 || errno != EBUSY) {
            close(fd);
            return fail(vm, "pause repeat");
        }
        if (resume_vm(fd, 1) < 0) {
            close(fd);
            return fail(vm, "resume peer");
        }
        errno = 0;
        if (resume_vm(fd, 1) >= 0 || errno != EBUSY) {
            close(fd);
            return fail(vm, "resume repeat");
        }
        errno = 0;
        if (pause_vm(fd, 0) >= 0 || errno != EINVAL) {
            close(fd);
            return fail(vm, "pause self");
        }
        printf("HSM: vm0 pause/resume ok\n");
    } else {
        unsigned int target = 1;

        errno = 0;
        if (pause_vm(fd, 0) >= 0 || errno != EPERM) {
            close(fd);
            return fail(vm, "pause peer");
        }
        printf("HSM: vm1 pause denied\n");

        /* A user VM cannot start the io_req consumer (Service-only HC). */
        errno = 0;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_START, &target) >= 0 ||
            errno != EPERM) {
            close(fd);
            return fail(vm, "io_req start role");
        }
    }

    /* Input validation shared by both VMs. */
    errno = 0;
    if (query(fd, self, 1, &st) >= 0 || errno != EINVAL) {
        close(fd);
        return fail(vm, "query flags");
    }
    /* No VM 4: the Linux profile has four at most (ADR-0038: VM2, VM3). */
    errno = 0;
    if (query(fd, 4, 0, &st) >= 0 || errno != ENODEV) {
        close(fd);
        return fail(vm, "query nodev");
    }
    /* Pause is Service-only: the role check runs before the vmid lookup, so
     * VM1 gets EPERM even for a nonexistent target. */
    errno = 0;
    if (pause_vm(fd, 4) >= 0 || errno != (self == 0 ? ENODEV : EPERM)) {
        close(fd);
        return fail(vm, "pause nodev");
    }
    /* Module smoke coverage kept: an unknown command must be rejected. */
    errno = 0;
    if (ioctl(fd, _IO(HV_HSM_IOCTL_MAGIC, 0x7f), 0) >= 0 || errno != ENOTTY) {
        close(fd);
        return fail(vm, "unknown ioctl");
    }
    printf("HSM: vm%s negative ok\n", vm);

    if (self == 0) {
        unsigned int target = 1;
        unsigned long long tmp = 0;

        errno = 0;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_STOP, &tmp) >= 0 ||
            errno != EINVAL) {
            close(fd);
            return fail(vm, "io_req stop idle");
        }
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_START, &target) < 0) {
            close(fd);
            return fail(vm, "io_req start");
        }
        errno = 0;
        if (ioctl(fd, HV_HSM_IOCTL_IO_REQ_START, &target) >= 0 ||
            errno != EBUSY) {
            close(fd);
            return fail(vm, "io_req start twice");
        }
        printf("HSM: vm0 io_req start\n");
    } else {
        unsigned int v = 0;

        if (ioctl(fd, HV_HSM_IOCTL_IO_PROBE, &v) < 0 ||
            v != HV_HSM_IO_READ_MAGIC) {
            close(fd);
            return fail(vm, "io_req probe");
        }
        printf("HSM: vm1 io_req read ok\n");
        printf("HSM: vm1 io_req write ok\n");
    }

    close(fd);
    return 0;
}
