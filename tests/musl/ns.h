// Helpers for the namespace and cgroup tests.
#pragma once
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { dprintf(2, "%s line %d errno %d\n", __FILE__, __LINE__, errno); exit(1); } } while (0)
#define FAILS(x, e) CHECK((x) == -1 && errno == (e))

static char text[8192];
static inline char *slurp(const char *path)
{
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, text, sizeof text - 1);
    if (fd >= 0)
        close(fd);
    text[n < 0 ? 0 : n] = 0;
    return n < 0 ? NULL : text;
}
static inline int put(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        return -1;
    int n = write(fd, s, strlen(s)), e = errno;
    close(fd);
    errno = e;
    return n == (int)strlen(s) ? 0 : -1;
}
static inline pid_t spawn(unsigned long flags) // fork with namespace flags
{
    return syscall(SYS_clone, flags | SIGCHLD, 0, 0, 0, 0);
}
static inline int finish(pid_t pid)
{
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 256 + WTERMSIG(status);
}
#define CHILD(flags, ...) do { pid_t p_ = spawn(flags); CHECK(p_ >= 0); if (!p_) { __VA_ARGS__; _exit(0); } CHECK(!finish(p_)); } while (0)
