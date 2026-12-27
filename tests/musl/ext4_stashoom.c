// File pages that were mapped until a moment ago are free for others: a process
// that needs memory gets them before the kernel kills it.
#include "smp.h"
#include <sys/mount.h>
#include <sys/stat.h>
#define SLICE 960
static struct { atomic_int ready, go, gone; atomic_long got; } *sh;
static long meminfo(const char *name)
{
    static char text[8192];
    int fd = open("/proc/meminfo", O_RDONLY);
    assert(fd >= 0);
    long n = read(fd, text, sizeof text - 1);
    close(fd);
    text[n] = 0;
    char *p = strstr(text, name);
    assert(p);
    return strtol(p + strlen(name) + 1, NULL, 10) / 4;
}
int main(void)
{
    int n = cpus() < 4 ? cpus() : 4; // a test kernel caches 8192 blocks
    long total = (long)n * SLICE, before = meminfo("Cached:");
    assert(!mkdir("/mnt", 0755) || errno == EEXIST);
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    sh = mmap(NULL, 4096, 3, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    static char data[1 << 16];
    int other = open("/mnt/other", O_CREAT | O_RDWR, 0600); // goes first, then come the pages in use
    for (int i = 0; i < 1600 / 16; i++)
        assert(write(other, data, sizeof data) == sizeof data);
    int fd = open("/mnt/f", O_CREAT | O_RDWR, 0600);
    for (long i = 0; i < total / 16 + 1; i++)
        assert(write(fd, data, sizeof data) == sizeof data);
    for (int i = 0; i < 1600 / 16; i++)
        assert(write(other, data, sizeof data) == sizeof data);
    assert(!fsync(fd));
    pid_t pid[64], eater;
    for (int i = 0; i < n; i++)
        if (!(pid[i] = fork())) {
            pin(i);
            volatile char *m = mmap(NULL, SLICE * 4096L, PROT_READ, MAP_PRIVATE, fd, i * SLICE * 4096L);
            assert(m != MAP_FAILED);
            for (int k = 0; k < SLICE; k++)
                (void)m[k * 4096L];
            sh->ready++;
            while (!sh->go)
                usleep(1000);
            assert(!munmap((void *)m, SLICE * 4096L));
            sh->gone++;
            pause();
        }
    while (sh->ready < n)
        usleep(1000);
    if (!(eater = fork())) {
        char *p = mmap(NULL, 1L << 32, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        assert(p != MAP_FAILED && !madvise(p, 1L << 32, MADV_NOHUGEPAGE));
        long i = 0;
        for (;; i++) {
            p[i * 4096] = 1;
            if (i % 32 == 0 && meminfo("Cached:") < before + total + 700)
                break;
        }
        printf("free %ld cached %ld\n", meminfo("MemFree:"), meminfo("Cached:") - before);
        fflush(stdout);
        sh->go = 1;
        while (sh->gone < n)
            usleep(1000);
        printf("unmapped, cached %ld\n", meminfo("Cached:") - before);
        fflush(stdout);
        char *q = mmap(NULL, 1L << 32, 3, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        assert(q != MAP_FAILED && !madvise(q, 1L << 32, MADV_NOHUGEPAGE));
        for (i = 0;; i += 17) { // apart, so nothing is filled ahead
            q[i * 4096] = 1;
            sh->got++;
        }
    }
    int st;
    assert(waitpid(eater, &st, 0) == eater && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    printf("got %ld of %ld\n", sh->got, total);
    for (int i = 0; i < n; i++)
        kill(pid[i], 9), waitpid(pid[i], &st, 0);
    assert(sh->got > total * 3 / 4);
    assert(!close(fd) && !close(other) && !unlink("/mnt/f") && !unlink("/mnt/other") && !umount("/mnt") && !rmdir("/mnt"));
    puts("stashoom ok");
}
