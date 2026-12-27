// Check per-thread filesystem credentials, fork inheritance and file ownership.
// main toggles group access without changing the effective user or group.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/fsuid.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("fsids line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

static void *worker(void *unused)
{
    (void)unused;
    return setfsuid(100) == 42 && setfsgid(101) == 43 ? NULL : (void *)1;
}

int main(void)
{
    umask(0);
    CHECK(!mkdir("/tmp/shared", 0777));
    CHECK(setfsgid(43) == 0 && setfsuid(42) == 0);
    CHECK(!geteuid() && !getegid());
    pthread_t thread;
    void *result;
    CHECK(!pthread_create(&thread, NULL, worker, NULL));
    CHECK(!pthread_join(thread, &result) && !result);
    CHECK(setfsuid(-1) == 42 && setfsgid(-1) == 43);
    int fd = open("/tmp/shared/a", O_CREAT | O_RDWR, 0640);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && st.st_uid == 42 && st.st_gid == 43);
    close(fd);
    CHECK(!mkdir("/tmp/shared/b", 0700));
    CHECK(!stat("/tmp/shared/b", &st) && st.st_uid == 42 && st.st_gid == 43);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child)
        _exit(setfsuid(0) != 42 || setfsgid(0) != 43);
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
    CHECK(setfsuid(99) == 42);
    CHECK(open("/tmp/shared/a", O_WRONLY) < 0 && errno == EACCES);
    fd = open("/tmp/shared/a", O_RDONLY);
    CHECK(fd >= 0);
    close(fd);
    CHECK(setfsgid(44) == 43);
    CHECK(open("/tmp/shared/a", O_RDONLY) < 0 && errno == EACCES);
    CHECK(open("/tmp/shared/b/x", O_CREAT | O_RDWR, 0600) < 0 && errno == EACCES);
    CHECK(setfsuid(0) == 99 && setfsgid(0) == 44);
    CHECK(!unlink("/tmp/shared/a") && !rmdir("/tmp/shared/b") && !rmdir("/tmp/shared"));
    puts("fsids ok");
    return 0;
}
