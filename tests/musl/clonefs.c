// clone with CLONE_FS: processes with one root, working directory and umask,
// until unshare or the end, what must not be combined with it, set-ID programs
// meanwhile, and the helper with which browsers leave the file system.
#include "ns.h"
#include <dirent.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/xattr.h>

#define DIR_A "/tmp/fs/a"
#define DIR_B "/tmp/fs/b"
#define RAW (1u << 13) // CAP_NET_RAW

static int in(const char *want)
{
    char now[256];
    return getcwd(now, sizeof now) && !strcmp(now, want);
}
static unsigned mask(void)
{
    unsigned m = umask(0);
    umask(m);
    return m;
}
static unsigned long capabilities(int drop)
{
    struct { unsigned version; int pid; } h = {0x20080522, 0};
    struct { unsigned effective, permitted, inheritable; } d[2] = {0};
    CHECK(!(drop ? syscall(SYS_capset, &h, d) : syscall(SYS_capget, &h, d)));
    return d[0].effective | (unsigned long)d[1].effective << 32;
}

// All see what one of them changes, a fork gets a copy.
static void sharing(void)
{
    int p[2];
    char c;
    CHECK(!chdir("/tmp") && !pipe(p));
    umask(022);
    CHILD(CLONE_FS, CHECK(in("/tmp") && mask() == 022 && !chdir(DIR_A)); umask(027));
    CHECK(in(DIR_A) && mask() == 027);
    CHILD(0, CHECK(in(DIR_A) && mask() == 027 && !chdir("/")); umask(0));
    CHECK(in(DIR_A) && mask() == 027);
    pid_t k = spawn(CLONE_FS);
    if (!k)
        _exit(read(p[0], &c, 1) == 1 && in(DIR_B) && mask() == 077 && !access("../a/inside", F_OK) ? 0 : 1);
    CHECK(k > 0 && !chdir(DIR_B));
    umask(077);
    CHECK(write(p[1], "x", 1) == 1 && !finish(k));
    int fd = open("made", O_CREAT | O_RDWR, 0666);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0777) == 0600 && !close(fd) && !unlink(DIR_B "/made"));
    // The one who made it goes first, the others keep it.
    CHILD(0, {
        k = spawn(CLONE_FS);
        if (!k) {
            pid_t g = spawn(CLONE_FS);
            if (g)
                _exit(g < 0);
            while (getppid() != 1)
                usleep(1000);
            CHECK(in(DIR_B) && !chdir(DIR_A) && write(p[1], "y", 1) == 1);
            _exit(0);
        }
        CHECK(!finish(k) && read(p[0], &c, 1) == 1 && c == 'y' && in(DIR_A));
    });
    while (waitpid(-1, NULL, 0) > 0)
        ;
    CHECK(in(DIR_B) && !close(p[0]) && !close(p[1]));
    umask(022);
}

static int visit(void *path) { return chdir(path) ? 1 : 0; }

// The flags of Chromium: the child borrows the memory too.
static void borrowed(void)
{
    static char stack[16384] __attribute__((aligned(16)));
    CHECK(!chdir("/"));
    pid_t k = clone(visit, stack + sizeof stack, CLONE_VM | CLONE_VFORK | CLONE_FS | SIGCHLD, DIR_A);
    CHECK(k > 0 && !finish(k) && in(DIR_A));
    struct { unsigned long flags, pidfd, child, parent, exit_signal, stack, size, tls; } a = {.flags = CLONE_FS, .exit_signal = SIGCHLD};
    k = syscall(SYS_clone3, &a, sizeof a);
    if (!k)
        _exit(visit(DIR_B));
    CHECK(k > 0 && !finish(k) && in(DIR_B));
}

