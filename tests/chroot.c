// Verify chroot error paths and process-local lookup on the console disk.
// Also checks that cwd stays independent and children inherit the root.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x)                                                         \
    do {                                                                 \
        if (!(x)) {                                                      \
            printf("chroot failed line %d errno %d\n", __LINE__, errno); \
            return 1;                                                    \
        }                                                                \
    } while (0)

int main(void)
{
    char buf[32];
    CHECK(chroot("/missing") < 0 && errno == ENOENT);
    CHECK(chroot("/bin/busybox") < 0 && errno == ENOTDIR);
    CHECK(!mkdir("/jail", 0755) && !mkdir("/jail/sub", 0755));
    CHECK(!symlink("/sub", "/jail/abs"));
    int old = open("/", O_DIRECTORY | O_RDONLY);
    CHECK(old >= 0);
    CHECK(!chdir("/jail/sub") && !chroot("/jail"));
    CHECK(getcwd(buf, sizeof buf) && !strcmp(buf, "/sub"));
    CHECK(!access("/../../abs", F_OK));
    CHECK(!faccessat(old, "../bin/sh", F_OK, 0));
    close(old);
    CHECK(access("/bin/sh", F_OK) < 0 && errno == ENOENT);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid)
        _exit(access("/sub", F_OK) || chroot("/sub") || !access("/sub", F_OK));
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status && !access("/sub", F_OK));
    puts("chroot ok");
    return 0;
}
