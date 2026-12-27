// Helpers for tests that act as an unprivileged user in a child process.
// as_user forks, drops to the given IDs for good and reports a failed CHECK.
#pragma once
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("%s line %d errno %d\n", __FILE__, __LINE__, errno); \
    fflush(stdout); _exit(1); } } while (0)
// The call must fail with exactly this error.
#define DENY(x, e) do { errno = 0; CHECK((x) == -1 && errno == (e)); } while (0)

static inline int as_user(unsigned uid, unsigned gid, const gid_t *groups, int count, void (*work)(void))
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!setgroups(count, groups) && !setresgid(gid, gid, gid) && !setresuid(uid, uid, uid));
        work();
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

static inline void put(const char *path, unsigned mode, unsigned uid, unsigned gid)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "data", 4) == 4 && !close(fd));
    CHECK(!chown(path, uid, gid) && !chmod(path, mode));
}

static inline unsigned mode_of(const char *path)
{
    struct stat st;
    CHECK(!lstat(path, &st));
    return st.st_mode & 07777;
}

static inline int clean_entry(const char *path, const struct stat *st, int type, struct FTW *f)
{
    (void)st, (void)type, (void)f;
    return remove(path);
}
// The harness compares free pages, so tests remove what they made.
static inline void clean(const char *path)
{
    CHECK(!nftw(path, clean_entry, 8, FTW_DEPTH | FTW_PHYS));
}

struct caps { unsigned effective, permitted, inheritable, high[3]; };
static inline int caps(int set, struct caps *c)
{
    unsigned header[2] = {0x20080522, 0};
    unsigned w[6];
    if (set) {
        memcpy(w, c, sizeof w);
        return syscall(91, header, w);
    }
    int err = syscall(90, header, w);
    memcpy(c, w, sizeof w);
    return err;
}
