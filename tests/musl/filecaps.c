// File capabilities: what an exec grants, bounding and ambient sets, refusal,
// and their loss on a write or a new owner. Runs copies of itself, on tmpfs
// and on ext4 when ext4_filecaps.c includes this file.
#include "cred.h"
#include <sys/auxv.h>
#include <sys/xattr.h>

#ifndef SELF
#define SELF "/bin/filecaps"
#endif
#define NAME "security.capability"
#define RAW (1u << 13)  // CAP_NET_RAW
#define BIND (1u << 10) // CAP_NET_BIND_SERVICE

static char want[5][16];
static const char *program;

static void copy(const char *to, unsigned mode)
{
    static char buf[65536];
    int in = open(SELF, O_RDONLY), out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0700);
    CHECK(in >= 0 && out >= 0);
    ssize_t n;
    while ((n = read(in, buf, sizeof buf)) > 0)
        CHECK(write(out, buf, n) == n);
    CHECK(!n && !close(in) && !close(out) && !chmod(to, mode));
}

static int grant(const char *path, unsigned permitted, unsigned inheritable, int effective)
{
    unsigned v2[5] = {0x02000000 | effective, permitted, inheritable, 0, 0};
    return setxattr(path, NAME, v2, sizeof v2, 0);
}

static int granted(const char *path) { return getxattr(path, NAME, NULL, 0) == 20; }

static void launch(void)
{
    execl(program, program, want[0], want[1], want[2], NULL);
    CHECK(0);
}

static void expect(const char *path, unsigned effective, unsigned permitted, int secure)
{
    program = path;
    snprintf(want[0], 16, "%u", effective);
    snprintf(want[1], 16, "%u", permitted);
    snprintf(want[2], 16, "%d", secure);
}

static void bounded(void)
{
    DENY(execl("full", "x", NULL), EPERM); // may not run with less than it asks for
    launch();
}

static void no_new(void)
{
    CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
    launch();
}

static void unable(void)
{
    DENY(grant("full", RAW, 0, 1), EPERM);
    DENY(removexattr("full", NAME), EPERM);
    CHECK(granted("full"));
}

static int as_bounded(void)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        CHECK(!prctl(PR_CAPBSET_DROP, 13, 0, 0, 0));
        _exit(as_user(1000, 1000, NULL, 0, bounded) != 0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

// An ambient capability passes through a plain exec. A file with its own
// capabilities cancels it, but may take the inheritable ones.
static int as_ambient(void)
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct caps c;
        CHECK(!prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0) && !setgroups(0, NULL) && !setgid(1000) && !setuid(1000));
        CHECK(!caps(0, &c));
        c.effective = c.permitted = c.inheritable = BIND;
        memset(c.high, 0, sizeof c.high);
        CHECK(!caps(1, &c) && !prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 10, 0, 0));
        launch();
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

static int child(char **argv)
{
    struct caps c;
    CHECK(!caps(0, &c) && c.effective == strtoul(argv[1], NULL, 10) && c.permitted == strtoul(argv[2], NULL, 10));
    CHECK((int)getauxval(AT_SECURE) == atoi(argv[3]));
    if (c.effective & RAW) {
        int s = socket(AF_INET, SOCK_RAW, 1);
        CHECK(s >= 0 || errno != EPERM);
    }
    return 0;
}

static void filecaps(void)
{
    unsigned v3[6] = {0x03000001, RAW, 0, 0, 0, 0}, short2[4] = {0x02000000};
    umask(0);
    copy("full", 0755);
    copy("quiet", 0755);
    copy("inherit", 0755);
    copy("plain", 0755);
    copy("suid", 04755);
    CHECK(!grant("full", RAW | BIND, 0, 1) && !grant("quiet", RAW, 0, 0) && !grant("inherit", 0, BIND | RAW, 1) && !grant("suid", RAW, 0, 1));
    DENY(setxattr("plain", NAME, short2, 16, 0), EINVAL);
    DENY(setxattr("plain", NAME, v3, 20, 0), EINVAL);
    CHECK(!as_user(1000, 1000, NULL, 0, unable));
    expect("full", RAW | BIND, RAW | BIND, 1);
    CHECK(!as_user(1000, 1000, NULL, 0, launch));
    expect("full", 0, 0, 1);
    CHECK(!as_user(1000, 1000, NULL, 0, no_new));
    expect("quiet", 0, RAW, 1);
    CHECK(!as_user(1000, 1000, NULL, 0, launch));
    expect("suid", RAW, RAW, 1); // not all of root's
    CHECK(!as_user(1000, 1000, NULL, 0, launch));
    expect("quiet", 0, 0, 0);
    CHECK(!as_bounded());
    expect("plain", BIND, BIND, 0);
    CHECK(!as_ambient());
    expect("inherit", BIND, BIND, 1);
    CHECK(!as_ambient());
    expect("quiet", 0, RAW, 1);
    CHECK(!as_ambient());
    expect("inherit", 0, 0, 1); // it asks for the effective set, so the exec is secure
    CHECK(!as_user(1000, 1000, NULL, 0, launch));
    // Version 3 for the root of this namespace, and for another one.
    CHECK(!setxattr("plain", NAME, v3, 24, 0));
    expect("plain", RAW, RAW, 1);
    CHECK(!as_user(1000, 1000, NULL, 0, launch));
    v3[5] = 77;
    CHECK(!setxattr("plain", NAME, v3, 24, 0));
    expect("plain", 0, 0, 0);
    CHECK(!as_user(1000, 1000, NULL, 0, launch) && !removexattr("plain", NAME));
    // A write, a truncation and a new owner take them away, also from root.
    int fd = open("quiet", O_WRONLY);
    CHECK(fd >= 0 && granted("quiet") && pwrite(fd, "\177", 1, 0) == 1 && !close(fd));
    DENY(getxattr("quiet", NAME, NULL, 0), ENODATA);
    CHECK(!grant("quiet", RAW, 0, 0) && !truncate("quiet", 100000));
    DENY(getxattr("quiet", NAME, NULL, 0), ENODATA);
    CHECK(!grant("quiet", RAW, 0, 0) && !chown("quiet", 0, 5));
    DENY(getxattr("quiet", NAME, NULL, 0), ENODATA);
    CHECK(!grant("quiet", RAW, 0, 0) && !chmod("quiet", 0700) && granted("quiet"));
    CHECK(!close(open("quiet", O_WRONLY | O_TRUNC)) && !granted("quiet"));
    CHECK(!mkdir("dir", 0755) && !grant("dir", RAW, 0, 0) && !chown("dir", 5, 5) && granted("dir"));
}

#ifndef EXT4
int main(int argc, char **argv)
{
    if (argc == 4)
        return child(argv);
    CHECK(!mkdir("/tmp/f", 0755) && !chdir("/tmp/f"));
    filecaps();
    CHECK(!chdir("/"));
    clean("/tmp/f");
    puts("filecaps ok");
    return 0;
}
#endif
