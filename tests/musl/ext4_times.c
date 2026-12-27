// Automatic timestamps on ext4: which operation moves which time, access times
// after the relatime rule, O_NOATIME and noatime, creation times, and all of
// them after a remount.
#include "cred.h"
#include <dirent.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <time.h>

enum { A = 1, M = 2, C = 4 };
static struct stat last;

static int later(struct timespec a, struct timespec b)
{
    return a.tv_sec > b.tv_sec || (a.tv_sec == b.tv_sec && a.tv_nsec > b.tv_nsec);
}

// The times that moved since the last call.
static int moved(const char *path)
{
    struct stat st;
    CHECK(!lstat(path, &st));
    int mask = (later(st.st_atim, last.st_atim) ? A : 0) | (later(st.st_mtim, last.st_mtim) ? M : 0) |
               (later(st.st_ctim, last.st_ctim) ? C : 0);
    last = st;
    usleep(1000);
    return mask;
}

static void list(const char *path)
{
    DIR *d = opendir(path);
    CHECK(d);
    while (readdir(d))
        ;
    CHECK(!closedir(d));
}

static long born(const char *path)
{
    struct { unsigned mask, skip[19]; long atime[2], btime[2], rest[22]; } x = {0};
    CHECK(!syscall(SYS_statx, AT_FDCWD, path, 0, 0xfff, &x) && (x.mask & 0x800));
    return x.btime[0];
}

int main(void)
{
    char c = 'x', text[8];
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    int fd = open("f", O_CREAT | O_RDWR, 0644);
    CHECK(fd >= 0 && moved("f") == (A | M | C));
    CHECK(write(fd, "12345", 5) == 5 && moved("f") == (M | C));
    CHECK(pread(fd, &c, 1, 0) == 1 && moved("f") == A); // read after a change
    CHECK(pread(fd, &c, 1, 0) == 1 && moved("f") == 0); // and not again
    CHECK(!chmod("f", 0600) && moved("f") == C);
    CHECK(pread(fd, &c, 1, 0) == 1 && moved("f") == A);
    CHECK(!link("f", "g") && moved("f") == C && !unlink("g") && moved("f") == C);
    CHECK(!rename("f", "h") && moved("h") == C && !rename("h", "f") && moved("f") == C);
    CHECK(!ftruncate(fd, 5000) && moved("f") == (M | C) && !ftruncate(fd, 5000) && moved("f") == (M | C));
    CHECK(!fallocate(fd, 3, 0, 4096) && moved("f") == (M | C));
    CHECK(!fsetxattr(fd, "user.t", "1", 1, 0) && moved("f") == C);
    int quiet = open("f", O_RDONLY | O_NOATIME);
    CHECK(quiet >= 0 && read(quiet, &c, 1) == 1 && moved("f") == 0 && !close(quiet));
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED && moved("f") == A);
    p[0] = 'm';
    CHECK(!msync(p, 4096, MS_SYNC) && moved("f") == (M | C) && !munmap(p, 4096));
    // A day later once more.
    struct timespec old[2] = {{time(NULL) - 90000, 0}, {1000000000, 5}};
    CHECK(!futimens(fd, old) && !close(fd));
    moved("f");
    CHECK((fd = open("f", O_RDONLY)) >= 0 && read(fd, &c, 1) == 1 && moved("f") == A && !close(fd));

    CHECK(!mkdir("d", 0755) && moved("d") == (A | M | C));
    CHECK(!close(open("d/x", O_CREAT | O_WRONLY, 0600)) && moved("d") == (M | C));
    list("d");
    CHECK(moved("d") == A);
    list("d");
    CHECK(moved("d") == 0);
    CHECK(!unlink("d/x") && moved("d") == (M | C));
    CHECK(!symlink("f", "l"));
    usleep(1000);
    CHECK(moved("l") && !chown("f", 1, 1) && readlink("l", text, 8) == 1);
    moved("f");
    struct stat before = last;
    long made = born("f");
    CHECK(made <= time(NULL) && made >= time(NULL) - 60);
    CHECK(!chdir("/") && !umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", MS_NOATIME, NULL) && !chdir("/mnt"));
    CHECK(moved("f") == 0 && !later(before.st_atim, last.st_atim) && !later(before.st_ctim, last.st_ctim) && born("f") == made);
    CHECK(last.st_mtim.tv_sec == 1000000000 && last.st_mtim.tv_nsec == 5);
    CHECK((fd = open("f", O_RDWR)) >= 0 && write(fd, "n", 1) == 1 && moved("f") == (M | C));
    CHECK(read(fd, &c, 1) == 1 && moved("f") == 0 && !close(fd));
    CHECK(!mount(NULL, "/mnt", NULL, MS_REMOUNT, NULL) && (fd = open("f", O_RDONLY)) >= 0);
    CHECK(read(fd, &c, 1) == 1 && moved("f") == A && !close(fd));
    CHECK(!chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    puts("times ok");
    return 0;
}
