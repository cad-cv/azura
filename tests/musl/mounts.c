// Mount namespaces: bind mounts, read-only binds, propagation, pivot_root,
// detached mounts and what mountinfo shows.
#include "ns.h"
#include <sys/statfs.h>
#include <sys/statvfs.h>

static void binds(void)
{
    CHECK(!mkdir("/tmp/a", 0755) && !mkdir("/tmp/a/sub", 0755) && !mkdir("/tmp/b", 0755));
    CHECK(!mount("one", "/tmp/a", "tmpfs", 0, "size=64k,mode=0700"));
    struct statfs fs;
    CHECK(!statfs("/tmp/a", &fs) && fs.f_blocks == 16);
    CHECK(!mkdir("/tmp/a/x", 0755) && !mount("two", "/tmp/a/x", "tmpfs", 0, NULL) && !mkdir("/tmp/a/x/deep", 0755));
    CHECK(!mount("/tmp/a", "/tmp/b", NULL, MS_BIND, NULL));
    CHECK(!access("/tmp/b/x", F_OK) && access("/tmp/b/x/deep", F_OK)); // not recursive
    struct stat s, u;
    CHECK(!stat("/tmp/a", &s) && !stat("/tmp/b", &u) && s.st_ino == u.st_ino && s.st_dev == u.st_dev);
    CHECK(!umount("/tmp/b") && !mount("/tmp/a", "/tmp/b", NULL, MS_BIND | MS_REC, NULL));
    CHECK(!access("/tmp/b/x/deep", F_OK));
    char cwd[64];
    CHECK(!chdir("/tmp/b/x/deep") && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/tmp/b/x/deep"));
    CHECK(!chdir("../..") && getcwd(cwd, sizeof cwd) && !strcmp(cwd, "/tmp/b") && !chdir("/"));
    FAILS(umount("/tmp/b"), EBUSY); // x is on it
    CHECK(!umount2("/tmp/b", MNT_DETACH) && access("/tmp/b/x", F_OK));
    // The same files, but not writable from here.
    CHECK(!mount("/tmp/a", "/tmp/b", NULL, MS_BIND, NULL));
    CHECK(!mount(NULL, "/tmp/b", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOEXEC | MS_NOSUID, NULL));
    FAILS(open("/tmp/b/f", O_CREAT | O_RDWR, 0644), EROFS);
    int fd = open("/tmp/a/f", O_CREAT | O_RDWR, 0755);
    CHECK(fd >= 0 && write(fd, "#!/bin/x\n", 9) == 9 && !close(fd));
    FAILS(open("/tmp/b/f", O_RDWR), EROFS);
    FAILS(chmod("/tmp/b/f", 0), EROFS);
    FAILS(unlink("/tmp/b/f"), EROFS);
    FAILS(truncate("/tmp/b/f", 0), EROFS);
    FAILS(rename("/tmp/b/f", "/tmp/b/g"), EROFS);
    FAILS(rename("/tmp/a/f", "/tmp/f"), EXDEV);
    FAILS(execl("/tmp/b/f", "f", NULL), EACCES);
    struct statvfs v;
    CHECK(!statvfs("/tmp/b", &v) && (v.f_flag & ST_RDONLY) && !statvfs("/tmp/a", &v) && !(v.f_flag & ST_RDONLY));
    CHECK(strstr(slurp("/proc/self/mounts"), "one /tmp/b tmpfs ro,nosuid,noexec"));
    CHECK(strstr(slurp("/proc/self/mountinfo"), " / /tmp/b ro,nosuid,noexec"));
    CHECK(!umount("/tmp/b"));
    // One file over another.
    close(open("/tmp/file", O_CREAT | O_RDWR, 0644));
    CHECK(!mount("/tmp/a/f", "/tmp/file", NULL, MS_BIND, NULL) && strstr(slurp("/tmp/file"), "#!"));
    FAILS(unlink("/tmp/file"), EBUSY);
    FAILS(mount("/tmp/a", "/tmp/file", NULL, MS_BIND, NULL), ENOTDIR);
    CHECK(!umount("/tmp/file") && !slurp("/tmp/file")[0] && !unlink("/tmp/file"));
    CHECK(!umount("/tmp/a/x") && !umount("/tmp/a") && !rmdir("/tmp/a/sub") && !rmdir("/tmp/a") && !rmdir("/tmp/b"));
}

// Tools find the mount of a file by st_dev, so no two filesystems may share it.
static void numbers(void)
{
    struct stat s[8], ns;
    CHECK(!stat("/proc/self/ns/mnt", &ns) && !mkdir("/tmp/n", 0755));
    for (int i = 0; i < 8; i++) {
        CHECK(!mount("n", "/tmp/n", "tmpfs", 0, NULL) && !stat("/tmp/n", &s[i]) && s[i].st_dev != ns.st_dev);
        for (int j = 0; j < i; j++)
            CHECK(s[i].st_dev != s[j].st_dev);
    }
    for (int i = 0; i < 8; i++)
        CHECK(!umount("/tmp/n"));
    CHECK(!rmdir("/tmp/n"));
}

static void propagate(void)
{
    int up[2], down[2];
    char b;
    CHECK(!pipe(up) && !pipe(down) && !mkdir("/tmp/s", 0755));
    CHECK(!mount("s", "/tmp/s", "tmpfs", 0, NULL) && !mount(NULL, "/tmp/s", NULL, MS_SHARED, NULL));
    CHECK(!mkdir("/tmp/s/one", 0755) && !mkdir("/tmp/s/two", 0755) && !mkdir("/tmp/s/three", 0755));
    CHECK(strstr(slurp("/proc/self/mountinfo"), "shared:"));
    pid_t c = spawn(CLONE_NEWNS);
    if (!c) {
        CHECK(!mount("i", "/tmp/s/one", "tmpfs", 0, NULL) && !mkdir("/tmp/s/one/in", 0755)); // reaches the parent
        CHECK(write(up[1], "x", 1) == 1 && read(down[0], &b, 1) == 1);
        CHECK(!access("/tmp/s/two/out", F_OK));
        CHECK(!mount(NULL, "/tmp/s", NULL, MS_SLAVE, NULL));
        CHECK(strstr(slurp("/proc/self/mountinfo"), "master:"));
        CHECK(!mount("i", "/tmp/s/three", "tmpfs", 0, NULL) && !mkdir("/tmp/s/three/in", 0755)); // no longer
        CHECK(write(up[1], "x", 1) == 1 && read(down[0], &b, 1) == 1);
        CHECK(access("/tmp/s/two/out", F_OK)); // but umount still arrives
        _exit(0);
    }
    CHECK(read(up[0], &b, 1) == 1 && !access("/tmp/s/one/in", F_OK));
    CHECK(!mount("o", "/tmp/s/two", "tmpfs", 0, NULL) && !mkdir("/tmp/s/two/out", 0755));
    CHECK(write(down[1], "x", 1) == 1 && read(up[0], &b, 1) == 1 && access("/tmp/s/three/in", F_OK));
    CHECK(!umount("/tmp/s/two") && write(down[1], "x", 1) == 1 && !finish(c));
    CHECK(!umount("/tmp/s/one") && !umount("/tmp/s") && !rmdir("/tmp/s"));
    for (int i = 0; i < 2; i++) {
        close(up[i]);
        close(down[i]);
    }
}

static void pivot(void)
{
    CHECK(!mkdir("/tmp/root", 0755));
    CHILD(CLONE_NEWNS, {
        CHECK(!mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
        FAILS(syscall(SYS_pivot_root, "/tmp/root", "/tmp/root"), EBUSY); // still on the old root
        CHECK(!mount("new", "/tmp/root", "tmpfs", 0, NULL) && !mkdir("/tmp/root/old", 0755) && !mkdir("/tmp/root/bin", 0755));
        CHECK(!mount("/bin", "/tmp/root/bin", NULL, MS_BIND, NULL));
        CHECK(!mkdir("/tmp/root/proc", 0755) && !mount("proc", "/tmp/root/proc", "proc", 0, NULL));
        CHECK(!syscall(SYS_pivot_root, "/tmp/root", "/tmp/root/old") && !chdir("/"));
        CHECK(!access("/old/tmp/root", F_OK) && !access("/bin/mounts", F_OK) && access("/tmp", F_OK));
        CHECK(!umount2("/old", MNT_DETACH) && !rmdir("/old"));
        char *m = slurp("/proc/self/mounts");
        CHECK(!strncmp(m, "new / tmpfs", 11) && strstr(m, " /bin ") && !strstr(m, "devtmpfs"));
        char *argv[] = {"mounts", "inner", NULL};
        execv("/bin/mounts", argv);
        _exit(1);
    });
    // As container runtimes do it, with both paths "."
    CHILD(CLONE_NEWNS, {
        CHECK(!mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) && !mount("new", "/tmp/root", "tmpfs", 0, NULL));
        CHECK(!chdir("/tmp/root") && !syscall(SYS_pivot_root, ".", "."));
        CHECK(!umount2(".", MNT_DETACH) && !chdir("/") && access("/bin", F_OK) && !mkdir("/fresh", 0755));
    });
    CHECK(!access("/bin", F_OK) && access("/tmp/root/fresh", F_OK) && !rmdir("/tmp/root"));
}

static void apart(void) // each namespace has its own table
{
    CHECK(!mkdir("/tmp/m", 0755));
    CHILD(CLONE_NEWNS, CHECK(!mount("x", "/tmp/m", "tmpfs", 0, NULL) && strstr(slurp("/proc/self/mounts"), "/tmp/m")));
    CHECK(!strstr(slurp("/proc/self/mounts"), "/tmp/m") && !rmdir("/tmp/m"));
    CHECK(!mkdir("/tmp/pts", 0755) && !mount("devpts", "/tmp/pts", "devpts", 0, "newinstance,ptmxmode=0666,mode=620"));
    CHECK(!access("/tmp/pts/ptmx", F_OK) && !umount("/tmp/pts") && !rmdir("/tmp/pts"));
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "inner"))
        return access("/bin/mounts", F_OK) ? 1 : 0;
    long heap = syscall(10005);
    for (int i = 0; i < 2; i++) {
        binds();
    numbers();
        propagate();
        pivot();
        apart();
    }
    CHECK(syscall(10005) - heap < 4096);
    puts("mounts ok");
}
