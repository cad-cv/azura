// Exercise tmpfs through musl and raw arm64 calls, including shared
// descriptions, directory iteration and page recovery after unlink.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x)                                                                               \
    do {                                                                                       \
        if (!(x)) {                                                                            \
            printf("vfs line %d errno %d\n", __LINE__, errno);                                 \
            return 1;                                                                          \
        }                                                                                      \
    } while (0)

int main(void)
{
    char b[512];
    struct stat st;
    CHECK(umask(027) == 022);
    CHECK(!mkdir("/tmp/d", 0777));
    int dir = open("//tmp/./d/", O_RDONLY | O_DIRECTORY);
    CHECK(dir >= 3 && !fchdir(dir) && getcwd(b, sizeof b) && !strcmp(b, "/tmp/d"));
    CHECK(!fstat(dir, &st) && (st.st_mode & 0777) == 0750);
    int fd = openat(dir, "file", O_CREAT | O_RDWR | O_EXCL, 0666);
    CHECK(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0777) == 0640);
    CHECK(open("file", O_CREAT | O_EXCL, 0644) < 0 && errno == EEXIST);
    struct iovec v[] = {{"ab", 2}, {"cde", 3}}, w[] = {{b, 1}, {b + 1, 4}};
    int dest = open("copy", O_CREAT|O_RDWR, 0600);
    CHECK(dest >= 0 && !unlink("copy"));
    CHECK(pwritev(fd,v,2,0) == 5 && preadv(fd,w,2,0) == 5 && !memcmp(b,"abcde",5));
    CHECK(!syscall(223,fd,0,0,3) && syscall(223,fd,0,0,6) < 0 && errno == EINVAL);
    off_t offset = 1;
    CHECK(syscall(71,dest,fd,&offset,8) == 4 && offset == 5 && !lseek(fd,0,SEEK_CUR));
    CHECK(syscall(71,dest,fd,NULL,2) == 2 && lseek(fd,0,SEEK_CUR) == 2);
    CHECK(pread(dest,b,6,0) == 6 && !memcmp(b,"bcdeab",6) && !close(dest));
    CHECK(!lseek(fd,0,SEEK_SET));
    CHECK(writev(fd, v, 2) == 5 && pwrite(fd, "x", 1, 2) == 1);
    CHECK(lseek(fd, 0, SEEK_CUR) == 5 && pread(fd, b, 5, 0) == 5 && !memcmp(b, "abxde", 5));
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && readv(fd, w, 2) == 5 && !memcmp(b, "abxde", 5));
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    pid_t pid = fork();
    if (!pid)
        _exit(read(fd, b, 2) != 2 || memcmp(b, "ab", 2) || close(fd) || chdir("/"));
    int status, bytes;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && !status);
    CHECK(ioctl(fd, FIONREAD, &bytes) == 0 && bytes == 3 && read(fd, b, 1) == 1 && *b == 'x');
    CHECK(!ftruncate(fd, 2) && !truncate("file", 8193));
    CHECK(pread(fd, b, 4, 1) == 4 && !memcmp(b, "b\0\0\0", 4));
    CHECK(!fchmod(fd, 0600) && !fchown(fd, 12, 34));
    CHECK(!fstat(fd, &st) && st.st_uid == 12 && st.st_gid == 34 && (st.st_mode & 0777) == 0600);
    CHECK(!fchmodat(dir, "file", 0700, 0) && !fchownat(dir, "file", 42, -1, 0));
    struct timespec times[] = {{20, 30}, {40, 50}};
    CHECK(!utimensat(dir, "file", times, 0));
    CHECK(!fstatat(dir, "file", &st, 0) && st.st_uid == 42 && st.st_gid == 34 &&
          st.st_atim.tv_sec == 20 && st.st_mtim.tv_nsec == 50);
    unsigned long sx[32];
    CHECK(!syscall(SYS_statx, dir, "file", 0, 0x7ff, sx) && sx[4] == st.st_ino &&
          sx[5] == 8193);
    CHECK(!syscall(SYS_faccessat, dir, "file", X_OK) &&
          !syscall(SYS_faccessat2, dir, "file", R_OK, 0));
    CHECK(!linkat(dir, "file", dir, "hard", 0) && !fstat(fd, &st) && st.st_nlink == 2);
    CHECK(!symlinkat("../d/hard", dir, "sym"));
    CHECK(readlinkat(dir, "sym", b, sizeof b) == 9 && !memcmp(b, "../d/hard", 9));
    CHECK(!stat("sym", &st) && st.st_size == 8193 && !lstat("sym", &st) && S_ISLNK(st.st_mode));
    CHECK(open("sym", O_NOFOLLOW) < 0 && errno == ELOOP);
    CHECK(syscall(SYS_renameat2, dir, "file", dir, "hard", 1) < 0 && errno == EEXIST);
    CHECK(!syscall(SYS_renameat2, dir, "file", dir, "other", 0));
    DIR *stream = opendir(".");
    CHECK(stream);
    int count = 0;
    while (readdir(stream))
        count++;
    CHECK(count == 5 && !closedir(stream));
    int victim = open("victim", O_CREAT | O_RDWR, 0600);
    CHECK(victim >= 0 && write(victim, "old", 3) == 3);
    CHECK(!rename("other", "victim") && !fstat(victim, &st) && st.st_nlink == 0);
    CHECK(pread(victim, b, 3, 0) == 3 && !memcmp(b, "old", 3) && !close(victim));
    int append = open("victim", O_APPEND | O_WRONLY);
    CHECK(append >= 0 && write(append, "!", 1) == 1 && !close(append));
    CHECK(pread(fd, b, 1, 8193) == 1 && *b == '!');
    CHECK(!unlink("sym") && !unlink("victim") && !unlinkat(dir, "hard", 0));
    CHECK(!fstat(fd, &st) && !st.st_nlink && pread(fd, b, 2, 0) == 2 && !memcmp(b, "ab", 2));
    CHECK(!fsync(fd) && !close(fd));
    sync();
    CHECK(!chdir("../../../..") && getcwd(b, sizeof b) && !strcmp(b, "/"));
    CHECK(!close(dir) && !rmdir("/tmp/d"));
    long baseline = syscall(10000);
    for (int i = 0; i < 32; i++) {
        CHECK(!mkdir("/tmp/a", 0755));
        fd = open("/tmp/a/b", O_RDWR | O_CREAT, 0644);
        CHECK(fd >= 0 && pwrite(fd, "!", 1, 65536) == 1);
        CHECK(!unlink("/tmp/a/b") && !rmdir("/tmp/a") && !close(fd));
        CHECK(syscall(10000) == baseline);
    }
    puts("vfs ok");
}
