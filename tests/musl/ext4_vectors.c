// preadv, pwritev and sendfile on ext4: several segments per call, two
// processes that keep parking on the disk, and mmap under memory pressure
// while a reader waits for it. The cache of the test kernel holds 32 MiB.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHUNK 65536
#define CHUNKS 320 // 20 MiB per file
static unsigned a[CHUNK / 4], b[CHUNK / 4];

static void fill(unsigned *p, unsigned id, unsigned chunk)
{
    for (unsigned i = 0; i < CHUNK / 4; i++)
        p[i] = (id << 28) + chunk * (CHUNK / 4) + i;
}

static void segments(void)
{
    static char data[12288], got[3][5000];
    for (unsigned i = 0; i < sizeof data; i++)
        data[i] = i * 7 + i / 251;
    int fd = open("/mnt/segments", O_CREAT | O_RDWR, 0600);
    struct iovec w[3] = {{data, 100}, {data + 100, 5000}, {data + 5100, 7188}};
    assert(fd >= 0 && pwritev(fd, w, 3, 0) == sizeof data);
    struct iovec r[3] = {{got[0], 100}, {got[1], 100}, {got[2], 5000}};
    assert(preadv(fd, r, 3, 50) == 5200);
    assert(!memcmp(got[0], data + 50, 100) && !memcmp(got[1], data + 150, 100) && !memcmp(got[2], data + 250, 5000));
    // The last segment ends at EOF.
    assert(preadv(fd, r, 3, sizeof data - 150) == 150);
    assert(!memcmp(got[1], data + sizeof data - 50, 50));
    assert(!close(fd));
}

static void verify(int fd, unsigned id)
{
    static unsigned want[CHUNK / 4];
    for (unsigned i = 0; i < CHUNKS; i += 2) {
        struct iovec v[2] = {{a, CHUNK}, {b, CHUNK}};
        assert(preadv(fd, v, 2, (off_t)i * CHUNK) == 2 * CHUNK);
        fill(want, id, i);
        assert(!memcmp(a, want, CHUNK));
        fill(want, id, i + 1);
        assert(!memcmp(b, want, CHUNK));
    }
}

static void transfers(unsigned id)
{
    char name[32];
    snprintf(name, sizeof name, "/mnt/in%u", id);
    int in = open(name, O_CREAT | O_RDWR, 0600);
    snprintf(name, sizeof name, "/mnt/out%u", id);
    int out = open(name, O_CREAT | O_RDWR, 0600);
    assert(in >= 0 && out >= 0);
    for (unsigned i = 0; i < CHUNKS; i += 2) {
        struct iovec v[2] = {{a, CHUNK}, {b, CHUNK}};
        fill(a, id, i);
        fill(b, id, i + 1);
        assert(pwritev(in, v, 2, (off_t)i * CHUNK) == 2 * CHUNK);
    }
    off_t pos = 0;
    while (pos < CHUNKS * CHUNK)
        assert(sendfile(out, in, &pos, CHUNK) > 0);
    verify(in, id);
    verify(out, id);
    assert(!close(in) && !close(out));
}

// Clean cache frames must stay available while the disk mutex is taken.
static void pressure(void)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        int fd[2] = {open("/mnt/in1", O_RDONLY), open("/mnt/in2", O_RDONLY)};
        // Later segments park with the disk mutex. A plain read would retry.
        struct iovec v[16];
        for (int i = 0; i < 16; i++)
            v[i] = (struct iovec){(char *)a + i * 4096, 4096};
        for (;;)
            for (int i = 0; i < 2; i++) {
                assert(!lseek(fd[i], 0, SEEK_SET));
                while (readv(fd[i], v, 16) > 0)
                    ;
            }
    }
    usleep(500000); // let the reader fill the cache
    long left = syscall(10000);
    size_t most = (left - left / 512 - 64) * 4096;
    void *p = mmap(NULL, most, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    int status;
    for (int i = 0; i < 100; i++) {
        void *q = mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(q != MAP_FAILED);
        assert(!munmap(q, 4 << 20));
        usleep(2000);
        assert(!waitpid(pid, &status, WNOHANG));
    }
    assert(!munmap(p, most));
    assert(!kill(pid, SIGKILL) && waitpid(pid, &status, 0) == pid && status == SIGKILL);
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    segments();
    pid_t pid[2];
    for (unsigned i = 0; i < 2; i++) {
        pid[i] = fork();
        assert(pid[i] >= 0);
        if (!pid[i]) {
            transfers(i + 1);
            _exit(0);
        }
    }
    for (unsigned i = 0; i < 2; i++) {
        int status;
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
    }
    sync();
    pressure();
    assert(!umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