// Each of these ends the sharing, but not if it fails.
static void apart(void)
{
    FAILS(spawn(CLONE_FS | CLONE_NEWNS), EINVAL);
    FAILS(spawn(CLONE_FS | CLONE_NEWUSER), EINVAL);
    static const int ways[] = {CLONE_FS, CLONE_NEWNS, CLONE_NEWUSER, CLONE_FS | CLONE_NEWUTS};
    for (int i = 0; i < 4; i++) {
        CHECK(!chdir(DIR_A));
        CHILD(CLONE_FS, CHECK(!unshare(ways[i]) && in(DIR_A) && !chdir(DIR_B)); umask(0));
        CHECK(in(DIR_A) && mask() == 022);
    }
    CHILD(CLONE_FS, CHECK(!unshare(CLONE_NEWUTS) && !chdir(DIR_B))); // has nothing to do with it
    CHECK(in(DIR_B));
    CHILD(CLONE_FS, CHECK(!setuid(1000)); FAILS(unshare(CLONE_FS | CLONE_NEWNS), EPERM); CHECK(!chdir(DIR_A)));
    CHECK(in(DIR_A));
    // Nobody may put the others under different mounts.
    int fd = open("/proc/self/ns/mnt", O_RDONLY);
    CHECK(fd >= 0);
    CHILD(CLONE_FS, FAILS(setns(fd, CLONE_NEWNS), EINVAL); CHECK(!unshare(CLONE_FS) && !setns(fd, CLONE_NEWNS) && in("/")));
    CHECK(in(DIR_A) && !close(fd));
    int p[2];
    char c, path[64];
    CHECK(!pipe(p));
    pid_t k = spawn(CLONE_NEWUSER);
    if (!k)
        _exit(read(p[0], &c, 1) != 1);
    snprintf(path, sizeof path, "/proc/%d/ns/user", k);
    CHECK((fd = open(path, O_RDONLY)) >= 0);
    CHILD(CLONE_FS, FAILS(setns(fd, CLONE_NEWUSER), EINVAL); CHECK(!unshare(CLONE_FS) && !setns(fd, CLONE_NEWUSER)));
    CHECK(write(p[1], "x", 1) == 1 && !finish(k) && !close(fd) && !close(p[0]) && !close(p[1]));
}

static void copy(const char *to, unsigned mode)
{
    static char buf[65536];
    int from = open("/bin/clonefs", O_RDONLY), out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0700);
    CHECK(from >= 0 && out >= 0);
    ssize_t n;
    while ((n = read(from, buf, sizeof buf)) > 0)
        CHECK(write(out, buf, n) == n);
    CHECK(!n && !close(from) && !close(out) && !chmod(to, mode));
}

// The program says what it got: 1 for the user, 2 for the capability.
static int gains(const char *program, int shared, int trusted)
{
    int p[2], status;
    CHECK(!pipe2(p, O_CLOEXEC));
    pid_t k = fork();
    CHECK(k >= 0);
    if (!k) {
        CHECK(!prctl(PR_SET_KEEPCAPS, trusted));
        CHECK(!setgid(1000) && !setuid(1000));
        if (trusted) {
            struct { unsigned version; int pid; } h = {0x20080522, 0};
            struct { unsigned effective, permitted, inheritable; } d[2] = {{1u << 7, 1u << 7, 0}, {0}}; // CAP_SETUID
            CHECK(!syscall(SYS_capset, &h, d));
        }
        pid_t other = shared ? spawn(CLONE_FS) : fork();
        CHECK(other >= 0);
        if (!other) { // until the program closes its end
            char c;
            close(p[1]);
            _exit(read(p[0], &c, 1) != 0);
        }
        execl(program, "gains", NULL);
        _exit(99);
    }
    close(p[0]);
    close(p[1]);
    CHECK(waitpid(k, &status, 0) == k && WIFEXITED(status));
    while (waitpid(-1, NULL, 0) > 0)
        ;
    return WEXITSTATUS(status);
}

// Somebody else could still change the directory below a set-ID program.
static void programs(void)
{
    unsigned v2[5] = {0x02000001, RAW, 0, 0, 0};
    copy("/tmp/fs/plain", 0755);
    copy("/tmp/fs/root", 04755);
    copy("/tmp/fs/raw", 0755);
    CHECK(!setxattr("/tmp/fs/raw", "security.capability", v2, sizeof v2, 0));
    CHECK(gains("/tmp/fs/plain", 0, 0) == 0 && gains("/tmp/fs/plain", 1, 0) == 0);
    CHECK(gains("/tmp/fs/root", 0, 0) == 3);
    CHECK(gains("/tmp/fs/root", 1, 0) == 0);
    CHECK(gains("/tmp/fs/root", 1, 1) == 1); // could have become root anyway
    CHECK(gains("/tmp/fs/raw", 0, 0) == 2);
    CHECK(gains("/tmp/fs/raw", 1, 0) == 0);
    CHECK(!unlink("/tmp/fs/plain") && !unlink("/tmp/fs/root") && !unlink("/tmp/fs/raw"));
}

