// POSIX ACLs: format, permission check, mask and chmod, inheritance. Runs on
// tmpfs, and on ext4 when ext4_acl.c includes this file.
#include "cred.h"
#include <stdarg.h>
#include <sys/un.h>
#include <sys/xattr.h>

#define ACCESS "system.posix_acl_access"
#define DEFAULT "system.posix_acl_default"
enum { UO = 1, U = 2, GO = 4, G = 8, M = 16, O = 32 };
struct wire {
    unsigned version;
    struct { unsigned short tag, perm; unsigned id; } e[600];
};
#define SIZE(n) (4 + (n) * 8)

// Triples of tag, permission and ID.
static struct wire *acl(unsigned n, ...)
{
    static struct wire w[2];
    static int turn;
    struct wire *a = &w[turn ^= 1];
    va_list v;
    va_start(v, n);
    a->version = 2;
    for (unsigned i = 0; i < n; i++) {
        a->e[i].tag = va_arg(v, int);
        a->e[i].perm = va_arg(v, int);
        a->e[i].id = va_arg(v, unsigned);
    }
    va_end(v);
    return a;
}
#define SET(path, type, n, ...) setxattr(path, type, acl(n, __VA_ARGS__), SIZE(n), 0)

static int is(const char *path, const char *type, unsigned n, const struct wire *want)
{
    static struct wire got;
    return getxattr(path, type, &got, sizeof got) == (ssize_t)SIZE(n) && !memcmp(&got, want, SIZE(n));
}
#define NO -1u

static void ann(void) // 1000, named in the ACL
{
    int fd = open("file", O_RDWR);
    CHECK(fd >= 0 && !close(fd) && !access("file", R_OK | W_OK));
    DENY(open("masked", O_WRONLY), EACCES);
    CHECK((fd = open("masked", O_RDONLY)) >= 0 && !close(fd));
    // The entry of the user decides, even if others may do more.
    DENY(open("barred", O_RDONLY), EACCES);
    DENY(setxattr("file", ACCESS, acl(3, UO, 7, NO, GO, 7, NO, O, 7, NO), SIZE(3), 0), EPERM);
    DENY(removexattr("file", ACCESS), EPERM);
    CHECK(getxattr("file", ACCESS, NULL, 0) == SIZE(5));
    CHECK(!mkdir("shared/ann", 0777) && !rmdir("shared/ann"));
}

static void bob(void) // 1001 with group 600
{
    int fd = open("file", O_RDONLY);
    CHECK(fd >= 0 && !close(fd));
    DENY(open("file", O_WRONLY), EACCES);
    DENY(open("file", O_RDWR), EACCES);
    DENY(mkdir("shared/bob", 0777), EACCES);
    CHECK((fd = open("barred", O_RDONLY)) >= 0 && !close(fd));
}

static void eve(void) // 1002, nobody the ACL knows
{
    DENY(open("file", O_RDONLY), EACCES);
    CHECK(!close(open("own", O_CREAT | O_RDWR, 0600)));
    CHECK(!SET("own", ACCESS, 5, UO, 6, NO, U, 4, 1000, GO, 0, NO, M, 4, NO, O, 0, NO) && mode_of("own") == 0640);
    CHECK(!unlink("own"));
}

