// User pages that leave the memory while the kernel still needs them: the
// remaining time of a sleep, robust futexes of a killed process, and buffers
// longer than one call keeps in the cache. Also holes under mapped pages.
#define _GNU_SOURCE
#include "evict.h"
#include "smp.h"
#include <stddef.h>
#include <sys/syscall.h>
#include <sys/uio.h>

#define LONG ((9 << 20) + 12345)
static unsigned char copy[LONG];

// Push the page out while its mapping stays. The cache holds 32 MiB.
static void evict(void *p)
{
    static char block[1 << 20];
    assert(!madvise(p, PAGE, MADV_DONTNEED));
    for (int round = 0; resident(p) && round < 5; round++) {
        int fd = open("/mnt/big", O_RDWR | O_CREAT, 0600);
        assert(fd >= 0);
        for (int i = 0; i < 48; i++) {
            if (!round && lseek(fd, 0, SEEK_END) <= (long)i << 20)
                assert(pwrite(fd, block, sizeof block, (long)i << 20) == sizeof block);
            else
                assert(pread(fd, block, sizeof block, (long)i << 20) == sizeof block);
        }
        assert(!close(fd));
        sync();
    }
    assert(!resident(p));
}

static void woken(int sig) { (void)sig; }

static void *waker(void *p)
{
    pid_t tid = *(pid_t *)p;
    while (syscall(10004, tid) != 1)
        sched_yield();
    evict(AREA + 2 * PAGE);
    evict(AREA + 3 * PAGE);
    assert(!syscall(SYS_tkill, tid, SIGUSR1));
    return NULL;
}

static void sleeper(int clock)
{
    struct sigaction a = {.sa_handler = woken};
    assert(!sigaction(SIGUSR1, &a, NULL));
    struct timespec want = {100, 0}, *left = (void *)(AREA + 3 * PAGE - 8);
    memset(left, 0, sizeof *left);
    pid_t tid = syscall(SYS_gettid);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, waker, &tid));
    long err = clock ? syscall(SYS_clock_nanosleep, 1, 0, &want, left) : syscall(SYS_nanosleep, &want, left);
    assert(err == -1 && errno == EINTR && left->tv_sec > 40 && left->tv_sec < 100);
    assert(!pthread_join(thread, NULL));
}

#define OWNER_DIED 0x40000000u
struct robust { struct robust *next; };
struct robust_head { struct robust list; long offset; struct robust *pending; };
struct lock { struct robust list; unsigned word; };

static void hold(struct lock *l, struct robust_head *head)
{
    l->list.next = &head->list;
    *head = (struct robust_head){{&l->list}, offsetof(struct lock, word), NULL};
    l->word = syscall(SYS_gettid);
    assert(!syscall(SYS_set_robust_list, head, sizeof *head));
}

static void *holder(void *p)
{
    hold(p, (void *)(AREA + 14 * PAGE));
    *(volatile int *)(AREA + 20 * PAGE) = 1;
    for (;;)
        pause();
}

// how: 9 by SIGKILL, 15 by a default action, 11 by a fault, 0 by exit_group.
static void robust(int how)
{
    struct lock *a = (void *)(AREA + 10 * PAGE), *b = (void *)(AREA + 12 * PAGE);
    volatile int *ready = (void *)(AREA + 20 * PAGE), *go = (void *)(AREA + 22 * PAGE);
    *ready = *go = 0;
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, holder, b));
        while (!*ready)
            sched_yield();
        hold(a, (void *)(AREA + 16 * PAGE));
        // What this process mapped goes away, the parent empties the cache.
        assert(!madvise(AREA, 20 * PAGE, MADV_DONTNEED));
        *ready = 2;
        while (!*go)
            usleep(1000);
        if (how == 11)
            *(volatile int *)8 = 1;
        if (!how)
            _exit(0);
        for (;;)
            pause();
    }
    while (*ready != 2)
        sched_yield();
    for (int i = 10; i < 18; i += 2)
        evict(AREA + i * PAGE);
    *go = 1;
    if (how == 9 || how == 15)
        assert(!kill(pid, how));
    int status;
    assert(waitpid(pid, &status, 0) == pid && (status & 127) == how);
    assert(a->word == OWNER_DIED && b->word == OWNER_DIED);
}

static void fill(unsigned seed)
{
    for (size_t i = 0; i < LONG; i++)
        AREA[i] = i / 4096 * 7 + i + seed;
}

static void same(const unsigned char *p, unsigned seed)
{
    for (size_t i = 0; i < LONG; i++)
        assert(p[i] == (unsigned char)(i / 4096 * 7 + i + seed));
}

