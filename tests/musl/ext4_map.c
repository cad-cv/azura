// Share cache frames through fork, msync twice and dirty after sync.
// Truncate and rebind live aliases while keeping private COW data isolated.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/map", O_RDWR | O_CREAT, 0644);
    assert(fd >= 0 && !ftruncate(fd, 8195));
    char *p = mmap(NULL, 8195, 3, MAP_SHARED, fd, 0);
    char *q = mmap(NULL, 8195, 3, MAP_PRIVATE, fd, 0);
    assert(p != MAP_FAILED && q != MAP_FAILED);
    p[0] = 'a';
    p[8194] = 'x';
    q[4096] = 'p';
    assert(msync(p + 1, 4096, MS_SYNC) < 0 && errno == EINVAL);
    assert(!msync(p, 8195, MS_SYNC));
    int pid = fork(), status;
    assert(pid >= 0);
    if (!pid) {
        assert(p[0] == 'a' && q[8194] == 'x');
        p[0] = 'b';
        p[4096] = 'c';
        _exit(0);
    }
    assert(waitpid(pid, &status, 0) == pid && !status);
    char c;
    assert(p[0] == 'b' && pread(fd, &c, 1, 4096) == 1 && c == 'c' && q[4096] == 'p');
    assert(!msync(p, 8195, MS_SYNC));
    assert(!ftruncate(fd, 4096));
    pid = fork();
    assert(pid >= 0);
    if (!pid)
        _exit(*(volatile char *)(p + 8192));
    assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    assert(!ftruncate(fd, 8195) && !p[4096] && !p[8194] && q[4096] == 'p');
    assert(pwrite(fd, "y", 1, 4096) == 1 && p[4096] == 'y');
    p[8194] = 'z';
    p[8195] = 9;
    assert(!close(fd) && umount("/mnt") < 0 && errno == EBUSY);
    assert(!munmap(p, 8195) && !munmap(q, 8195) && !umount("/mnt"));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    fd = open("/mnt/map", O_RDWR);
    assert(fd >= 0 && pread(fd, &c, 1, 0) == 1 && c == 'b');
    assert(pread(fd, &c, 1, 4096) == 1 && c == 'y');
    assert(pread(fd, &c, 1, 8194) == 1 && c == 'z');
    assert(!ftruncate(fd, 8196) && pread(fd, &c, 1, 8195) == 1 && !c);
    assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
