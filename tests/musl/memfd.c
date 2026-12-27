// memfd_create, its seals, and execveat of a sealed copy of this program.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { dprintf(2, "memfd line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)
#define FAILS(x, e) CHECK((x) == -1 && errno == (e))
#define ALL (F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE)

// fallocate of a memory file: fill, keep the size, punch, and the seals.
static void reserve(int fd)
{
    struct stat st;
    char b[12288];
    CHECK(fd >= 0 && pwrite(fd, "head", 4, 0) == 4);
    CHECK(!fallocate(fd, 0, 0, 1228800) && !fstat(fd, &st) && st.st_size == 1228800);
    CHECK(pread(fd, b, 8, 0) == 8 && !memcmp(b, "head\0\0\0", 8));
    CHECK(!fallocate(fd, FALLOC_FL_KEEP_SIZE, 1228800, 4096) && !fstat(fd, &st) && st.st_size == 1228800);
    CHECK(!fallocate(fd, 0, 100, 100) && !fstat(fd, &st) && st.st_size == 1228800); // never shrinks
    char *p = mmap(NULL, sizeof b, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED);
    memset(p, 'x', sizeof b);
    CHECK(!fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4000, 5000));
    for (int i = 0; i < (int)sizeof b; i++)
        CHECK(p[i] == (i >= 4000 && i < 9000 ? 0 : 'x'));
    CHECK(!fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 10, 20) && p[9] == 'x' && !p[10] && !p[29] && p[30] == 'x');
    p[5000] = 'y'; // the hole fills again
    CHECK(pread(fd, b, 1, 5000) == 1 && *b == 'y' && !munmap(p, sizeof b));
    CHECK(!ftruncate(fd, 5000) && !fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 4999, 1 << 20));
    CHECK(pread(fd, b, sizeof b, 0) == 5000 && !b[4999] && b[3999] == 'x');
    FAILS(fallocate(fd, 0x10, 0, 4096), EOPNOTSUPP);
    FAILS(fallocate(fd, 0, 0, 0), EINVAL);
    FAILS(fallocate(fd, 0, -1, 1), EINVAL);
    FAILS(fallocate(fd, 0, 0x7ffffffffffff000, 8192), EFBIG);
}

int main(int argc, char **argv)
{
    char b[64] = {0};
    struct stat st;
    if (argc > 1 && !strcmp(argv[1], "again")) {
        int self = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
        CHECK(self >= 0 && fcntl(self, F_GET_SEALS) == ALL && !fstat(self, &st) && !st.st_nlink);
        CHECK(readlink("/proc/self/exe", b, sizeof b) > 0 && !strcmp(b, "/memfd:copy (deleted)"));
        FAILS(fcntl(0, F_GET_SEALS), EINVAL);
        return 0;
    }
    int fd = memfd_create("copy", MFD_CLOEXEC | MFD_ALLOW_SEALING), self = open("/bin/memfd", O_RDONLY);
    CHECK(fd >= 0 && self >= 0 && !fstat(self, &st));
    while (sendfile(fd, self, NULL, 1 << 20) > 0) {
    }
    CHECK(lseek(fd, 0, SEEK_CUR) == st.st_size && !fcntl(fd, F_GET_SEALS));
    char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED && p[1] == 'E');
    FAILS(fcntl(fd, F_ADD_SEALS, ALL), EBUSY);
    CHECK(!munmap(p, 4096) && !fcntl(fd, F_ADD_SEALS, F_SEAL_GROW));
    FAILS(write(fd, "x", 1), EPERM);
    FAILS(ftruncate(fd, st.st_size + 1), EPERM);
    CHECK(pwrite(fd, p = "\177", 1, 0) == 1 && !fcntl(fd, F_ADD_SEALS, ALL));
    FAILS(pwrite(fd, "x", 1, 0), EPERM);
    FAILS(ftruncate(fd, 1), EPERM);
    FAILS(fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL), EPERM);
    CHECK(mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM);
    int plain = memfd_create("plain", 0);
    CHECK(fcntl(plain, F_GET_SEALS) == F_SEAL_SEAL && !ftruncate(plain, 10000) && !close(plain));
    FAILS(memfd_create("x", 0x100), EINVAL);
    reserve(plain = memfd_create("plain", MFD_ALLOW_SEALING));
    CHECK(!fcntl(plain, F_ADD_SEALS, F_SEAL_GROW) && !fallocate(plain, 0, 0, 5000));
    FAILS(fallocate(plain, 0, 0, 5001), EPERM);
    CHECK(!fcntl(plain, F_ADD_SEALS, F_SEAL_WRITE));
    FAILS(fallocate(plain, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 1), EPERM);
    CHECK(!close(plain));
    reserve(plain = open("/tmp/reserve", O_RDWR | O_CREAT | O_TRUNC, 0600));
    CHECK(!close(plain) && !unlink("/tmp/reserve"));
    char *args[] = {"memfd", "again", NULL}, *env[] = {NULL};
    FAILS(syscall(SYS_execveat, fd, "", args, env, 0), ENOENT);
    FAILS(syscall(SYS_execveat, 99, "", args, env, AT_EMPTY_PATH), EBADF);
    pid_t c = fork();
    if (!c) {
        fexecve(fd, args, env);
        _exit(9);
    }
    int status;
    CHECK(waitpid(c, &status, 0) == c && !status);
    int bin = open("/bin", O_RDONLY | O_DIRECTORY);
    char *hello[] = {"hello", NULL};
    if (!(c = fork())) {
        syscall(SYS_execveat, bin, "hello", hello, env, 0);
        _exit(9);
    }
    CHECK(waitpid(c, &status, 0) == c && !status);
    puts("memfd ok");
}
