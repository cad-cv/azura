// UTS, PID, IPC, user and network namespaces through clone, clone3, unshare,
// setns and /proc/PID/ns, seen from inside and outside.
#include "ns.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <grp.h>

static void uts(void)
{
    char name[65], before[64], after[64] = {0};
    CHECK(readlink("/proc/self/ns/uts", before, sizeof before) > 4 && !memcmp(before, "uts:[", 5));
    int home = open("/proc/self/ns/uts", O_RDONLY);
    CHECK(home >= 0);
    CHECK(!unshare(CLONE_NEWUTS) && !sethostname("inside", 6));
    CHECK(readlink("/proc/self/ns/uts", after, sizeof after) > 4 && strcmp(before, after));
    CHILD(0, CHECK(!gethostname(name, sizeof name) && !strcmp(name, "inside")));
    // A bind mount keeps a namespace without any process.
    close(open("/tmp/uts", O_CREAT | O_RDWR, 0644));
    CHECK(!mount("/proc/self/ns/uts", "/tmp/uts", NULL, MS_BIND, NULL));
    CHECK(!setns(home, CLONE_NEWUTS) && !gethostname(name, sizeof name) && strcmp(name, "inside"));
    int kept = open("/tmp/uts", O_RDONLY);
    FAILS(setns(kept, CLONE_NEWNET), EINVAL);
    CHILD(0, CHECK(!setns(kept, 0) && !gethostname(name, sizeof name) && !strcmp(name, "inside")));
    close(kept);
    close(home);
    CHECK(!umount("/tmp/uts") && !unlink("/tmp/uts"));
}

static int grandchild(void *arg) { (void)arg; pause(); return 0; }

static void pid_inside(void)
{
    int p[2];
    CHECK(!pipe(p));
    pid_t c = spawn(CLONE_NEWPID | CLONE_NEWNS);
    CHECK(c >= 0);
    if (!c) {
        CHECK(getpid() == 1 && getppid() == 0);
        CHECK(kill(1, SIGTERM) == 0); // init has no handler, so it is ignored
        CHECK(!mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL));
        CHECK(!mount("proc", "/proc", "proc", 0, NULL));
        char link[16] = {0};
        CHECK(readlink("/proc/self", link, sizeof link) == 1 && *link == '1');
        CHECK(strstr(slurp("/proc/1/status"), "NSpid:\t1\n"));
        pid_t k = fork();
        CHECK(k >= 0);
        if (!k) {
            CHECK(getpid() == 2 && getppid() == 1);
            pid_t orphan = fork();
            if (!orphan) {
                while (getppid() != 1)
                    usleep(1000);
                _exit(7);
            }
            _exit(orphan == 3 ? 0 : 1);
        }
        CHECK(k == 2 && !finish(2) && finish(3) == 7);
        FAILS(kill(1000, 0), ESRCH);
        static char stack[8192] __attribute__((aligned(16)));
        CHECK(clone(grandchild, stack + sizeof stack, SIGCHLD, NULL) == 4);
        CHECK(write(p[1], "x", 1) == 1);
        pause();
        _exit(1);
    }
    char b;
    CHECK(read(p[0], &b, 1) == 1);
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/status", c);
    char want[32];
    snprintf(want, sizeof want, "NSpid:\t%d\t1\n", c);
    CHECK(slurp(path) && strstr(text, want));
    // Join it. The caller stays outside, its children are inside.
    snprintf(path, sizeof path, "/proc/%d/ns/pid", c);
    int fd = open(path, O_RDONLY);
    pid_t join = fork();
    if (!join) {
        CHECK(!setns(fd, CLONE_NEWPID));
        pid_t k = fork();
        if (!k)
            _exit(getpid() == 5 && getppid() == 0 ? 0 : 1);
        CHECK(k > 5 && !finish(k));
        _exit(0);
    }
    CHECK(!finish(join));
    // Only SIGKILL from outside works. It takes everyone along.
    CHECK(!kill(c, SIGTERM) && !kill(c, 0) && !kill(c, SIGKILL));
    CHECK(finish(c) == 256 + SIGKILL);
    CHILD(0, { CHECK(!setns(fd, CLONE_NEWPID)); FAILS(fork(), ENOMEM); });
    close(fd);
    close(p[0]);
    close(p[1]);
}

static void clone_three(void)
{
    struct { unsigned long flags, pidfd, child, parent, exit_signal, stack, size, tls, set_tid, set_tid_size, cgroup; } a = {.flags = CLONE_NEWPID | CLONE_NEWUTS, .exit_signal = SIGCHLD};
    pid_t tid = 1;
    a.set_tid = (unsigned long)&tid;
    a.set_tid_size = 1;
    pid_t c = syscall(SYS_clone3, &a, sizeof a);
    CHECK(c >= 0);
    if (!c)
        _exit(getpid() == 1 ? 0 : 1);
    CHECK(!finish(c));
    CHECK(!unshare(0) && !unshare(CLONE_FS | CLONE_FILES));
    FAILS(unshare(1), EINVAL);
    FAILS(syscall(SYS_clone, CLONE_NEWNS | CLONE_FS | SIGCHLD, 0, 0, 0, 0), EINVAL);
}

