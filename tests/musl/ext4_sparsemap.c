// Private holes remain sparse and COW, even after a write allocates
// their disk blocks. Truncation must revoke only the original aliases.
#include <assert.h>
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
    int fd = open("/mnt/sparse", O_CREAT | O_RDWR, 0600);
    assert(fd >= 0 && !ftruncate(fd, 12288));
    char *p = mmap(0, 12288, 3, MAP_PRIVATE, fd, 0);
    assert(p != MAP_FAILED && !p[0] && !p[4096]);
    p[8192] = 8;
    struct stat st;
    assert(!fstat(fd, &st) && !st.st_blocks);
    assert(pwrite(fd, "a", 1, 4096) == 1 && !ftruncate(fd, 0) && p[8192] == 8);
    for (int i = 0; i < 2; i++) {
        int pid = fork(), status;
        if (!pid)
            _exit(*(volatile char *)(p + i * 4096));
        assert(pid > 0 && waitpid(pid, &status, 0) == pid);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    }
    assert(!ftruncate(fd, 12288) && !p[0] && !p[4096] && p[8192] == 8);
    assert(!munmap(p, 12288) && !close(fd) && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
