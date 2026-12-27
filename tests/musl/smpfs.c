// Processes that share root, working directory and umask (CLONE_FS) and end on
// several CPUs at once, while others fork, leave the group or change it. Every
// group has its own directory and numbers: what is freed too early turns up in
// another one, and what is never freed keeps the mount busy.
#include "smp.h"
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>

#define TOP "/tmp/smpfs"
enum { GROUPS = 7, KIDS = 4 };
static int alone;

static void inside(int group)
{
    char want[32], have[64];
    int n = snprintf(want, sizeof want, TOP "/%d", group);
    assert(getcwd(have, sizeof have) && !strncmp(have, want, n) && (!have[n] || !strcmp(have + n, "/below")));
}

static void change(int group, int i)
{
    char to[32];
    assert(umask(group << 6 | (i & 63)) >> 6 == (unsigned)group);
    snprintf(to, sizeof to, i & 1 ? TOP "/%d/below" : TOP "/%d", group);
    assert(!chdir(to));
}

static void member(int group, int kind, double at)
{
    int status;
    pid_t pid;
    while (now() < at)
        if (alone)
            sched_yield();
    switch (kind) {
    case 0: // only ends
        break;
    case 1:
        for (int i = 0; i < 6; i++) {
            change(group, i);
            inside(group);
        }
        break;
    case 2: // what it does from here on is its own business
        inside(group);
        assert(!unshare(CLONE_FS) && !chdir("/") && umask(0777) >> 6 == (unsigned)group && umask(0777) == 0777);
        break;
    case 3: // a copy of what others are giving up
        assert((pid = fork()) >= 0);
        if (!pid) {
            inside(group);
            assert(umask(0) >> 6 == (unsigned)group && !chdir("/"));
            _exit(5);
        }
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 5);
    }
    _exit(5);
}

// Who starts the others may be the first or the last to go.
static void leader(int group, int rounds)
{
    assert(!prctl(PR_SET_CHILD_SUBREAPER, 1));
    umask(group << 6);
    change(group, 0);
    for (int r = 0; r < rounds; r++) {
        pid_t first = fork();
        assert(first >= 0);
        if (!first) {
            double at = now() + 200e-6;
            for (int k = 0; k < KIDS; k++) {
                pid_t pid = syscall(SYS_clone, CLONE_FS | SIGCHLD, 0, 0, 0, 0);
                assert(pid >= 0);
                if (!pid)
                    member(group, (r >> k) % 4, at);
            }
            if (r & 1)
                member(group, r / 2 % 3, at);
            _exit(5);
        }
        int status, seen = 0;
        while (waitpid(-1, &status, 0) > 0) {
            assert(WIFEXITED(status) && WEXITSTATUS(status) == 5);
            seen++;
        }
        assert(errno == ECHILD && seen == KIDS + 1);
        inside(group); // the first one had a copy
        assert(umask(group << 6) == (unsigned)group << 6);
    }
    _exit(0);
}

int main(void)
{
    char path[64];
    int rounds = cpus() > 1 ? 400 : 60, status;
    alone = cpus() == 1;
    printf("cpus=%d\n", cpus());
    fflush(stdout);
    assert(!mkdir(TOP, 0755) && !mount("smpfs", TOP, "tmpfs", 0, NULL));
    for (int g = 0; g < GROUPS; g++) {
        snprintf(path, sizeof path, TOP "/%d", g);
        assert(!mkdir(path, 0755));
        strcat(path, "/below");
        assert(!mkdir(path, 0755));
    }
    long before = 0;
    for (int again = 0; again < 3; again++) { // the first one warms up
        for (int g = 0; g < GROUPS; g++) {
            pid_t pid = fork();
            assert(pid >= 0);
            if (!pid)
                leader(g, rounds);
        }
        for (int g = 0; g < GROUPS; g++)
            assert(wait(&status) > 0 && WIFEXITED(status) && !WEXITSTATUS(status));
        if (!again)
            before = pages();
    }
    long lost = before - pages();
    if (lost > 24)
        printf("%ld pages lost\n", lost);
    assert(lost <= 24);
    assert(!chdir(TOP) && umount(TOP) == -1 && errno == EBUSY && !chdir("/"));
    assert(!umount(TOP) && !rmdir(TOP)); // nobody is in there any more
    puts("smpfs ok");
    return 0;
}