static void ipc(void)
{
    int id = shmget(77, 4096, IPC_CREAT | 0600);
    CHECK(id >= 0);
    char *mine = shmat(id, NULL, 0);
    *mine = 'a';
    CHILD(CLONE_NEWIPC, {
        FAILS(shmget(77, 0, 0), ENOENT);
        CHECK(*mine == 'a'); // the mapping came along
        CHECK(shmget(77, 4096, IPC_CREAT | 0600) >= 0);
        CHECK(shmget(78, 4096, IPC_CREAT | 0600) >= 0); // left behind on purpose
    });
    CHECK(shmget(77, 0, 0) == id);
    FAILS(shmget(78, 0, 0), ENOENT);
    CHECK(!shmdt(mine) && !shmctl(id, IPC_RMID, NULL));
}

static void users(void)
{
    int up[2], down[2];
    char b;
    CHECK(!pipe(up) && !pipe(down));
    CHECK(!mkdir("/tmp/owned", 0755) && !chown("/tmp/owned", 1000, 1000));
    pid_t c = fork();
    if (!c) {
        CHECK(!setgid(1000) && !setuid(1000));
        CHECK(!prctl(PR_SET_DUMPABLE, 1));
        FAILS(unshare(CLONE_NEWUTS), EPERM);
        CHECK(!unshare(CLONE_NEWUSER));
        CHECK(getuid() == 65534 && getgid() == 65534);
        FAILS(put("/proc/self/uid_map", "0 0 1"), EPERM);
        FAILS(put("/proc/self/gid_map", "0 1000 1"), EPERM); // setgroups first
        CHECK(!put("/proc/self/setgroups", "deny"));
        CHECK(!put("/proc/self/gid_map", "0 1000 1") && !put("/proc/self/uid_map", "0 1000 1"));
        FAILS(put("/proc/self/uid_map", "0 1000 1"), EPERM); // once only
        CHECK(!getuid() && !geteuid() && !getgid());
        CHECK(strstr(slurp("/proc/self/uid_map"), "1000"));
        struct stat st;
        CHECK(!stat("/tmp/owned", &st) && !st.st_uid && !st.st_gid);
        CHECK(!stat("/", &st) && st.st_uid == 65534);
        FAILS(chown("/tmp/owned", 5, -1), EINVAL);
        FAILS(setgroups(0, NULL), EPERM);
        FAILS(sethostname("x", 1), EPERM); // the first UTS namespace is not ours
        FAILS(mount("none", "/tmp", "tmpfs", 0, NULL), EPERM);
        FAILS(chmod("/", 0777), EPERM);
        CHECK(!unshare(CLONE_NEWUTS | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWNET) && !sethostname("mine", 4));
        CHECK(!mount("none", "/tmp/owned", "tmpfs", 0, NULL));
        FAILS(mount("/dev/vda", "/tmp/owned", "ext4", 0, NULL), ENOENT);
        FAILS(mknod("/tmp/owned/null", S_IFCHR | 0666, 0x103), EPERM);
        FAILS(syscall(SYS_settimeofday, &(struct timeval){0}, NULL), EPERM);
        CHECK(write(up[1], "x", 1) == 1 && read(down[0], &b, 1) == 1);
        _exit(0);
    }
    CHECK(read(up[0], &b, 1) == 1);
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/status", c);
    CHECK(strstr(slurp(path), "Uid:\t1000\t1000\t1000\t1000"));
    snprintf(path, sizeof path, "/proc/%d/ns/user", c);
    int fd = open(path, O_RDONLY);
    CHILD(0, CHECK(!setns(fd, CLONE_NEWUSER) && getuid() == 65534 && !setuid(0) && !getuid()));
    close(fd);
    CHECK(write(down[1], "x", 1) == 1 && !finish(c) && !rmdir("/tmp/owned"));
    // The parent writes a wider map for a child.
    c = spawn(CLONE_NEWUSER);
    if (!c) {
        CHECK(read(down[0], &b, 1) == 1);
        CHECK(!setresgid(5, 5, 5) && !setresuid(0, 0, 0) && !setresuid(5, 5, 5) && getuid() == 5);
        FAILS(setuid(6), EPERM);
        _exit(0);
    }
    snprintf(path, sizeof path, "/proc/%d/uid_map", c);
    CHECK(!put(path, "0 100000 10\n20 200000 10\n"));
    snprintf(path, sizeof path, "/proc/%d/gid_map", c);
    CHECK(!put(path, "0 100000 10"));
    CHECK(write(down[1], "x", 1) == 1 && !finish(c));
    for (int i = 0; i < 2; i++) {
        close(up[i]);
        close(down[i]);
    }
}

static void names(void)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX, .sun_path = "\0name"};
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(!bind(s, (void *)&a, 7) && !listen(s, 1));
    CHILD(CLONE_NEWNET, {
        int c = socket(AF_UNIX, SOCK_STREAM, 0);
        FAILS(connect(c, (void *)&a, 7), ECONNREFUSED);
        CHECK(!bind(c, (void *)&a, 7));
        struct ifreq r = {.ifr_name = "lo"};
        CHECK(if_nametoindex("lo") == 1 && !if_nametoindex("eth0"));
        CHECK(!ioctl(c, SIOCGIFFLAGS, &r) && !(r.ifr_flags & IFF_UP));
        r.ifr_flags |= IFF_UP;
        CHECK(!ioctl(c, SIOCSIFFLAGS, &r) && !ioctl(c, SIOCGIFFLAGS, &r) && (r.ifr_flags & IFF_UP));
    });
    close(s);
}

int main(void)
{
    long heap = syscall(10005);
    uts();
    for (int i = 0; i < 3; i++)
        pid_inside();
    clone_three();
    ipc();
    users();
    names();
    CHECK(syscall(10005) - heap < 4096); // nothing stays behind
    puts("namespaces ok");
}
