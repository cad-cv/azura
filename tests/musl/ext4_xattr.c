// Extended attributes: replace, list, remove, limits and permissions, inside
// the inode and in a block of their own, kept across a remount.
#include "cred.h"
#include <stdlib.h>
#include <sys/xattr.h>

static char big[4096], got[4096];

static void name_of(char *out, unsigned i)
{
    sprintf(out, "user.many%0*u", 1 + i % 20, i);
}

static void user(void)
{
    char buf[64];
    CHECK(!chdir("/mnt"));
    DENY(setxattr("file", "user.a", "x", 1, 0), EACCES);
    DENY(setxattr("file", "trusted.t", "x", 1, 0), EPERM);
    DENY(setxattr("open", "security.s", "x", 1, 0), EPERM);
    DENY(getxattr("file", "trusted.t", buf, 64), ENODATA);
    CHECK(getxattr("file", "user.a", buf, 64) == 3 && !setxattr("open", "user.mine", "1", 1, 0));
    CHECK(listxattr("file", buf, 64) == 7 + 11 && !strcmp(buf, "user.a") && !strcmp(buf + 7, "security.s"));
}

int main(void)
{
    char name[300], list[8192];
    struct stat st;
    umask(0);
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    CHECK(!chmod(".", 0755) && !close(open("file", O_CREAT | O_RDWR, 0644)) && !close(open("open", O_CREAT | O_RDWR, 0666)));
    CHECK(!symlink("file", "link") && !mkdir("dir", 0755));
    // Behind the inode.
    CHECK(listxattr("file", NULL, 0) == 0);
    CHECK(!setxattr("file", "user.a", "one", 3, XATTR_CREATE) && !setxattr("file", "security.s", "", 0, 0));
    DENY(setxattr("file", "user.a", "two", 3, XATTR_CREATE), EEXIST);
    DENY(setxattr("file", "user.b", "two", 3, XATTR_REPLACE), ENODATA);
    DENY(setxattr("file", "user.b", "two", 3, 4), EINVAL);
    CHECK(getxattr("link", "user.a", NULL, 0) == 3 && getxattr("file", "security.s", got, 10) == 0);
    DENY(getxattr("file", "user.a", got, 2), ERANGE);
    DENY(setxattr("file", "other.x", "1", 1, 0), EOPNOTSUPP);
    DENY(setxattr("file", "user.", "1", 1, 0), EINVAL);
    DENY(lsetxattr("link", "user.a", "1", 1, 0), EPERM);
    CHECK(!lsetxattr("link", "trusted.link", "L", 1, 0) && lgetxattr("link", "trusted.link", got, 9) == 1);
    memset(name, 'n', sizeof name);
    memcpy(name, "user.", 5);
    name[299] = 0;
    DENY(setxattr("file", name, "1", 1, 0), ERANGE);
    CHECK(!stat("file", &st) && st.st_blocks == 0);
    CHECK(!setxattr("file", "trusted.t", "T", 1, 0) && !as_user(1000, 1000, NULL, 0, user));
    // In a block.
    for (unsigned i = 0; i < sizeof big; i++)
        big[i] = i * 7;
    int fd = open("file", O_RDWR);
    CHECK(fd >= 0 && !fsetxattr(fd, "user.big", big, 3000, 0) && !stat("file", &st) && st.st_blocks == 8);
    DENY(fsetxattr(fd, "user.more", big, 3000, 0), ENOSPC);
    DENY(fsetxattr(fd, "user.more", big, 4096, 0), ENOSPC);
    DENY(fsetxattr(fd, "user.more", big, 70000, 0), E2BIG);
    CHECK(fgetxattr(fd, "user.big", got, sizeof got) == 3000 && !memcmp(got, big, 3000));
    CHECK(!fsetxattr(fd, "user.big", big + 1, 2500, XATTR_REPLACE) && !close(fd));
    // Many, added and removed in different orders.
    for (unsigned i = 0; i < 60; i++) {
        name_of(name, i);
        CHECK(!setxattr("dir", name, big + i, i % 17, 0));
    }
    for (unsigned i = 0; i < 60; i += 3) {
        name_of(name, i * 7 % 60);
        CHECK(!removexattr("dir", name));
    }
    DENY(removexattr("dir", "user.none"), ENODATA);
    // Freed with the file, also when it is still open.
    CHECK(!close(open("gone", O_CREAT | O_RDWR, 0600)) && !setxattr("gone", "user.big", big, 3000, 0) && !unlink("gone"));
    CHECK(!chdir("/") && !umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    CHECK(getxattr("file", "user.big", got, sizeof got) == 2500 && !memcmp(got, big + 1, 2500));
    CHECK(getxattr("file", "user.a", got, sizeof got) == 3 && !memcmp(got, "one", 3));
    CHECK(getxattr("open", "user.mine", got, 9) == 1 && lgetxattr("link", "trusted.link", got, 9) == 1);
    unsigned found = 0;
    ssize_t len = listxattr("dir", list, sizeof list);
    CHECK(len > 0);
    for (char *p = list; p < list + len; p += strlen(p) + 1, found++) {
        unsigned i = atoi(p + 9);
        CHECK(getxattr("dir", p, got, sizeof got) == i % 17 && !memcmp(got, big + i, i % 17));
    }
    CHECK(found == 40);
    CHECK(!removexattr("file", "user.big") && !stat("file", &st) && st.st_blocks == 0);
    CHECK(!chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    puts("xattr ok");
    return 0;
}
