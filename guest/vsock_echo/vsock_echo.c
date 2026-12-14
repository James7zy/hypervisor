/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * vsock_echo: the Linux gate's check of a virtio-vsock between two VMs.
 *
 *   vsock_echo listen PORT      accept one connection, send back all it
 *                               reads until the peer shuts down, exit 0
 *   vsock_echo send CID PORT N  connect, send N patterned bytes, shut
 *                               down the write side, read the echo and
 *                               print "vsock_echo: N bytes echoed" (exit 0
 *                               only if every byte came back unchanged)
 *
 * The Service VM is CID 2 (VMADDR_CID_HOST) to the VM behind its
 * vhost-vsock; that VM has the CID the DM gave it. Build:
 * aarch64-none-linux-gnu-gcc -static -O2 -s -o vsock_echo vsock_echo.c
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <linux/vm_sockets.h>

#define MAXN (1U << 20)

static unsigned char pat(size_t i)
{
    return (unsigned char)(i * 7U + 3U);
}

static int fail(const char *what)
{
    fprintf(stderr, "vsock_echo: %s: %s\n", what, strerror(errno));
    return 1;
}

static int echo(unsigned port)
{
    struct sockaddr_vm a = { .svm_family = AF_VSOCK, .svm_cid = VMADDR_CID_ANY, .svm_port = port };
    unsigned char buf[4096];
    int s = socket(AF_VSOCK, SOCK_STREAM, 0), c;
    ssize_t n;

    if (s < 0)
        return fail("socket");
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 1) != 0)
        return fail("bind/listen");
    c = accept(s, NULL, NULL);
    if (c < 0)
        return fail("accept");
    while ((n = read(c, buf, sizeof(buf))) > 0)
        for (ssize_t off = 0; off < n;) {
            ssize_t w = write(c, buf + off, (size_t)(n - off));

            if (w <= 0)
                return fail("write");
            off += w;
        }
    if (n < 0)
        return fail("read");
    close(c);
    return 0;
}

static int send_n(unsigned cid, unsigned port, size_t len)
{
    struct sockaddr_vm a = { .svm_family = AF_VSOCK, .svm_cid = cid, .svm_port = port };
    static unsigned char out[MAXN], in[MAXN];
    size_t got = 0;
    int s = socket(AF_VSOCK, SOCK_STREAM, 0);

    if (s < 0)
        return fail("socket");
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0)
        return fail("connect");
    for (size_t i = 0; i < len; i++)
        out[i] = pat(i);
    /* the echo comes back while we send: read it as it arrives, or a
     * full receive buffer on both ends stalls the pair */
    for (size_t off = 0; off < len || got < len;) {
        if (off < len) {
            ssize_t w = send(s, out + off, len - off, MSG_DONTWAIT);

            if (w > 0)
                off += (size_t)w;
            else if (w < 0 && errno != EAGAIN)
                return fail("send");
            if (off == len)
                shutdown(s, SHUT_WR);
        }
        ssize_t r = recv(s, in + got, len - got, off < len ? MSG_DONTWAIT : 0);

        if (r > 0)
            got += (size_t)r;
        else if (r == 0)
            break;
        else if (errno != EAGAIN)
            return fail("recv");
    }
    close(s);
    if (got != len || memcmp(in, out, len) != 0) {
        printf("vsock_echo: %zu of %zu bytes echoed, mismatch\n", got, len);
        return 1;
    }
    printf("vsock_echo: %zu bytes echoed\n", len);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "listen") == 0)
        return echo((unsigned)strtoul(argv[2], NULL, 0));
    if (argc == 5 && strcmp(argv[1], "send") == 0) {
        size_t n = strtoul(argv[4], NULL, 0);

        if (n == 0 || n > MAXN)
            return 2;
        return send_n((unsigned)strtoul(argv[2], NULL, 0), (unsigned)strtoul(argv[3], NULL, 0), n);
    }
    fprintf(stderr, "usage: vsock_echo listen PORT | send CID PORT N\n");
    return 2;
}
