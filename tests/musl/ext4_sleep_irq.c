// Throttled cold overwrites sleep inside ext4. Check signal boundaries,
// kill during DMA, and replacement of a sibling's write buffer at the same VA.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t caught;

static void handler(int sig)
{
    caught = sig;
}

static int fd;
static atomic_int tid;
static char *buf;

static void queued(int pid)
{
    for (int i = 0; syscall(10001, pid) != 1; i++) {
        assert(i < 500);
        usleep(1000);
    }
}

static void *replace(void *unused)
{
    (void)unused;
    atomic_store(&tid, syscall(SYS_gettid));
    assert(pwrite(fd, buf, 4096, 4 * 4096) == -1 && errno == EFAULT);
    return NULL;
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    fd = open("/mnt/f", O_CREAT | O_RDWR, 0644);
    static char init[6 * 4096];
    assert(fd >= 0 && write(fd, init, sizeof init) == sizeof init);
    assert(!close(fd) && !umount("/mnt"));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    fd = open("/mnt/f", O_RDWR);
    assert(fd >= 0);
    memset(init, 'w', sizeof init);
    // Start an openat contender only after the cold writer owns the disk.
    int start[2];
    assert(!pipe(start));
    int waiter = fork();
    assert(waiter >= 0);
    if (!waiter) {
        struct sigaction sa = {.sa_handler = handler};
        assert(!sigaction(SIGUSR1, &sa, NULL));
        char b;
        assert(read(start[0], &b, 1) == 1);
        assert(open("/mnt/blocked", O_CREAT | O_EXCL | O_RDWR, 0600) == -1 && errno == EINTR && caught == SIGUSR1);
        _exit(0);
    }
    for (int i = 0; i < 4; i++) {
        struct sigaction sa = {.sa_handler = handler, .sa_flags = i == 1 ? SA_RESTART : 0};
        assert(!sigaction(SIGUSR1, &sa, NULL));
        int pid = fork();
        assert(pid >= 0);
        if (!pid) {
            // Page 1 is warm after the restarted write. Page 2 is still cold.
            long n = pwrite(fd, init, i == 2 ? 8192 : 4096, (i == 2 ? 1 : i) * 4096);
            assert(caught == SIGUSR1);
            assert(i ? n == 4096 : n == -1 && errno == EINTR);
            _exit(0);
        }
        queued(pid);
        if (!i) {
            assert(write(start[1], "x", 1) == 1);
            queued(waiter);
            assert(!kill(waiter, SIGUSR1));
        }
        assert(!kill(pid, i == 3 ? SIGKILL : SIGUSR1));
        int status;
        assert(waitpid(pid, &status, 0) == pid);
        assert(i == 3 ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL : !status);
    }

    int status;
    assert(waitpid(waiter, &status, 0) == waiter && !status);
    assert(!close(start[0]) && !close(start[1]));
    assert(open("/mnt/blocked", O_RDONLY) == -1 && errno == ENOENT);

    int flags = MAP_ANONYMOUS | MAP_PRIVATE;
    buf = mmap(NULL, 4096, 3, flags, -1, 0);
    assert(buf != MAP_FAILED);
    memset(buf, 'a', 4096);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, replace, NULL));
    while (!atomic_load(&tid))
        usleep(1000);
    queued(atomic_load(&tid));
    assert(!munmap(buf, 4096));
    assert(mmap(buf, 4096, 3, flags | MAP_FIXED, -1, 0) == buf);
    memset(buf, 'b', 4096);
    assert(!pthread_join(thread, NULL) && !munmap(buf, 4096));
    assert(pread(fd, init, sizeof init, 0) == sizeof init);
    for (unsigned i = 0; i < sizeof init; i++)
        assert(init[i] == (i / 4096 == 1 ? 'w' : 0));
    assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