static void formats(void)
{
    struct wire *a = acl(3, UO, 6, NO, GO, 4, NO, O, 0, NO);
    a->version = 1;
    DENY(setxattr("file", ACCESS, a, SIZE(3), 0), EOPNOTSUPP);
    a->version = 2;
    DENY(setxattr("file", ACCESS, a, SIZE(3) - 1, 0), EINVAL);
    DENY(setxattr("file", ACCESS, a, 3, 0), EINVAL);
    DENY(SET("file", ACCESS, 2, UO, 6, NO, GO, 4, NO), EINVAL);
    DENY(SET("file", ACCESS, 4, UO, 6, NO, U, 6, 5, GO, 4, NO, O, 0, NO), EINVAL); // names need a mask
    DENY(SET("file", ACCESS, 3, UO, 6, NO, O, 4, NO, GO, 0, NO), EINVAL);
    DENY(SET("file", ACCESS, 3, UO, 8, NO, GO, 4, NO, O, 0, NO), EINVAL);
    DENY(SET("file", ACCESS, 5, UO, 6, NO, U, 6, NO, GO, 4, NO, M, 4, NO, O, 0, NO), EINVAL);
    DENY(SET("file", DEFAULT, 3, UO, 6, NO, GO, 4, NO, O, 0, NO), EACCES);
    DENY(getxattr("file", ACCESS, NULL, 0), ENODATA);
    DENY(getxattr("file", "system.other", NULL, 0), EOPNOTSUPP);
    CHECK(!symlink("file", "link"));
    DENY(lsetxattr("link", ACCESS, a, SIZE(3), 0), EOPNOTSUPP);
    CHECK(!unlink("link"));
    // No more than a mode, so that is where it goes.
    CHECK(!SET("file", ACCESS, 3, UO, 6, NO, GO, 4, NO, O, 0, NO) && mode_of("file") == 0640);
    DENY(getxattr("file", ACCESS, NULL, 0), ENODATA);
    CHECK(!removexattr("file", ACCESS));
}

static void inherit(void)
{
    struct sockaddr_un name = {AF_UNIX, "team/socket"};
    CHECK(!mkdir("team", 0755));
    CHECK(!SET("team", DEFAULT, 5, UO, 7, NO, U, 7, 1000, GO, 5, NO, M, 7, NO, O, 5, NO) && mode_of("team") == 0755);
    umask(077); // counts for nothing here
    CHECK(!close(open("team/file", O_CREAT | O_RDWR, 0666)) && mode_of("team/file") == 0664);
    CHECK(is("team/file", ACCESS, 5, acl(5, UO, 6, NO, U, 7, 1000, GO, 5, NO, M, 6, NO, O, 4, NO)));
    DENY(getxattr("team/file", DEFAULT, NULL, 0), ENODATA);
    CHECK(!close(open("team/tight", O_CREAT | O_RDWR, 0600)) && mode_of("team/tight") == 0600);
    CHECK(!mkdir("team/sub", 0770) && mode_of("team/sub") == 0770);
    CHECK(is("team/sub", DEFAULT, 5, acl(5, UO, 7, NO, U, 7, 1000, GO, 5, NO, M, 7, NO, O, 5, NO)));
    CHECK(is("team/sub", ACCESS, 5, acl(5, UO, 7, NO, U, 7, 1000, GO, 5, NO, M, 7, NO, O, 0, NO)));
    CHECK(!mkfifo("team/sub/fifo", 0666) && getxattr("team/sub/fifo", ACCESS, NULL, 0) == SIZE(5));
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(s >= 0 && !bind(s, (void *)&name, sizeof name) && getxattr("team/socket", ACCESS, NULL, 0) == SIZE(5) && !close(s));
    CHECK(!symlink("x", "team/link") && mode_of("team/link") == 0777);
    // A default ACL that is only a mode acts like a umask.
    CHECK(!mkdir("plain", 0755) && !SET("plain", DEFAULT, 3, UO, 7, NO, GO, 0, NO, O, 5, NO));
    CHECK(!close(open("plain/file", O_CREAT | O_RDWR, 0666)) && mode_of("plain/file") == 0604);
    DENY(getxattr("plain/file", ACCESS, NULL, 0), ENODATA);
    CHECK(!removexattr("plain", DEFAULT) && !close(open("plain/new", O_CREAT | O_RDWR, 0666)) && mode_of("plain/new") == 0600);
    umask(0);
}