static void transfers(const char *name, unsigned seed)
{
    struct iovec v[3] = {{AREA, 5000}, {AREA + 5000, LONG - 6000}, {AREA + LONG - 1000, 1000}};
    for (int kind = 0; kind < 4; kind++) {
        fill(seed + kind);
        area_cold();
        int fd = open(name, O_RDWR | O_CREAT | O_TRUNC | (kind == 3 ? O_APPEND : 0), 0600);
        assert(fd >= 0);
        long n = kind == 1 ? pwrite(fd, AREA, LONG, 0) : kind == 2 ? writev(fd, v, 3) : write(fd, AREA, LONG);
        assert(n == LONG && lseek(fd, 0, SEEK_CUR) == (kind == 1 ? 0 : LONG) && lseek(fd, 0, SEEK_END) == LONG);
        assert(pread(fd, copy, LONG, 0) == LONG && !close(fd));
        same(copy, seed + kind);
        memset(AREA, 0, LONG);
        area_cold();
        assert((fd = open(name, O_RDONLY)) >= 0);
        n = kind == 1 ? pread(fd, AREA, LONG, 0) : kind == 2 ? preadv(fd, v, 3, 0) : read(fd, AREA, LONG);
        assert(n == LONG && lseek(fd, 0, SEEK_CUR) == (kind == 1 || kind == 2 ? 0 : LONG) && !close(fd));
        same(AREA, seed + kind);
    }
    assert(!unlink(name));
}

static void piped(void)
{
    fill(50);
    area_cold();
    int p[2], status;
    assert(!pipe(p));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(!close(p[1]));
        for (size_t got = 0, n; got < LONG; got += n)
            assert((long)(n = read(p[0], copy + got, LONG - got)) > 0);
        same(copy, 50);
        assert(read(p[0], copy, 1) == 0);
        _exit(0);
    }
    assert(!close(p[0]) && write(p[1], AREA, LONG) == LONG && !close(p[1]));
    assert(waitpid(pid, &status, 0) == pid && !status);
    int fd = open("/dev/zero", O_RDONLY);
    area_cold();
    assert(fd >= 0 && read(fd, AREA, LONG) == LONG && !close(fd));
    for (size_t i = 0; i < LONG; i++)
        assert(!AREA[i]);
}

// Other processes store to pages while they are punched out and filled again.
static void punch(void)
{
    int fd = open("/mnt/area", O_RDWR), status;
    volatile unsigned char *p = AREA + 100 * PAGE;
    memset((void *)p, 7, 8 * PAGE);
    assert(!fallocate(fd, 3, 101 * PAGE + 10, 2 * PAGE));
    assert(p[PAGE + 9] == 7 && !p[PAGE + 10] && !p[2 * PAGE] && !p[3 * PAGE + 9] && p[3 * PAGE + 10] == 7);
    p[2 * PAGE + 5] = 9; // the hole gets a block again
    assert(!msync((void *)p, 8 * PAGE, MS_SYNC) && !close(fd));
    area_cold();
    assert(p[2 * PAGE + 5] == 9 && !p[2 * PAGE + 4] && p[4 * PAGE] == 7);

    volatile unsigned *stop = (void *)(AREA + 120 * PAGE);
    *stop = 0;
    pid_t pids[3];
    for (int id = 0; id < 3; id++)
        if (!(pids[id] = fork())) {
            for (unsigned i = 1; !*stop; i++)
                for (unsigned at = 0; at < 8; at++) {
                    volatile unsigned *w = (volatile unsigned *)(p + at * PAGE) + id;
                    *w = i;
                    unsigned now = *w;
                    assert(now == i || !now);
                }
            _exit(0);
        }
    fd = open("/mnt/area", O_RDWR);
    for (int i = 0; i < 300; i++) {
        assert(!fallocate(fd, i % 3 ? 3 : 0x11, (100 + i % 5) * PAGE, (1 + i % 4) * PAGE));
        if (i % 50 == 0)
            assert(!fsync(fd));
    }
    assert(!fallocate(fd, 3, 100 * PAGE, 8 * PAGE));
    *stop = 1;
    for (int id = 0; id < 3; id++)
        assert(waitpid(pids[id], &status, 0) == pids[id] && !status);
    assert(!close(fd));
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    area_map();
    memset(AREA, 0, AREA_SIZE);
    punch();
    sleeper(0);
    sleeper(1);
    robust(9);
    robust(15);
    robust(11);
    robust(0);
    transfers("/tmp-evict", 1);
    piped();
    area_unmap();
    assert(!rmdir("/mnt"));
    puts("ext4_evict ok");
}
