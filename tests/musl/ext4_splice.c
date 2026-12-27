// splice and copy_file_range on ext4 while two processes park on the disk
// and share one pipe with an ordinary writer. Data must neither mix nor vanish.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define SIZE (12 << 20)
static unsigned a[16384], b[16384];

static void fill(unsigned *p, unsigned id, unsigned chunk)
{
    for (unsigned i = 0; i < 16384; i++)
        p[i] = (id << 28) + chunk * 16384 + i;
}

static void verify(int fd, unsigned id)
{
    for (unsigned i = 0; i < SIZE / sizeof a; i++) {
        fill(a, id, i);
        assert(pread(fd, b, sizeof b, (off_t)i * sizeof b) == sizeof b);
        assert(!memcmp(a, b, sizeof a));
    }
}

static int named(const char *what, unsigned id)
{
    char name[32];
    snprintf(name, sizeof name, "/mnt/%s%u", what, id);
    int fd = open(name, O_CREAT | O_RDWR, 0600);
    assert(fd >= 0);
    return fd;
}

static void job(unsigned id)
{
    int in = named("in", id), copy = named("copy", id), out = named("out", id), p[2];
    for (unsigned i = 0; i < SIZE / sizeof a; i++) {
        fill(a, id, i);
        assert(write(in, a, sizeof a) == sizeof a);
    }
    assert(!lseek(in, 0, SEEK_SET));
    for (long n = 0, r; n < SIZE; n += r)
        assert((r = copy_file_range(in, NULL, copy, NULL, SIZE, 0)) > 0);
    verify(copy, id);
    assert(!pipe(p));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(p[1]);
        long total = 0, n;
        while ((n = splice(p[0], NULL, out, NULL, 1 << 20, 0)) > 0)
            total += n;
        _exit(n || total != SIZE);
    }
    close(p[0]);
    off_t pos = 0;
    while (pos < SIZE)
        assert(splice(copy, &pos, p[1], NULL, SIZE - pos, 0) > 0);
    close(p[1]);
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
    verify(out, id);
    close(in);
    close(copy);
    close(out);
}

// Several readers and writers around parked splices: count every byte.
static void shared(void)
{
    int p[2], in = named("in", 1), sums[2];
    assert(!pipe(p) && !pipe(sums));
    for (int i = 0; i < 2; i++)
        if (!fork()) {
            close(p[0]);
            off_t pos = i << 20;
            while (pos < (i + 1) << 20)
                assert(splice(in, &pos, p[1], NULL, ((i + 1) << 20) - pos, 0) > 0);
            _exit(0);
        }
    close(p[1]);
    for (int i = 0; i < 2; i++)
        if (!fork()) {
            int out = named("part", i);
            long total = 0, n;
            while ((n = i ? splice(p[0], NULL, out, NULL, 65536, 0) : read(p[0], b, 5000)) > 0)
                total += n;
            assert(!n && write(sums[1], &total, sizeof total) == sizeof total);
            _exit(0);
        }
    long x, y;
    assert(read(sums[0], &x, sizeof x) == sizeof x && read(sums[0], &y, sizeof y) == sizeof y);
    int status;
    while (wait(&status) > 0)
        assert(!status);
    assert(x + y == 2 << 20);
    close(p[0]);
    close(sums[0]);
    close(sums[1]);
    close(in);
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    pid_t pid[2];
    for (unsigned i = 0; i < 2; i++) {
        pid[i] = fork();
        assert(pid[i] >= 0);
        if (!pid[i]) {
            job(i + 1);
            _exit(0);
        }
    }
    for (unsigned i = 0; i < 2; i++) {
        int status;
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
    }
    shared();
    int in = named("in", 1), tmp = open("/tmp/x", O_CREAT | O_RDWR, 0600);
    assert(copy_file_range(in, NULL, tmp, NULL, 10, 0) == -1 && errno == EXDEV);
    off_t from = 100, to = 150;
    assert(copy_file_range(in, &from, in, &to, 100, 0) == -1 && errno == EINVAL);
    struct iovec v[2] = {{a, 100}, {b, 100}};
    assert(lseek(in, 0, SEEK_SET) == 0);
    assert(syscall(SYS_preadv2, in, v, 2, -1L, 0, 0) == 200 && lseek(in, 0, SEEK_CUR) == 200);
    assert(syscall(SYS_pwritev2, in, v, 2, 0L, 0, RWF_SYNC) == 200);
    assert(syscall(SYS_preadv2, in, v, 2, 0L, 0, RWF_NOWAIT) == -1 && errno == EOPNOTSUPP);
    assert(!readahead(in, 0, 1 << 20));
    close(in);
    close(tmp);
    assert(!unlink("/tmp/x") && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
