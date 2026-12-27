// Count CPU work during real disk sleeps, excluding timer slices between
// writes. Separate writeback under eviction from explicit fsync waits.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static atomic_int phase;
static unsigned long iterations[2];
static int writer;

static void *spin(void *unused)
{
    (void)unused;
    unsigned x = 1;
    for (;;) {
        int p = atomic_load(&phase);
        if (p == 2)
            break;
        int queued = syscall(10001, writer);
        for (int i = 0; i < 128; i++) {
            x = x * 1664525u + 1013904223u;
            asm volatile("" : "+r"(x));
        }
        if (queued == 1 && p == atomic_load(&phase))
            iterations[p] += 128;
    }
    return NULL;
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/data", O_CREAT | O_WRONLY, 0600);
    assert(fd >= 0);
    writer = syscall(SYS_gettid);
    pthread_t cpu;
    assert(!pthread_create(&cpu, NULL, spin, NULL));
    static char data[1 << 20];
    for (int i = 0; i < 100; i++) {
        data[0] = i;
        atomic_store(&phase, 0);
        assert(write(fd, data, sizeof data) == sizeof data);
        if (i == 49 || i == 99) {
            atomic_store(&phase, 1);
            assert(!fsync(fd));
        }
    }
    atomic_store(&phase, 2);
    assert(!pthread_join(cpu, NULL));
    assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    printf("CPU iterations write=%lu fsync=%lu\n", iterations[0], iterations[1]);
    assert(iterations[0] && iterations[1]);
    return 0;
}
