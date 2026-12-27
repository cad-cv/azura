// AF_UNIX test fixtures. Keep exact sockaddr lengths and require
// every child to exit successfully, even during large stress loops.
#pragma once
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define SA(a) ((struct sockaddr *)&(a))
#define FAIL(call, err) assert((call) == -1 && errno == (err))
#define PATH_ADDR {AF_UNIX, "/tmp/unix.sock"}
#define ABSTRACT {AF_UNIX, "\0a\0b"}

static inline int endpoint(int type)
{
    int fd = socket(AF_UNIX, type, 0);
    assert(fd >= 0);
    return fd;
}

static inline void pair(int type, int *sv)
{
    assert(!socketpair(AF_UNIX, type, 0, sv));
}

static inline void reap(pid_t pid)
{
    int st;
    assert(waitpid(pid, &st, 0) > 0 && WIFEXITED(st) && !WEXITSTATUS(st));
}

static inline void echo(int fd)
{
    char c;
    assert(write(fd, "x", 1) == 1);
    assert(read(fd, &c, 1) == 1 && c == 'y');
}
