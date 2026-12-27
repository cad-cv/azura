// Run PATH searches and nested shebangs through musl execvp. Check that
// only successful image replacement closes descriptors marked CLOEXEC.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x)                                                                               \
    do {                                                                                       \
        if (!(x)) {                                                                            \
            printf("scripts line %d errno %d\n", __LINE__, errno);                             \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[0], "/bin/scripts") && !strcmp(argv[1], "nested arg") &&
        !strcmp(argv[2], "/tmp/test") && !strcmp(argv[3], "/tmp/outer") &&
        !strcmp(argv[4], "tail"))
        return 19;
    if (!strcmp(argv[0], "/bin/scripts")) {
        char b[4];
        if (argc != 4 || strcmp(argv[1], "nested arg") || strcmp(argv[2], "/tmp/test") ||
            strcmp(argv[3], "tail") || read(3, b, 1) != 1 || *b != 'i' ||
            fcntl(4, F_GETFD) != -1 || errno != EBADF)
            return 9;
        return 17;
    }
    int keep = open("/bad", O_RDONLY);
    int drop = open("/bad", O_RDONLY | O_CLOEXEC);
    CHECK(keep == 3 && drop == 4 && fcntl(drop, F_GETFD) == FD_CLOEXEC);
    int script = open("/tmp/test", O_CREAT | O_RDWR, 0644);
    CHECK(script >= 0);
    char *args[] = {"test", "tail", NULL};
    CHECK(execv("/tmp/test", args) < 0 && errno == EACCES);
    CHECK(!fchmod(script, 0755));
    const char loop[] = "#!/tmp/test\n";
    CHECK(write(script, loop, sizeof loop - 1) == sizeof loop - 1);
    CHECK(execv("/tmp/test", args) < 0 && errno == ELOOP && fcntl(drop, F_GETFD) == FD_CLOEXEC);
    const char line[] = "#!  /bin/scripts\t nested arg  \n";
    CHECK(pwrite(script, line, sizeof line - 1, 0) == sizeof line - 1 && !close(script));
    CHECK(!setenv("PATH", "/missing:/tmp:/bin", 1));
    pid_t pid = fork();
    if (!pid) {
        execvp("test", args);
        _exit(99);
    }
    int status;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == (17 << 8));
    CHECK(lseek(keep, 0, SEEK_CUR) == 1 && !close(keep) && !close(drop));
    script = open("/tmp/outer", O_CREAT | O_WRONLY, 0755);
    CHECK(script >= 0 && write(script, loop, sizeof loop - 1) == sizeof loop - 1 &&
          !close(script));
    pid = fork();
    if (!pid) {
        execv("/tmp/outer", args);
        _exit(99);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == (19 << 8));
    CHECK(!unlink("/tmp/test") && !unlink("/tmp/outer"));
    pid = fork();
    if (!pid) {
        execv("/script", args);
        _exit(99);
    }
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == (23 << 8));
    puts("scripts ok");
}