static void many(void)
{
    static struct wire big, got;
    big = (struct wire){2, {{UO, 6, NO}}};
    for (unsigned i = 0; i < 300; i++)
        big.e[1 + i].tag = U, big.e[1 + i].perm = i % 8, big.e[1 + i].id = 5000 + i;
    big.e[301].tag = GO, big.e[301].id = NO;
    big.e[302].tag = M, big.e[302].id = NO, big.e[302].perm = 7;
    big.e[303].tag = O, big.e[303].id = NO;
    CHECK(!close(open("many", O_CREAT | O_RDWR, 0600)) && !setxattr("many", ACCESS, &big, SIZE(304), 0));
    CHECK(getxattr("many", ACCESS, &got, sizeof got) == SIZE(304) && !memcmp(&got, &big, SIZE(304)));
    DENY(getxattr("many", ACCESS, &got, 100), ERANGE);
    CHECK(!unlink("many"));
}

static void acls(void)
{
    gid_t six = 600;
    char names[200];
    umask(0);
    CHECK(!chmod(".", 0777) && !close(open("file", O_CREAT | O_RDWR, 0644)));
    formats();
    CHECK(!SET("file", ACCESS, 5, UO, 6, NO, U, 6, 1000, GO, 4, NO, M, 6, NO, O, 0, NO) && mode_of("file") == 0660);
    CHECK(listxattr("file", names, sizeof names) == sizeof ACCESS && !strcmp(names, ACCESS));
    CHECK(!close(open("masked", O_CREAT | O_RDWR, 0644)) && !close(open("barred", O_CREAT | O_RDWR, 0644)) && !mkdir("shared", 0755));
    CHECK(!SET("masked", ACCESS, 5, UO, 6, NO, U, 7, 1000, GO, 4, NO, M, 7, NO, O, 0, NO));
    // chmod moves the mask and leaves the entries.
    CHECK(!chmod("masked", 0640) && is("masked", ACCESS, 5, acl(5, UO, 6, NO, U, 7, 1000, GO, 4, NO, M, 4, NO, O, 0, NO)));
    CHECK(!SET("barred", ACCESS, 5, UO, 6, NO, U, 0, 1000, GO, 4, NO, M, 7, NO, O, 4, NO));
    CHECK(!SET("shared", ACCESS, 5, UO, 7, NO, U, 7, 1000, GO, 5, NO, M, 7, NO, O, 5, NO));
    CHECK(!as_user(1000, 1000, NULL, 0, ann));
    CHECK(!SET("file", ACCESS, 6, UO, 6, NO, U, 6, 1000, GO, 2, NO, G, 4, 600, M, 6, NO, O, 0, NO));
    CHECK(!as_user(1001, 1001, &six, 1, bob) && !as_user(1002, 1002, NULL, 0, eve));
    inherit();
    many();
}

#ifndef EXT4
int main(void)
{
    CHECK(!mkdir("/tmp/a", 0777) && !chdir("/tmp/a"));
    acls();
    // Memory of its own for other attributes.
    char buf[100];
    CHECK(!setxattr("file", "user.a", "one", 3, XATTR_CREATE) && !setxattr("file", "user.a", "four", 4, XATTR_REPLACE));
    DENY(setxattr("file", "user.a", "x", 1, XATTR_CREATE), EEXIST);
    DENY(removexattr("file", "user.b"), ENODATA);
    CHECK(getxattr("file", "user.a", buf, 100) == 4 && !memcmp(buf, "four", 4) && !setxattr("file", "trusted.t", "", 0, 0));
    CHECK(listxattr("file", NULL, 0) == sizeof ACCESS + 7 + 10 && !removexattr("file", "user.a"));
    static char big[4096];
    for (int i = 0; i < 3; i++) {
        snprintf(buf, sizeof buf, "user.%d", i);
        CHECK(!setxattr("file", buf, big, sizeof big, 0));
    }
    DENY(setxattr("file", "user.4", big, sizeof big, 0), ENOSPC);
    CHECK(!chdir("/"));
    clean("/tmp/a");
    puts("acl ok");
    return 0;
}
#endif
