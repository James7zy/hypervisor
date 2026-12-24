/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * resource_peek: the Linux gate's user-space way into a PCI BAR.
 * It maps a sysfs resource file and reads or writes one aligned word:
 *
 *   resource_peek /sys/bus/pci/devices/0000:00:01.0/resource2 4 0x10
 *   resource_peek /sys/bus/pci/devices/0000:00:01.0/resource2 8 0x18 0x1122334455667788
 *
 * A read prints the word in hex. The DM's BARs are trapped, and the
 * hypervisor forwards only accesses with a valid syndrome (ISV=1): one
 * LDR or STR without writeback. They are written in asm so the compiler
 * can pick neither LDP/STP nor a pre- or post-index form, which the
 * hypervisor does not forward: the process would take a SIGBUS instead. Build: aarch64-none-linux-gnu-gcc -static -O2 -s.
 * x86_64 (the AMD gate, tests/x86/linux/build.sh): one MOV (8B / 89 /r),
 * a form the hypervisor's MMIO decoder emulates, rather than whatever
 * the compiler would pick.
 */
#if defined(__aarch64__)
#define LD32 "ldr %w0, [%1]"
#define LD64 "ldr %0, [%1]"
#define ST32 "str %w0, [%1]"
#define ST64 "str %0, [%1]"
#elif defined(__x86_64__)
#define LD32 "movl (%1), %k0"
#define LD64 "movq (%1), %q0"
#define ST32 "movl %k0, (%1)"
#define ST64 "movq %q0, (%1)"
#else
#error "resource_peek: arm64 or x86_64"
#endif
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct stat st;
    unsigned long width, off;
    uint64_t v = 0;
    uint8_t *base;
    int fd;

    if (argc != 4 && argc != 5) {
        fprintf(stderr, "usage: %s FILE 4|8 OFFSET [VALUE]\n", argv[0]);
        return 2;
    }
    width = strtoul(argv[2], NULL, 0);
    off = strtoul(argv[3], NULL, 0);
    fd = open(argv[1], argc == 5 ? O_RDWR : O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0) {
        perror(argv[1]);
        return 1;
    }
    if ((width != 4 && width != 8) || off % width != 0 ||
        width > (uint64_t)st.st_size || off > (uint64_t)st.st_size - width) {
        fprintf(stderr, "bad width or offset\n");
        return 2;
    }
    base = mmap(NULL, (size_t)st.st_size, argc == 5 ? PROT_READ | PROT_WRITE : PROT_READ,
                MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    if (argc == 5) {
        v = strtoull(argv[4], NULL, 0);
        if (width == 4)
            asm volatile(ST32 : : "r"((uint32_t)v), "r"(base + off) : "memory");
        else
            asm volatile(ST64 : : "r"(v), "r"(base + off) : "memory");
        return 0;
    }
    if (width == 4) {
        uint32_t w;

        asm volatile(LD32 : "=r"(w) : "r"(base + off) : "memory");
        v = w;
    } else {
        asm volatile(LD64 : "=r"(v) : "r"(base + off) : "memory");
    }
    printf("0x%llx\n", (unsigned long long)v);
    return 0;
}
