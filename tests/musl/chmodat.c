// fchmodat2 (452) on tmpfs: flags, symlinks, empty paths, O_PATH descriptors
// and permission checks. fchmodat (53) must keep ignoring a fourth argument.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define EMPTY 0x1000
#define CHECK(x) do { if (!(x)) { \
    printf("chmodat line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)
#define FAILS(call, code) CHECK((call) == -1 && errno == (code))

static long chmod2(int dir, const char *path, unsigned mode, unsigned flags)
{
    errno = 0;
    return syscall(452, dir, path, mode, flags);
}

static unsigned mode(const char *path)
{
    struct stat st;
    CHECK(!lstat(path, &st));
    return st.st_mode & 07777;
}

int main(void)
{
    CHECK(!mkdir("/tmp/chmodat", 0755) && !chdir("/tmp/chmodat"));
    int fd = open("file", O_CREAT | O_RDWR, 0644);
    int dir = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(fd >= 0 && dir >= 0 && !symlink("file", "link") && !symlink("gone", "dangling"));

    // Plain and NOFOLLOW calls change a regular file, links are followed.
    CHECK(!chmod2(dir, "file", 0600, 0) && mode("file") == 0600);
    CHECK(!chmod2(dir, "file", 0170000 | 04751, AT_SYMLINK_NOFOLLOW) && mode("file") == 04751);
    CHECK(!chmod2(AT_FDCWD, "link", 0640, 0) && mode("file") == 0640);
    CHECK(!chmod2(-1, "/tmp/chmodat/file", 0644, 0) && mode("file") == 0644);

    // A link itself has no changeable mode, dangling or not.
    unsigned before = mode("link");
    FAILS(chmod2(dir, "link", 0600, AT_SYMLINK_NOFOLLOW), EOPNOTSUPP);
    FAILS(chmod2(dir, "dangling", 0600, AT_SYMLINK_NOFOLLOW), EOPNOTSUPP);
    FAILS(chmod2(dir, "dangling", 0600, 0), ENOENT);
    CHECK(mode("link") == before && mode("file") == 0644);

    // Empty paths name the descriptor, including O_PATH ones and the cwd.
    CHECK(!chmod2(fd, "", 0611, EMPTY) && mode("file") == 0611);
    CHECK(!chmod2(fd, "", 0612, EMPTY | AT_SYMLINK_NOFOLLOW) && mode("file") == 0612);
    CHECK(!chmod2(dir, "file", 0613, EMPTY) && mode("file") == 0613);
    int path = open("file", O_PATH), link = open("link", O_PATH | O_NOFOLLOW);
    CHECK(path >= 0 && link >= 0);
    CHECK(!chmod2(path, "", 0614, EMPTY) && mode("file") == 0614);
    FAILS(syscall(52, path, 0600), EBADF); // musl fchmod would retry via /proc
    FAILS(chmod2(link, "", 0600, EMPTY), EOPNOTSUPP);
    CHECK(!chmod2(AT_FDCWD, "", 0711, EMPTY) && mode("/tmp/chmodat") == 0711);
    FAILS(chmod2(fd, "", 0600, 0), ENOENT);
    FAILS(chmod2(-1, "", 0600, EMPTY), EBADF);

    // Flags are checked before the path. Errors leave the mode alone.
    FAILS(chmod2(dir, "file", 0600, 0x200), EINVAL);
    FAILS(chmod2(dir, "file", 0600, 0x800), EINVAL);
    FAILS(chmod2(dir, (char *)1, 0600, 0x80000000u), EINVAL);
    FAILS(chmod2(dir, (char *)1, 0600, 0), EFAULT);
    FAILS(chmod2(-1, "file", 0600, 0), EBADF);
    FAILS(chmod2(fd, "file", 0600, 0), ENOTDIR);
    FAILS(chmod2(dir, "missing", 0600, 0), ENOENT);
    CHECK(mode("file") == 0614);
    CHECK(!syscall(53, dir, "file", 0620, 0x200) && mode("file") == 0620);

    // Owners outside the file's group cannot set the set-group-ID bit.
    CHECK(!chmod("/tmp/chmodat", 0755) && !chown("file", 1000, 2000));
    int pid = fork(), status;
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!setgid(1000) && !setuid(1000));
        CHECK(!chmod2(dir, "file", 02755, 0) && mode("file") == 0755);
        FAILS(chmod2(dir, "link", 0600, AT_SYMLINK_NOFOLLOW), EOPNOTSUPP);
        FAILS(chmod2(dir, ".", 0777, 0), EPERM);
        _exit(0);
    }
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    CHECK(!chmod2(dir, "file", 02755, 0) && mode("file") == 02755);

    close(fd), close(dir), close(path), close(link);
    CHECK(!unlink("file") && !unlink("link") && !unlink("dangling"));
    CHECK(!chdir("/") && !rmdir("/tmp/chmodat"));
    puts("chmodat ok");
    return 0;
}
