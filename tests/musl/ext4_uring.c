// io_uring on ext4: two rings with batched cold transfers next to ordinary
// I/O, chains whose file part runs in the worker while the submitter spins in
// EL0, and owners killed while the worker is parked on the disk for them.
#include "uring.h"
#include <assert.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>

#define BLOCK 32768
#define BLOCKS 640 // 20 MiB, two of them exceed the test cache
static unsigned char data[16][BLOCK], want[BLOCK];
#define P(x) ((uint64_t)(uintptr_t)(x))

static void fill(unsigned char *p, unsigned id, unsigned block)
{
    for (unsigned i = 0; i < BLOCK / 4; i++)
        ((unsigned *)p)[i] = (id << 28) + block * (BLOCK / 4) + i;
}

static int batches(unsigned id)
{
    struct ring r;
    char name[32];
    snprintf(name, sizeof name, "/mnt/ring%u", id);
    int fd = open(name, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && !ring_open(&r, 16, 0, 0));
    for (int read = 0; read < 2; read++)
        for (unsigned i = 0; i < BLOCKS; i += 16) {
            for (unsigned j = 0; j < 16; j++) {
                unsigned block = read ? (i + j) * 7 % BLOCKS : i + j; // cold and out of order
                if (!read)
                    fill(data[j], id, block);
                push(&r, (struct sqe){.op = read ? 22 : 23, .fd = fd, .off = (uint64_t)block * BLOCK,
                                      .addr = P(data[j]), .len = BLOCK, .data = block * 16 + j});
            }
            CHECK(enter(&r, 16, 16) == 16 && ready(&r) == 16);
            for (unsigned j = 0; j < 16; j++) {
                struct cqe c = pop(&r);
                CHECK(c.res == BLOCK);
                if (read) {
                    fill(want, id, c.data / 16);
                    CHECK(!memcmp(want, data[c.data % 16], BLOCK));
                }
            }
        }
    CHECK(one(&r, (struct sqe){.op = 3, .fd = fd}) == 0);
    close(fd);
    ring_close(&r);
    return 0;
}

// Nobody but the worker can do the second half of each chain.
static int deferred(void)
{
    struct ring r;
    int p[2], fd = open("/mnt/ring1", O_RDWR);
    CHECK(fd >= 0 && !pipe(p) && !ring_open(&r, 16, 0, 0));
    for (unsigned i = 0; i < 40; i++) {
        unsigned block = i * 13 % BLOCKS;
        push(&r, (struct sqe){.op = 6, .flags = LINK, .fd = p[0], .opflags = 1, .data = 1});
        push(&r, (struct sqe){.op = 22, .flags = LINK, .fd = fd, .off = (uint64_t)block * BLOCK, .addr = P(data[0]), .len = BLOCK, .data = 2});
        push(&r, (struct sqe){.op = 23, .fd = fd, .off = (uint64_t)(BLOCKS + i) * BLOCK, .addr = P(data[0]), .len = BLOCK, .data = 3});
        CHECK(enter(&r, 3, 0) == 3 && !ready(&r) && write(p[1], "x", 1) == 1);
        while (ready(&r) < 3)
#ifdef __x86_64__
            asm volatile("pause");
#else
            asm volatile("yield");
#endif
        CHECK(pop(&r).res == 1 && pop(&r).res == BLOCK && pop(&r).res == BLOCK);
        fill(want, 1, block);
        CHECK(!memcmp(want, data[0], BLOCK) && read(p[0], want, 1) == 1);
        CHECK(pread(fd, data[1], BLOCK, (off_t)(BLOCKS + i) * BLOCK) == BLOCK && !memcmp(data[1], data[0], BLOCK));
    }
    ring_close(&r);
    close(fd); close(p[0]); close(p[1]);
    return 0;
}

static int killed(void)
{
    for (unsigned i = 0; i < 40; i++) {
        int p[2], status;
        CHECK(!pipe(p));
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            struct ring r;
            int in = open("/mnt/ring2", O_RDONLY), out = open("/mnt/victim", O_CREAT | O_RDWR, 0600);
            if (in < 0 || out < 0 || ring_open(&r, 16, 0, 0))
                _exit(1);
            push(&r, (struct sqe){.op = 6, .flags = LINK, .fd = p[0], .opflags = 1});
            for (unsigned j = 0; j < 6; j++) {
                push(&r, (struct sqe){.op = 22, .flags = LINK, .fd = in, .off = (uint64_t)((i * 31 + j * 17) % BLOCKS) * BLOCK, .addr = P(data[j]), .len = BLOCK});
                push(&r, (struct sqe){.op = 23, .flags = LINK, .fd = out, .off = (uint64_t)(i * 6 + j) * BLOCK, .addr = P(data[j]), .len = BLOCK});
            }
            if (enter(&r, 13, 0) != 13)
                _exit(2);
            if (write(p[1], "x", 1) != 1)
                _exit(3);
            for (;;)
                ;
        }
        usleep(3000 + i * 700);
        CHECK(!kill(pid, SIGKILL) && waitpid(pid, &status, 0) == pid && status == SIGKILL);
        close(p[0]); close(p[1]);
    }
    return 0;
}

int main(void)
{
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    pid_t pid[3];
    for (unsigned i = 0; i < 3; i++) {
        pid[i] = fork();
        CHECK(pid[i] >= 0);
        if (!pid[i] && i < 2)
            _exit(batches(i + 1));
        if (!pid[i])
            for (;;) { // contender for the disk
                int fd = open("/mnt/plain", O_CREAT | O_RDWR | O_TRUNC, 0600);
                if (fd < 0 || write(fd, data, sizeof data) != sizeof data || close(fd))
                    _exit(1);
            }
    }
    int status;
    for (unsigned i = 0; i < 2; i++)
        CHECK(waitpid(pid[i], &status, 0) == pid[i] && !status);
    CHECK(!deferred() && !killed());
    CHECK(!waitpid(pid[2], &status, WNOHANG) && !kill(pid[2], SIGKILL) && waitpid(pid[2], &status, 0) == pid[2]);
    CHECK(!umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
