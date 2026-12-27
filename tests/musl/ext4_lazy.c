// Directories are read when somebody first looks into them. After each new
// mount: hard links in two directories share an inode whichever comes first,
// and rmdir, rename, ".." and watches work on directories nobody has read yet.
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static void again(void)
{
    assert(!chdir("/") && !umount("/mnt"));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
}

static int entries(const char *path)
{
    int count = 0;
    DIR *d = opendir(path);
    assert(d);
    while (readdir(d))
        count++;
    assert(!closedir(d));
    return count - 2;
}

int main(void)
{
    char path[64], buf[512];
    struct stat a, b;
    assert(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    assert(!mkdir("one", 0755) && !mkdir("two", 0755) && !mkdir("two/deep", 0755) && !mkdir("empty", 0755));
    for (int i = 0; i < 200; i++) {
        sprintf(path, "two/deep/%d", i);
        int f = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
        assert(f >= 0 && write(f, path, 10) == 10 && !close(f));
    }
    assert(!link("two/deep/7", "one/seven"));

    again();
    // The second name turns up while the first is open and longer than on disk.
    int f = open("one/seven", O_RDWR | O_APPEND);
    assert(f >= 0 && write(f, "more", 4) == 4 && !fstat(f, &a));
    assert(!stat("two/deep/7", &b) && a.st_ino == b.st_ino && b.st_nlink == 2 && b.st_size == 14);
    assert(!unlink("one/seven") && !fstat(f, &a) && a.st_nlink == 1 && !close(f));

    again();
    assert(rmdir("two") == -1 && errno == ENOTEMPTY);
    again();
    assert(rename("empty", "two") == -1 && errno == ENOTEMPTY);
    assert(rename("one", "empty") == 0 && !rmdir("empty"));

    again();
    // Move a directory that nobody has read, then go through it.
    assert(!mkdir("new", 0755) && entries("new") == 0);
    assert(!rename("two/deep", "new/here") && !stat("new", &a) && !stat("new/here/..", &b) && a.st_ino == b.st_ino);
    assert(entries("two") == 0 && entries("new/here") == 200);
    again();
    assert(!chdir("new/here") && getcwd(buf, sizeof buf) && !strcmp(buf, "/mnt/new/here"));
    assert(!chdir("..") && getcwd(buf, sizeof buf) && !strcmp(buf, "/mnt/new") && !chdir("/mnt"));

    again();
    int watch = inotify_init1(IN_NONBLOCK);
    assert(watch >= 0 && inotify_add_watch(watch, "new/here", IN_DELETE) > 0);
    assert(open("new/here/none", O_RDONLY) == -1 && errno == ENOENT);
    for (int i = 0; i < 200; i++) {
        sprintf(path, "new/here/%d", i);
        assert(!unlink(path));
    }
    assert(read(watch, buf, sizeof buf) > 0 && !close(watch));

    again();
    assert(!rmdir("new/here") && !rmdir("new") && !rmdir("two"));
    assert(!chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
