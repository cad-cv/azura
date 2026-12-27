// Capabilities, privileged system calls, signals, limits and /proc of others.
// main keeps root, every denial runs in a child without it.
#include "cred.h"
#include <netinet/in.h>
#include <sys/reboot.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sched.h>

static pid_t root;

static void plain(void)
{
    struct caps c;
    CHECK(!caps(0, &c) && !c.effective && !c.permitted && !c.high[0] && !c.high[1]);
    CHECK(prctl(PR_CAPBSET_READ, 21) == 1);
    c.permitted = c.effective = 1;
    DENY(caps(1, &c), EPERM);
    DENY(prctl(PR_CAPBSET_DROP, 21), EPERM);
    DENY(prctl(PR_SET_SECUREBITS, 1), EPERM);
    DENY(mount("none", "/mnt", "tmpfs", 0, NULL), EPERM);
    DENY(umount("/proc"), EPERM);
    DENY(chroot("/tmp"), EPERM);
    DENY(reboot(RB_AUTOBOOT), EPERM);
    DENY(sethostname("bad", 3), EPERM);
    DENY(setdomainname("bad", 3), EPERM);
    DENY(mknod("/tmp/dev1", S_IFCHR | 0600, 0x103), EPERM);
    CHECK(!mkfifo("/tmp/fifo1", 0600) && !unlink("/tmp/fifo1"));
    DENY(klogctl(5, NULL, 0), EPERM);
    CHECK(klogctl(10, NULL, 0) > 0 || errno == EPERM);
    // Signals reach only the own user.
    DENY(kill(root, 0), EPERM);
    DENY(kill(root, SIGKILL), EPERM);
    DENY(syscall(SYS_tkill, root, SIGTERM), EPERM);
    CHECK(!kill(root, SIGCONT)); // same session
    CHECK(!kill(getpid(), 0));
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(0, &one);
    DENY(sched_setaffinity(root, sizeof one, &one), EPERM);
    CHECK(!sched_setaffinity(0, sizeof one, &one));
    // Memory and links of a root process.
    char path[64], buf[64];
    snprintf(path, sizeof path, "/proc/%d/environ", root);
    DENY(open(path, O_RDONLY), EACCES);
    snprintf(path, sizeof path, "/proc/%d/maps", root);
    DENY(open(path, O_RDONLY), EACCES);
    snprintf(path, sizeof path, "/proc/%d/fd", root);
    DENY(open(path, O_RDONLY | O_DIRECTORY), EACCES);
    snprintf(path, sizeof path, "/proc/%d/cwd", root);
    DENY(readlink(path, buf, sizeof buf), EACCES);
    DENY(chdir(path), EACCES);
    snprintf(path, sizeof path, "/proc/%d/status", root);
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    CHECK((fd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY)) >= 0 && !close(fd));
    CHECK(readlink("/proc/self/exe", buf, sizeof buf) > 0);
    CHECK(prctl(PR_GET_DUMPABLE) == 0);
    // Limits: down is free, up is not, and other users' are off limits.
    struct rlimit r;
    DENY(prlimit(root, RLIMIT_NOFILE, NULL, &r), EPERM);
    CHECK(!setrlimit(RLIMIT_CORE, &(struct rlimit){0, 100}));
    CHECK(!setrlimit(RLIMIT_CORE, &(struct rlimit){100, 100}));
    DENY(setrlimit(RLIMIT_CORE, &(struct rlimit){0, 101}), EPERM);
    DENY(setrlimit(RLIMIT_CORE, &(struct rlimit){101, 100}), EINVAL);
    DENY(prlimit(0, 16, NULL, &r), EINVAL);
    CHECK(!setrlimit(RLIMIT_NPROC, &(struct rlimit){1, 1}));
    DENY(fork(), EAGAIN);
}

static void crowd(void)
{
    // A second process of this user exists. Exec after setuid must notice.
    pause();
}

static void memory(void)
{
    char *heap = sbrk(0);
    CHECK(!setrlimit(RLIMIT_DATA, &(struct rlimit){8 << 20, 8 << 20}));
    DENY((long)mmap(NULL, 16 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), ENOMEM);
    CHECK(syscall(SYS_brk, heap + (16 << 20)) == (long)heap);
    CHECK(!setrlimit(RLIMIT_AS, &(struct rlimit){16 << 20, 16 << 20}));
    DENY((long)mmap(NULL, 32 << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), ENOMEM);
    CHECK(mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED);
}

static void spin(void)
{
    CHECK(!setrlimit(RLIMIT_CPU, &(struct rlimit){1, 3}));
    for (;;)
        asm volatile("");
}

static void crash(void)
{
    CHECK(!setrlimit(RLIMIT_CORE, &(struct rlimit){0, 0}));
    abort();
}

