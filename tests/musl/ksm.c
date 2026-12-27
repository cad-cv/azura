// KSM: off by default, equal pages of advised regions merge within and across
// processes, stores copy them again, and UNMERGEABLE and run=2 undo it.
#include "swap.h"
#include <pthread.h>
#include <sys/stat.h>

#define N 256UL
#define DIR "/s/kernel/mm/ksm/"

static long knob(const char *name)
{
    char path[64], text[32] = "";
    snprintf(path, sizeof path, DIR "%s", name);
    int fd = open(path, O_RDONLY);
    assert(fd >= 0 && read(fd, text, sizeof text - 1) > 0 && !close(fd));
    return atol(text);
}

static int set(const char *name, const char *value)
{
    char path[64];
    snprintf(path, sizeof path, DIR "%s", name);
    int fd = open(path, O_WRONLY);
    assert(fd >= 0);
    int err = write(fd, value, strlen(value)) == (long)strlen(value) ? 0 : errno;
    close(fd);
    return err;
}

static void passes(int n)
{
    for (long end = knob("full_scans") + n; knob("full_scans") < end;)
        usleep(10000);
}

static char *same_pages(int advice)
{
    char *p = map(N);
    for (size_t i = 0; i < N; i++)
        memset(p + i * PAGE, 1 + (int)(i % 2), PAGE);
    assert(!advice || !madvise(p, N * PAGE, advice));
    return p;
}

static void verify(char *p)
{
    for (size_t i = 0; i < N; i++)
        for (size_t j = 0; j < PAGE; j += 512)
            assert(p[i * PAGE + j] == 1 + (int)(i % 2));
}

static volatile int stop;
static void *writer(void *arg)
{
    volatile uint64_t *p = arg;
    for (uint64_t n = 1; !stop; n++)
        for (size_t i = 0; i < 16; i++) {
            p[i * PAGE / 8] = n;
            assert(p[i * PAGE / 8] == n);
        }
    return NULL;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    assert(!mkdir("/s", 0755) && !mount("sysfs", "/s", "sysfs", 0, NULL));
    assert(!knob("run") && set("run", "3") == EINVAL && set("run", "x") == EINVAL);
    assert(!set("pages_to_scan", "2000\n") && !set("sleep_millisecs", "10") && knob("pages_to_scan") == 2000);
    char *p = same_pages(MADV_MERGEABLE), *other = same_pages(0);
    usleep(100000);
    assert(!knob("pages_shared"));
    long before = available();
    assert(!set("run", "1"));
    passes(4);
    assert(knob("pages_shared") == 2 && knob("pages_sharing") == N - 2);
    assert(available() > before + (long)N / 2 * 4 - 400 * 4);
    verify(p);
    verify(other);

    p[5 * PAGE] = 9; // only this page changes
    assert(p[5 * PAGE] == 9 && p[7 * PAGE] == 2 && p[5 * PAGE + 1] == 2 && knob("pages_sharing") == N - 3);
    p[5 * PAGE] = 2;
    passes(4);
    assert(knob("pages_sharing") == N - 2);

    int status, go[2], pid;
    assert(!pipe(go) && (pid = fork()) >= 0);
    if (!pid) {
        char c, *q = same_pages(MADV_MERGEABLE);
        passes(4);
        verify(q);
        verify(p);
        assert(knob("pages_shared") == 2 && knob("pages_sharing") == 3 * N - 2);
        q[0] = 7;
        assert(p[0] == 1 && !close(go[1]) && !read(go[0], &c, 1));
        _exit(0);
    }
    close(go[0]);
    close(go[1]);
    assert(waitpid(pid, &status, 0) == pid && !status);
    assert(knob("pages_sharing") == N - 2);

    pthread_t t; // stores race with the scanner
    stop = 0;
    for (size_t i = 0; i < 16; i++)
        memset(p + i * PAGE, 0, PAGE);
    assert(!pthread_create(&t, NULL, writer, p));
    passes(20);
    stop = 1;
    assert(!pthread_join(t, NULL));
    for (size_t i = 0; i < 16; i++)
        memset(p + i * PAGE, 1 + (int)(i % 2), PAGE);

    assert(!mprotect(p, PAGE * N, PROT_READ));
    passes(4);
    assert(knob("pages_sharing") == N - 2 && !mprotect(p, PAGE * N, RW));
    p[0] = 1;
    assert(!madvise(p, N / 2 * PAGE, MADV_UNMERGEABLE) && knob("pages_sharing") == N / 2 - 2);
    verify(p);
    assert(!set("run", "2") && !knob("pages_shared") && !knob("pages_sharing"));
    verify(p);
    assert(!set("run", "0") && !knob("run"));
    assert(!munmap(p, N * PAGE) && !munmap(other, N * PAGE) && !umount("/s") && !rmdir("/s"));
    puts("ksm ok");
    return 0;
}
