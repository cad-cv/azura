// Copies of huge pages that end on all CPUs at once: whole, in pieces, after
// stores and through exit. No frame may be lost, freed twice or changed.
#include "smp.h"
#define H (2l << 20)
#define BLOCKS 3
#define SIZE (BLOCKS * H)
static uint64_t want(long page) { return page * 0x9e3779b97f4a7c15ul ^ 7; }
static void look(char *p, long at, uint64_t mine)
{
    uint64_t v = *(volatile uint64_t *)(p + at * 4096);
    if (v != want(at) && v != (mine ^ at)) {
        printf("page %ld has %lx\n", at, (long)v), fflush(stdout);
        _exit(1);
    }
}
static void child(char *p, int k, int n)
{
    uint64_t mine = (uint64_t)getpid() << 32;
    pin(k % n);
    unsigned r = getpid() * 2654435761u;
    for (int i = 0; i < 40; i++) {
        r = r * 1664525 + 1013904223;
        long at = (r >> 8) % (SIZE / 4096);
        if (k % 4 == 1) *(uint64_t *)(p + at * 4096) = mine ^ at;
        look(p, at, mine);
    }
    if (k % 4 == 2)
        for (long at = k % 7; at < SIZE / 4096; at += 37) assert(!munmap(p + at * 4096, 4096));
    if (k % 4 == 3) {
        pid_t g = fork();
        if (!g) { pin((k + 1) % n); for (long at = 0; at < SIZE / 4096; at += 5) look(p, at, mine); assert(!munmap(p, SIZE)); _exit(0); }
        int st; assert(!munmap(p + H, H)); assert(waitpid(g, &st, 0) == g && !st);
    }
    if (k % 3 == 0) assert(!munmap(p, SIZE));
    _exit(0);
}
static void one(int kids, int n)
{
    char *raw = mmap(NULL, SIZE + H, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *p = (char *)(((uintptr_t)raw + H - 1) & ~(H - 1));
    madvise(p, SIZE, MADV_HUGEPAGE);
    for (long i = 0; i < SIZE / 4096; i++) *(uint64_t *)(p + i * 4096) = want(i);
    pid_t pid[64];
    for (int k = 0; k < kids; k++) if (!(pid[k] = fork())) child(p, k, n);
    if (kids & 1) assert(!munmap(raw, SIZE + H)); // the parent goes in the middle of it
    for (int k = 0, st; k < kids; k++) assert(waitpid(pid[k], &st, 0) == pid[k] && !st);
    if (!(kids & 1)) {
        for (long i = 0; i < SIZE / 4096; i++) assert(*(uint64_t *)(p + i * 4096) == want(i));
        assert(!munmap(raw, SIZE + H));
    }
}
int main(void)
{
    int n = cpus();
    printf("cpus=%d\n", n);
    for (int i = 0; i < 4; i++) one(3 * n + i % 2, n);
    long before = pages();
    double end = now() + 8;
    int rounds = 0;
    for (; now() < end; rounds++) one(3 * n + rounds % 2, n);
    long lost = before - pages();
    printf("rounds %d lost %ld\n", rounds, lost);
    assert(lost < 64 && lost > -64);
    puts("smphugeput ok");
}