static void keep(void) // starts as root in a forked child
{
    struct caps c;
    // KEEPCAPS holds the permitted set over setuid, not the effective one.
    CHECK(!prctl(PR_SET_KEEPCAPS, 1) && prctl(PR_GET_KEEPCAPS) == 1);
    CHECK(!prctl(PR_CAPBSET_DROP, 25) && !prctl(PR_CAPBSET_READ, 25));
    DENY(prctl(PR_CAPBSET_READ, 41), EINVAL);
    CHECK(!setresuid(1000, 1000, 1000) && !caps(0, &c));
    CHECK(!c.effective && (c.permitted & (1 << 10)) && (c.permitted & (1 << 12)));
    c.effective = c.permitted = c.inheritable = 1 << 10 | 1 << 6; // NET_BIND_SERVICE, SETGID
    c.high[0] = c.high[1] = c.high[2] = 0;
    CHECK(!caps(1, &c));
    DENY(chroot("/"), EPERM);
    CHECK(!setgid(77) && getegid() == 77);
    // Ambient capabilities survive an exec without root.
    DENY(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 12, 0, 0), EPERM);
    CHECK(!prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, 10, 0, 0));
    CHECK(prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 10, 0, 0) == 1);
    execl("/bin/privs", "privs", "ambient", NULL);
    CHECK(0);
}

static int child(void (*work)(void))
{
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        work();
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}

static void lookup_only(void) // DAC_READ_SEARCH reads, it does not write
{
    struct caps c = {.effective = 1 << 2, .permitted = 1 << 2};
    CHECK(!caps(1, &c) && !setresuid(0, 0, 0));
    int fd = open("/tmp/private/file", O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    DENY(open("/tmp/private/file", O_WRONLY), EACCES);
    DENY(setuid(5), EPERM);
}

static void locked(void) // SECBIT_NO_SETUID_FIXUP and its lock
{
    CHECK(!prctl(PR_SET_SECUREBITS, 4 | 8) && prctl(PR_GET_SECUREBITS) == 12);
    DENY(prctl(PR_SET_SECUREBITS, 0), EPERM);
    CHECK(!setresuid(1000, 1000, 1000) && !chroot("/"));
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "ambient")) {
        struct caps c;
        CHECK(getuid() == 1000 && !caps(0, &c));
        CHECK(c.effective == 1 << 10 && c.permitted == 1 << 10 && c.inheritable == (1 << 10 | 1 << 6));
        CHECK(!prctl(PR_GET_KEEPCAPS));
        return 0;
    }
    root = getpid();
    struct caps c;
    CHECK(!caps(0, &c) && c.effective == ~0u && c.high[0] == 0x1ff && c.high[1] == 0x1ff && !c.inheritable);
    CHECK(prctl(PR_GET_DUMPABLE) == 1);
    CHECK(!mkdir("/tmp/private", 0700));
    put("/tmp/private/file", 0600, 42, 42);
    CHECK(!chown("/tmp/private", 42, 42));
    CHECK(!as_user(1000, 1000, NULL, 0, plain));
    CHECK(!child(keep));
    CHECK(!child(lookup_only));
    CHECK(!child(locked));
    CHECK(!as_user(1000, 1000, NULL, 0, memory));
    int status = as_user(1000, 1000, NULL, 0, spin);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGXCPU);
    status = as_user(1000, 1000, NULL, 0, crash);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT && !WCOREDUMP(status));

    // Over the process limit setuid succeeds and the following exec fails.
    pid_t busy = fork();
    CHECK(busy >= 0);
    if (!busy) {
        CHECK(!setresuid(1002, 1002, 1002));
        crowd();
    }
    pid_t over = fork();
    CHECK(over >= 0);
    if (!over) {
        while (kill(busy, 0) || setpgid(0, 0))
            ;
        usleep(100000);
        CHECK(!setrlimit(RLIMIT_NPROC, &(struct rlimit){1, 1}) && !setresuid(1002, 1002, 1002));
        DENY(execl("/bin/privs", "privs", "ambient", NULL), EAGAIN);
        CHECK(!kill(busy, SIGKILL)); // the same user may
        _exit(0);
    }
    CHECK(waitpid(over, &status, 0) == over && !status);
    CHECK(waitpid(busy, &status, 0) == busy && WTERMSIG(status) == SIGKILL);

    char name[65];
    CHECK(!sethostname("azure", 5) && !gethostname(name, sizeof name) && !strcmp(name, "azure"));
    DENY(sethostname("x", 65), EINVAL);
    int fd = open("/proc/sys/kernel/hostname", O_RDONLY);
    CHECK(fd >= 0 && read(fd, name, sizeof name) == 6 && !memcmp(name, "azure\n", 6) && !close(fd));
    CHECK(!sethostname("virt", 4));
    // Root may raise a hard limit again.
    CHECK(!setrlimit(RLIMIT_FSIZE, &(struct rlimit){1, 1}));
    CHECK(!setrlimit(RLIMIT_FSIZE, &(struct rlimit){RLIM_INFINITY, RLIM_INFINITY}));
    clean("/tmp/private");
    puts("privs ok");
}
