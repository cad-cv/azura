// RENAME_EXCHANGE and RENAME_NOREPLACE in the working directory, on tmpfs here
// and on ext4 when ext4_exchange.c includes this file.
#include "cred.h"
#include <sys/syscall.h>

static int swap(const char *a, const char *b, unsigned flags)
{
    return syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, flags);
}

static ino_t ino_of(const char *path)
{
    struct stat st;
    CHECK(!lstat(path, &st));
    return st.st_ino;
}

static nlink_t links_of(const char *path)
{
    struct stat st;
    CHECK(!lstat(path, &st));
    return st.st_nlink;
}

static void trade(const char *a, const char *b)
{
    ino_t x = ino_of(a), y = ino_of(b);
    CHECK(!swap(a, b, 2) && ino_of(a) == y && ino_of(b) == x);
}

static void exchange(void)
{
    put("one", 0600, 0, 0);
    put("two", 0644, 0, 0);
    CHECK(!mkdir("d", 0755) && !mkdir("d/full", 0755) && !mkdir("e", 0755) && !mkdir("e/sub", 0755));
    put("d/full/file", 0600, 0, 0);
    CHECK(!symlink("one", "d/link"));
    trade("one", "two");
    trade("one", "d/link"); // across directories and types
    trade("d/full", "e/sub"); // both directories move
    CHECK(links_of("d") == 3 && links_of("e") == 3 && !access("e/sub/file", F_OK));
    trade("d/full", "two"); // a directory against a file
    CHECK(links_of("d") == 2 && ino_of("two/..") == ino_of("."));
    trade("d/full", "two");
    CHECK(links_of("d") == 3 && ino_of("d/full/..") == ino_of("d") && ino_of("e/sub/..") == ino_of("e"));
    CHECK(!link("two", "same") && !swap("two", "same", 2));
    DENY(swap("one", "none", 2), ENOENT);
    DENY(swap("one", "two", 3), EINVAL);
    DENY(swap("one", "two", 4), EINVAL);
    DENY(swap("d", "d/full", 2), EINVAL);
    DENY(swap("d/full", "d", 2), EINVAL);
    DENY(swap("one", "two", 1), EEXIST);
    CHECK(!swap("same", "d/new", 1) && access("same", F_OK) && links_of("d/new") == 2);
}

static void remove_all(void)
{
    CHECK(!unlink("one") && !unlink("two") && !unlink("d/link") && !unlink("d/new") && !unlink("e/sub/file"));
    CHECK(!rmdir("d/full") && !rmdir("d") && !rmdir("e/sub") && !rmdir("e"));
}

#ifndef EXT4
int main(void)
{
    CHECK(!mkdir("/tmp/x", 0755) && !chdir("/tmp/x"));
    exchange();
    remove_all();
    CHECK(!chdir("/") && !rmdir("/tmp/x"));
    puts("exchange ok");
    return 0;
}
#endif
