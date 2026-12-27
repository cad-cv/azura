// IOPOLL rings: O_DIRECT transfers whose completions are polled for, alone
// and with SQPOLL, next to a task that needs the CPU and interrupts.
#include "uring.h"
#include <signal.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#define P(x) ((uint64_t)(uintptr_t)(x))
#define BLOCKS 4096
static _Alignas(4096) unsigned char data[16][4096], want[4096];

static long now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static void fill(unsigned char *p, unsigned block)
{
    for (unsigned i = 0; i < 1024; i++)
        ((unsigned *)p)[i] = block * 1024 + i;
}

static int remount(void)
{
    return umount("/mnt") || mount("/dev/vda", "/mnt", "ext4", 0, NULL);
}

static int refused(void)
{
    struct ring r;
    CHECK(!ring_open(&r, 8, 1, 0));
    int fd = open("/mnt/poll", O_RDWR), t = open("/tmp/x", O_CREAT | O_RDWR | O_DIRECT, 0600), z = open("/dev/zero", O_RDWR);
    CHECK(fd >= 0 && z >= 0);
    CHECK(one(&r, (struct sqe){.op = 22, .fd = fd, .addr = P(data), .len = 4096}) == -EOPNOTSUPP);
    CHECK(one(&r, (struct sqe){.op = 22, .fd = z, .addr = P(data), .len = 4096}) == -EOPNOTSUPP);
    CHECK(t < 0 || one(&r, (struct sqe){.op = 22, .fd = t, .addr = P(data), .len = 4096}) == -EOPNOTSUPP);
    CHECK(one(&r, (struct sqe){.op = 3, .fd = fd}) == -EINVAL && one(&r, (struct sqe){0}) == 0);
    close(fd); close(z); close(t); unlink("/tmp/x");
    ring_close(&r);
    return 0;
}

static int transfers(unsigned flags, unsigned depth, const char *name)
{
    struct ring r;
    CHECK(!remount());
    int fd = open("/mnt/poll", O_RDWR | O_DIRECT);
    CHECK(fd >= 0 && !ring_open(&r, 16, flags, 0));
    long start = now();
    for (unsigned i = 0; i < 1024; i += depth) {
        for (unsigned j = 0; j < depth; j++) {
            unsigned block = (i + j) * 1237 % BLOCKS;
            push(&r, (struct sqe){.op = 22, .fd = fd, .off = block * 4096ul, .addr = P(data[j]), .len = 4096, .data = block * 16 + j});
        }
        CHECK(syscall(426, r.fd, depth, depth, 1 | 2, NULL, 0) == (int)depth);
        while (depth > ready(&r))
            CHECK(syscall(426, r.fd, 0, depth, 1 | 2, NULL, 0) == 0);
        for (unsigned j = 0; j < depth; j++) {
            struct cqe c = pop(&r);
            fill(want, c.data / 16);
            CHECK(c.res == 4096 && !memcmp(want, data[c.data % 16], 4096));
        }
    }
    long reads = now() - start;
    start = now();
    for (unsigned i = 0; i < 256; i++) {
        unsigned block = i * 7 % BLOCKS;
        fill(data[0], block);
        CHECK(one(&r, (struct sqe){.op = 23, .fd = fd, .off = block * 4096ul, .addr = P(data[0]), .len = 4096}) == 4096);
    }
    printf("%s depth %u: read %ld ns, write %ld ns\n", name, depth, reads * 1000 / 1024, (now() - start) * 1000 / 256);
    ring_close(&r);
    close(fd);
    return 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/poll", O_CREAT | O_RDWR, 0600);
    for (unsigned i = 0; i < BLOCKS; i++) {
        fill(data[0], i);
        CHECK(write(fd, data[0], 4096) == 4096);
    }
    close(fd);
    CHECK(!refused());
    for (int round = 0; round < 2; round++) {
        pid_t pid = round ? fork() : 0;
        CHECK(pid >= 0);
        if (round && !pid)
            for (;;)
                usleep(100);
        ring_idle = 100;
        CHECK(!transfers(0, 1, "interrupt") && !transfers(1, 1, "polled"));
        CHECK(!transfers(0, 16, "interrupt") && !transfers(1, 16, "polled") && !transfers(1 | 2, 16, "sqpoll"));
        if (round)
            CHECK(!kill(pid, SIGKILL) && wait(NULL) == pid);
    }
    CHECK(!umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
