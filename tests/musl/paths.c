// Check component errors, root and mount traversal, synthetic proc links,
// device operations and user-mounted tmpfs and devfs lifetime.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#define CHECK(x)                                                                               \
    do {                                                                                       \
        if (!(x)) {                                                                            \
            printf("paths line %d errno %d\n", __LINE__, errno);                               \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

int main(void)
{
    char b[512];
    memset(b, 'x', 300);
    b[300] = 0;
    CHECK(open(b, 0) < 0 && errno == ENAMETOOLONG);
    CHECK(open("/no/file", O_CREAT, 0666) < 0 && errno == ENOENT);
    CHECK(open("/bad/", 0) < 0 && errno == ENOTDIR);
    CHECK(open("/bad/..", 0) < 0 && errno == ENOTDIR);
    CHECK(!symlink("/dev", "/tmp/dev"));
    struct stat st;
    CHECK(!lstat("/tmp/dev/", &st) && S_ISDIR(st.st_mode));
    CHECK(unlink("/tmp/dev/") < 0 && errno == ENOTDIR && !unlink("/tmp/dev"));
    CHECK(!mkdir("/tmp/locked", 0600));
    CHECK(open("/tmp/locked/x", 0) < 0 && errno == ENOENT); // CAP_DAC_OVERRIDE searches it
    CHECK(!rmdir("/tmp/locked"));
    CHECK(!symlink("loop", "/tmp/loop"));
    CHECK(open("/tmp/loop", 0) < 0 && errno == ELOOP && !unlink("/tmp/loop"));
    CHECK(!chdir("/dev/../proc/self"));
    CHECK(readlink("cwd", b, sizeof b) == 10 && !memcmp(b, "/proc/self", 10));
    CHECK(readlink("exe", b, sizeof b) == 10 && !memcmp(b, "/bin/paths", 10));
    int fd = open("exe", 0);
    CHECK(fd >= 0 && read(fd, b, 4) == 4 && !memcmp(b, "\177ELF", 4) && !close(fd));
    fd = open("../meminfo", 0);
    CHECK(fd >= 0 && read(fd, b, 9) == 9 && !memcmp(b, "MemTotal:", 9) && !close(fd));
    CHECK(!chdir("/dev"));
    fd = open("null", O_RDWR);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && !read(fd, b, 1) && !close(fd));
    fd = open("zero", 0);
    CHECK(fd >= 0 && read(fd, b, 100) == 100 && !b[0] && !b[99] && !close(fd));
    fd = open("full", O_RDWR);
    CHECK(fd >= 0 && write(fd, "x", 1) < 0 && errno == ENOSPC && !close(fd));
    fd = open("random", 0);
    CHECK(fd >= 0 && read(fd, b, 16) == 16 && !close(fd));
    fd = open("urandom", 0);
    CHECK(fd >= 0 && read(fd, b + 16, 16) == 16 && memcmp(b, b + 16, 16) && !close(fd));
    fd = open("tty", O_RDWR);
    CHECK(fd >= 0 && isatty(fd) && !close(fd));
    CHECK(!mkdir("/tmp/m", 0755));
    CHECK(!mount(NULL, "/tmp/m", "tmpfs", 0, NULL));
    CHECK(!chdir("/tmp/m") && getcwd(b, sizeof b) && !strcmp(b, "/tmp/m"));
    CHECK(link("/bad", "bad") < 0 && errno == EXDEV);
    fd = open("tmp", O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && !close(fd) && !unlink("tmp"));
    CHECK(!chdir("..") && getcwd(b, sizeof b) && !strcmp(b, "/tmp") && !umount("m"));
    CHECK(!mount(NULL, "m", "devfs", 0, NULL));
    fd = open("m/null", 0);
    CHECK(fd >= 0 && umount("m") < 0 && errno == EBUSY && !close(fd));
    CHECK(!umount("m") && !rmdir("m"));
    // MS_MOVE takes a whole mount along, but never into itself.
    CHECK(!mkdir("m", 0755) && !mkdir("n", 0755) && !mount(NULL, "m", "tmpfs", 0, NULL));
    CHECK(!mkdir("m/sub", 0755) && !mount("m", "n", NULL, MS_MOVE, NULL));
    CHECK(access("m/sub", F_OK) < 0 && errno == ENOENT && !chdir("n/sub"));
    CHECK(getcwd(b, sizeof b) && !strcmp(b, "/tmp/n/sub") && !chdir("/tmp"));
    CHECK(mount("n", "n/sub", NULL, MS_MOVE, NULL) < 0 && errno == ELOOP);
    CHECK(mount("m", "n/sub", NULL, MS_MOVE, NULL) < 0 && errno == EINVAL);
    // On another mount, which it then covers.
    CHECK(!mount("n", "/proc", NULL, MS_MOVE, NULL) && !access("/proc/sub", F_OK) && access("n/sub", F_OK) < 0);
    CHECK(!rmdir("/proc/sub") && !umount("/proc") && !access("/proc/self", F_OK) && !rmdir("m") && !rmdir("n"));
    puts("paths ok");
}
