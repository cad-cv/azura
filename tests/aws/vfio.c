// The server side of vfio-user for the one PCI function of enadev.c.
#include "enadev.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static struct { u64 iova, size; char *at; } maps[64];
static unsigned nmaps;
static int events[VECTORS];
int control;
u8 config[4096], device_memory[BAR2];
u32 regs[64];

void forget_interrupts(void)
{
    for (unsigned i = 0; i < VECTORS; i++)
        events[i] = -1;
}

void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[enadev] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    exit(1);
}

char *dma(u64 iova, u64 size)
{
    for (unsigned i = 0; i < nmaps; i++)
        if (iova >= maps[i].iova && iova - maps[i].iova + size <= maps[i].size)
            return maps[i].at + (iova - maps[i].iova);
    die("DMA to %#lx+%#lx is not RAM", iova, size);
    return NULL;
}

void interrupt(unsigned vector)
{
    if (vector < VECTORS && events[vector] >= 0 && write(events[vector], &(u64){1}, 8) != 8)
        die("eventfd: %s", strerror(errno));
}

static void header(u8 *m, u32 size, bool error, u32 number)
{
    put32(m + 4, size);
    put32(m + 8, 1 | (error ? 0x20 : 0));
    put32(m + 12, number);
}

static void take(void *to, size_t n, int *fds, unsigned *nfds)
{
    for (size_t at = 0; at < n;) {
        union { char room[CMSG_SPACE(16 * sizeof(int))]; struct cmsghdr align; } u;
        struct iovec v = {(char *)to + at, n - at};
        struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = u.room, .msg_controllen = sizeof u.room};
        ssize_t got = recvmsg(control, &m, 0);
        if (got <= 0)
            exit(0); // QEMU is gone
        at += got;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
            if (c->cmsg_type == SCM_RIGHTS) {
                unsigned count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                memcpy(fds + *nfds, CMSG_DATA(c), count * sizeof(int));
                *nfds += count;
            }
    }
}

void message(void)
{
    static u8 m[2 << 20];
    int fds[32];
    unsigned nfds = 0, size = 16;
    take(m, 16, fds, &nfds);
    unsigned total = get32(m + 4), command = get16(m + 2);
    if (total < 16 || total > sizeof m)
        die("message of %u bytes", total);
    take(m + 16, total - 16, fds, &nfds);
    bool quiet = get32(m + 8) & 0x10;
    u8 *b = m + 16;
    int error = 0;
    switch (command) {
    case 1: {
        static const char caps[] = "{\"capabilities\":{\"max_msg_fds\":8,\"max_data_xfer_size\":1048576}}";
        put16(b, 0);
        put16(b + 2, 0);
        memcpy(b + 4, caps, sizeof caps);
        size += 4 + sizeof caps;
        break;
    }
    case 2:
        size += 32;
        if (!nfds) {
            break; // not RAM that we could share, dma() would complain
        }
        if (nmaps == sizeof maps / sizeof *maps)
            die("too many mappings");
        maps[nmaps].iova = get64(b + 16);
        maps[nmaps].size = get64(b + 24);
        maps[nmaps].at = mmap(NULL, get64(b + 24), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fds[0], get64(b + 8));
        if (maps[nmaps].at == MAP_FAILED)
            die("mmap: %s", strerror(errno));
        nmaps++;
        break;
    case 3:
        size += 24;
        for (unsigned i = 0; i < nmaps; i++)
            if (maps[i].iova >= get64(b + 8) && maps[i].iova - get64(b + 8) < get64(b + 16)) {
                munmap(maps[i].at, maps[i].size);
                maps[i--] = maps[--nmaps];
            }
        break;
    case 4:
        put32(b, 16);
        put32(b + 4, 3); // PCI, with reset
        put32(b + 8, 9);
        put32(b + 12, 5);
        size += 16;
        break;
    case 5: {
        unsigned i = get32(b + 8);
        static const u64 sizes[9] = {BAR0, 0x2000, BAR2, [7] = sizeof config};
        put32(b, 32);
        put32(b + 4, i < 9 && sizes[i] ? 3 : 0);
        put32(b + 12, 0);
        put64(b + 16, i < 9 ? sizes[i] : 0);
        put64(b + 24, 0);
        size += 32;
        break;
    }
    case 7: {
        unsigned i = get32(b + 8);
        put32(b, 16);
        put32(b + 4, i == 2 ? 9 : 0); // eventfds, not resizable
        put32(b + 12, i == 2 ? VECTORS : 0);
        size += 16;
        break;
    }
    case 8: {
        unsigned flags = get32(b + 4), index = get32(b + 8), start = get32(b + 12), count = get32(b + 16);
        if (index == 2 && (flags & 4)) {
            for (unsigned i = 0; i < count && start + i < VECTORS; i++) {
                if (events[start + i] >= 0)
                    close(events[start + i]);
                events[start + i] = i < nfds ? fds[i] : -1;
            }
            nfds = 0;
        } else if (index == 2 && (flags & 1) && !count)
            forget_interrupts();
        break;
    }
    case 9: {
        u64 offset = get64(b);
        u32 region = get32(b + 8), count = get32(b + 12);
        u8 *to = b + 16;
        memset(to, 0, count);
        if (region == 7 && offset + count <= sizeof config)
            memcpy(to, config + offset, count);
        else if (region == 0 && offset + count <= sizeof regs)
            memcpy(to, (u8 *)regs + offset, count);
        else if (region == 2 && offset + count <= BAR2)
            memcpy(to, device_memory + offset, count);
        size += 16 + count;
        break;
    }
    case 10: {
        u64 offset = get64(b);
        u32 region = get32(b + 8), count = get32(b + 12);
        if (region == 7 && offset + count <= sizeof config) {
            if (offset < 0x10 || offset >= 0x40)
                memcpy(config + offset, b + 16, count);
        } else if (region == 2 && offset + count <= BAR2)
            memcpy(device_memory + offset, b + 16, count);
        else if (region == 0) {
            if (count != 4 || offset % 4)
                die("register write of %u bytes at %#lx", count, offset);
            store(offset, get32(b + 16));
        }
        size += 16;
        break;
    }
    case 13: reset(); break;
    default: error = ENOTSUP;
    }
    if (quiet)
        return;
    header(m, error ? 16 : size, error, error);
    for (size_t at = 0, n = error ? 16 : size; at < n;) {
        ssize_t put = send(control, m + at, n - at, MSG_NOSIGNAL);
        if (put <= 0)
            exit(0);
        at += put;
    }
}

struct sockaddr_un address(const char *path)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    if (strlen(path) >= sizeof a.sun_path)
        die("path too long: %s", path);
    strcpy(a.sun_path, path);
    return a;
}
