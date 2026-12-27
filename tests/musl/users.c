// Permission checks as an unprivileged user: classes, groups, directories,
// sticky and set-group-ID rules, ownership calls and access(2).
#include "cred.h"
#include <sys/time.h>
#include <sys/xattr.h>
#include <sys/un.h>

static void owner(void) // 1000:1000, no other group
{
    CHECK(getuid() == 1000 && geteuid() == 1000 && !getgroups(0, NULL));
    // The owner class decides alone, even where others could read.
    DENY(open("/tmp/u/mine044", O_RDONLY), EACCES);
    int fd = open("/tmp/u/mine600", O_RDWR);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && !close(fd));
    DENY(open("/tmp/u/root600", O_RDONLY), EACCES);
    DENY(open("/tmp/u/root644", O_WRONLY), EACCES);
    DENY(open("/tmp/u/root644", O_RDONLY | O_TRUNC), EACCES);
    fd = open("/tmp/u/root644", O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    DENY(open("/tmp/u/root644", O_RDONLY | O_NOATIME), EPERM);
    DENY(truncate("/tmp/u/root644", 0), EACCES);
    DENY(open("/tmp/u/group640", O_RDONLY), EACCES);
    // Search, listing and names need different bits of a directory.
    DENY(open("/tmp/u/closed/file", O_RDONLY), EACCES);
    DENY(chdir("/tmp/u/closed"), EACCES);
    DENY(open("/tmp/u/blind", O_RDONLY | O_DIRECTORY), EACCES);
    fd = open("/tmp/u/blind/file", O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    DENY(open("/tmp/u/new", O_CREAT | O_WRONLY, 0600), EACCES);
    DENY(mkdir("/tmp/u/new", 0700), EACCES);
    DENY(symlink("a", "/tmp/u/new"), EACCES);
    DENY(unlink("/tmp/u/root644"), EACCES);
    DENY(rename("/tmp/u/mine600", "/tmp/u/other"), EACCES);
    // Sticky directory: own names only.
    put("/tmp/u/sticky/own", 0600, 1000, 1000);
    DENY(unlink("/tmp/u/sticky/root"), EPERM);
    DENY(rename("/tmp/u/sticky/root", "/tmp/u/sticky/x"), EPERM);
    DENY(rename("/tmp/u/sticky/own", "/tmp/u/sticky/root"), EPERM);
    CHECK(!rename("/tmp/u/sticky/own", "/tmp/u/sticky/own2") && !unlink("/tmp/u/sticky/own2"));
    DENY(open("/tmp/u/sticky/trap", O_RDONLY), EACCES);
    DENY(link("/tmp/u/root644", "/tmp/u/sticky/hard"), EPERM);
    CHECK(!link("/tmp/u/mine600", "/tmp/u/sticky/hard") && !unlink("/tmp/u/sticky/hard"));
    // Ownership, modes and times.
    DENY(chmod("/tmp/u/root644", 0666), EPERM);
    DENY(chown("/tmp/u/root644", 1000, -1), EPERM);
    DENY(chown("/tmp/u/mine600", 1001, -1), EPERM);
    DENY(chown("/tmp/u/mine600", -1, 1001), EPERM);
    CHECK(!chown("/tmp/u/mine600", 1000, 1000) && !chmod("/tmp/u/mine600", 0640));
    struct timespec old[2] = {{1, 0}, {1, 0}}, omit[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
    DENY(utimensat(AT_FDCWD, "/tmp/u/root644", NULL, 0), EACCES);
    DENY(utimensat(AT_FDCWD, "/tmp/u/root644", old, 0), EPERM);
    DENY(utimensat(AT_FDCWD, "/tmp/u/any666", old, 0), EPERM);
    CHECK(!utimensat(AT_FDCWD, "/tmp/u/any666", NULL, 0));
    CHECK(!utimensat(AT_FDCWD, "/tmp/u/root644", omit, 0));
    CHECK(!utimensat(AT_FDCWD, "/tmp/u/mine600", old, 0));
    // access
    DENY(access("/tmp/u/root644", W_OK), EACCES);
    DENY(access("/tmp/u/root644", X_OK), EACCES);
    DENY(access("/tmp/u/closed/file", F_OK), EACCES);
    CHECK(!access("/tmp/u/root644", R_OK) && !access("/tmp/u", X_OK));
    DENY(execl("/tmp/u/mine600", "x", NULL), EACCES);
    // Device nodes.
    DENY(open("/dev/console", O_RDWR), EACCES);
    DENY(open("/dev/kmsg", O_WRONLY), EACCES);
    fd = open("/dev/null", O_RDWR);
    CHECK(fd >= 0 && !close(fd));
    DENY(chmod("/dev/null", 0600), EPERM);
    // A socket name needs write permission.
    struct sockaddr_un a = {AF_UNIX, "/tmp/u/socket"};
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(s >= 0);
    DENY(connect(s, (void *)&a, sizeof a), EACCES);
    strcpy(a.sun_path, "/tmp/u/never");
    DENY(bind(s, (void *)&a, sizeof a), EACCES);
}

static void member(void) // 1001:1001 with group 500
{
    gid_t list[4];
    CHECK(getgroups(4, list) == 1 && list[0] == 500);
    int fd = open("/tmp/u/group640", O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    DENY(open("/tmp/u/group640", O_WRONLY), EACCES);
    // Set-group-ID directory: the group and the bit are inherited, umask holds.
    umask(027);
    CHECK(!mkdir("/tmp/u/team/dir", 0777) && mode_of("/tmp/u/team/dir") == 02750);
    fd = open("/tmp/u/team/file", O_CREAT | O_RDWR, 0666);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && st.st_uid == 1001 && st.st_gid == 500);
    CHECK((st.st_mode & 07777) == 0640 && !close(fd));
    CHECK(!mkdir("/tmp/u/team/dir/sub", 0700) && !stat("/tmp/u/team/dir/sub", &st) && st.st_gid == 500);
    // The owner may pass a file on to a group of its own.
    CHECK(!chown("/tmp/u/team/file", -1, 1001) && !chown("/tmp/u/team/file", -1, 500));
    CHECK(!chmod("/tmp/u/team/file", 06755) && mode_of("/tmp/u/team/file") == 06755);
    fd = open("/tmp/u/team/file", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "y", 1) == 1 && !close(fd) && mode_of("/tmp/u/team/file") == 0755);
    CHECK(!chmod("/tmp/u/team/file", 06755) && !truncate("/tmp/u/team/file", 0));
    CHECK(mode_of("/tmp/u/team/file") == 0755);
    DENY(setgroups(0, NULL), EPERM);
    DENY(setgid(500), EPERM);
    DENY(setuid(0), EPERM);
    DENY(setresuid(-1, 0, -1), EPERM);
    DENY(setreuid(1000, -1), EPERM);
    CHECK(!setresuid(1001, 1001, 1001) && syscall(SYS_setfsuid, 0) == 1001 && syscall(SYS_setfsuid, -1) == 1001);
}

static void outsider(void) // file group 500 without being in it
{
    CHECK(!chmod("/tmp/u/alien", 02755) && mode_of("/tmp/u/alien") == 0755);
}

int main(void)
{
    umask(0);
    CHECK(!mkdir("/tmp/u", 0755) && !mkdir("/tmp/u/closed", 0700) && !mkdir("/tmp/u/blind", 0711));
    CHECK(!mkdir("/tmp/u/sticky", 01777) && mode_of("/tmp/u/sticky") == 01777);
    CHECK(!mkdir("/tmp/u/team", 0770) && !chown("/tmp/u/team", 0, 500) && !chmod("/tmp/u/team", 02770));
    put("/tmp/u/closed/file", 0644, 0, 0);
    put("/tmp/u/blind/file", 0644, 0, 0);
    put("/tmp/u/sticky/root", 0666, 0, 0);
    CHECK(!symlink("/tmp/u/root644", "/tmp/u/sticky/trap") && !lchown("/tmp/u/sticky/trap", 1001, 1001));
    put("/tmp/u/mine044", 0044, 1000, 1000);
    put("/tmp/u/mine600", 0600, 1000, 1000);
    put("/tmp/u/root600", 0600, 0, 0);
    put("/tmp/u/root644", 0644, 0, 0);
    put("/tmp/u/any666", 0666, 0, 0);
    put("/tmp/u/group640", 0640, 0, 500);
    put("/tmp/u/alien", 0755, 1000, 500);
    struct sockaddr_un a = {AF_UNIX, "/tmp/u/socket"};
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(s >= 0 && !bind(s, (void *)&a, sizeof a) && !chmod("/tmp/u/socket", 0755) && !listen(s, 1));
    const gid_t team = 500;
    CHECK(!as_user(1000, 1000, NULL, 0, owner));
    CHECK(!as_user(1001, 1001, &team, 1, member));
    CHECK(!as_user(1000, 1000, NULL, 0, outsider));
    // Root passes all of these, except running a file nobody may execute.
    int fd = open("/tmp/u/mine044", O_RDWR);
    CHECK(fd >= 0 && !close(fd) && !access("/tmp/u/closed/file", W_OK));
    DENY(access("/tmp/u/root600", X_OK), EACCES);
    // access judges by the real user, AT_EACCESS by the effective one.
    CHECK(!setresuid(1000, 0, 0));
    DENY(access("/tmp/u/root600", R_OK), EACCES);
    DENY(syscall(SYS_faccessat2, AT_FDCWD, "/tmp/u/root600", R_OK, 0), EACCES);
    CHECK(!syscall(SYS_faccessat2, AT_FDCWD, "/tmp/u/root600", R_OK, AT_EACCESS));
    CHECK(!setresuid(0, 0, 0));
    // Handing a program to someone else drops its set-ID bits.
    CHECK(!chmod("/tmp/u/any666", 06777) && !chown("/tmp/u/any666", 1000, -1));
    CHECK(mode_of("/tmp/u/any666") == 0777);
    CHECK(!close(s));
    clean("/tmp/u");
    puts("users ok");
}