// A process without privileges cannot chroot. Before it gives up those of its
// user namespace it starts a helper, which later moves both into a directory
// that is empty as soon as the helper is gone.
static void sandbox(void)
{
    CHECK(!chdir(DIR_A));
    CHILD(CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWIPC, {
        int ask[2], answer[2];
        char c;
        CHECK(!pipe(ask) && !pipe(answer));
        pid_t helper = spawn(CLONE_FS);
        CHECK(helper >= 0);
        if (!helper) {
            CHECK(read(ask[0], &c, 1) == 1 && !chroot("/proc/self/fdinfo"));
            capabilities(1);
            CHECK(!chdir("/") && write(answer[1], "x", 1) == 1);
            _exit(0);
        }
        CHECK(capabilities(0));
        capabilities(1);
        CHECK(!capabilities(0));
        FAILS(chroot("/tmp"), EPERM);
        CHECK(!access("/tmp/fs/a/inside", F_OK) && !access("inside", F_OK));
        CHECK(write(ask[1], "x", 1) == 1 && read(answer[0], &c, 1) == 1 && !finish(helper));
        FAILS(open("/tmp/fs/a/inside", O_RDONLY), ENOENT);
        FAILS(open("/proc/self/status", O_RDONLY), ENOENT);
        FAILS(open("inside", O_RDONLY), ENOENT);
        FAILS(open("../../tmp", O_RDONLY), ENOENT);
        FAILS(open("/0", O_RDONLY), ENOENT);
        CHECK(open("/new", O_CREAT | O_RDWR, 0600) == -1);
        DIR *d = opendir("/");
        for (struct dirent *e; d && (e = readdir(d));)
            CHECK(!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."));
    });
    CHECK(in(DIR_A) && !access("/tmp/fs/a/inside", F_OK));
}

// The new root counts for everyone, and so does pivot_root.
static void roots(void)
{
    CHILD(0, {
        CHECK(!chdir("/"));
        CHILD(CLONE_FS, CHECK(!chroot("/tmp/fs") && !chdir("/b")));
        CHECK(in("/b") && !access("/a/inside", F_OK));
        FAILS(access("/tmp", F_OK), ENOENT);
        CHILD(0, CHECK(in("/b"))); // forks begin there
    });
    CHILD(CLONE_NEWNS, {
        CHECK(!mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) && !mount("new", DIR_B, "tmpfs", 0, NULL));
        CHECK(!mkdir(DIR_B "/old", 0755) && !mkdir(DIR_B "/here", 0755) && !chdir("/"));
        CHILD(CLONE_FS, CHECK(!syscall(SYS_pivot_root, DIR_B, DIR_B "/old") && in("/")));
        CHECK(in("/") && !access("/here", F_OK) && !access("/old/tmp/fs/a/inside", F_OK));
        CHILD(CLONE_FS, CHECK(!umount2("/old", MNT_DETACH) && !chdir("/here")));
        CHECK(in("/here"));
        FAILS(access("/old/tmp", F_OK), ENOENT);
    });
}

int main(int argc, char **argv)
{
    if (argc == 1 && !strcmp(argv[0], "gains"))
        return !geteuid() | (capabilities(0) & RAW ? 2 : 0);
    CHECK(!mkdir("/tmp/fs", 0755) && !mkdir(DIR_A, 0755) && !mkdir(DIR_B, 0755));
    CHECK(!close(open(DIR_A "/inside", O_CREAT | O_RDWR, 0644)));
    long heap = 0;
    for (int i = 0; i < 3; i++) {
        sharing();
        borrowed();
        apart();
        programs();
        sandbox();
        roots();
        CHECK(!chdir("/"));
        if (!i)
            heap = syscall(10005);
    }
    long left = syscall(10005) - heap;
    if (left >= 4096)
        dprintf(2, "%ld bytes left\n", left);
    CHECK(left < 4096);
    CHECK(!unlink(DIR_A "/inside") && !rmdir(DIR_A) && !rmdir(DIR_B) && !rmdir("/tmp/fs"));
    puts("clonefs ok");
}
