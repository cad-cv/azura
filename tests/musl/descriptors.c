// Exercise per-description flags, nonblocking atomicity, vector faults,
// table exhaustion, EOF and page recovery through the Linux arm64 ABI.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <signal.h>
#include <sys/mman.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#define FAIL(call, code) assert((call) == -1 && errno == (code))
static char data[65536];

static void errors(void)
{
    int p[2], n;
    FAIL(pipe2(p, O_APPEND), EINVAL);
    FAIL(syscall(SYS_pipe2, 1, 0), EFAULT);
    assert(!pipe2(p, O_CLOEXEC | O_NONBLOCK));
    int r = p[0], w = p[1];
    struct stat st;
    assert(r == 3 && w == 4 && !fstat(r, &st) && S_ISFIFO(st.st_mode));
    FAIL(lseek(w, 0, SEEK_SET), ESPIPE);
    FAIL(read(w, data, 1), EBADF);
    FAIL(write(r, data, 1), EBADF);
    assert(fcntl(w, F_GETPIPE_SZ) == sizeof data);
    assert(fcntl(r, F_GETFD) == FD_CLOEXEC && fcntl(w, F_GETFD) == FD_CLOEXEC);
    int d = dup(r);
    assert(d == 5 && !fcntl(d, F_GETFD));
    assert(!fcntl(d, F_SETFL, O_APPEND) && fcntl(r, F_GETFL) == O_APPEND);
    assert(!fcntl(r, F_SETFL, O_NONBLOCK) && fcntl(d, F_GETFL) == O_NONBLOCK);
    assert(!fcntl(w, F_SETFD, 0) && !fcntl(w, F_GETFD));
    FAIL(syscall(SYS_dup3, d, d, 0), EINVAL);
    FAIL(syscall(SYS_dup3, d, 10, O_APPEND), EINVAL);
    FAIL(dup3(d, 1024, 0), EBADF);
    FAIL(dup(1024), EBADF);
    FAIL(fcntl(r, F_DUPFD, 1024), EINVAL);
    assert(fcntl(w, F_DUPFD_CLOEXEC, 9) == 9 && fcntl(9, F_GETFD) == FD_CLOEXEC);
    assert(fcntl(w, F_DUPFD, 9) == 10 && fcntl(w, F_DUPFD, 7) == 7);
    assert(!close(9) && !close(10) && !close(7));
    assert(!read(r, NULL, 0) && !write(w, NULL, 0));
    FAIL(read(r, data, 1), EAGAIN);
    FAIL(syscall(SYS_write, w, 1, 1), EFAULT);
    assert(write(w, "abc", 3) == 3);
    FAIL(syscall(SYS_read, r, 1, 1), EFAULT);
    assert(!ioctl(r, FIONREAD, &n) && n == 3);
    assert(read(r, data, 10) == 3 && !memcmp(data, "abc", 3));
    struct iovec v[] = {{data, 4096}, {(void *)1, 4096}};
    assert(writev(w, v, 2) == 4096 && readv(r, v, 2) == 4096);
    assert(write(w, data, 8192) == 8192 && readv(r, v, 2) == 4096);
    assert(read(r, data, sizeof data) == 4096);
    void *pages = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(pages != MAP_FAILED && !munmap((char *)pages + 4096, 4096));
    assert(write(w, pages, 8192) == 4096);
    assert(write(w, data, 4096) == 4096);
    assert(read(r, pages, 8192) == 4096 && read(r, data, 8192) == 4096);
    assert(!munmap(pages, 4096));
    struct iovec split[] = {{"ab", 2}, {"cd", 2}};
    assert(write(w, data, sizeof data - 3) == sizeof data - 3);
    FAIL(writev(w, split, 2), EAGAIN);
    FAIL(write(w, data, 4096), EAGAIN);
    assert(!ioctl(w, FIONREAD, &n) && n == sizeof data - 3);
    assert(write(w, data, 3) == 3);
    FAIL(write(w, data, 1), EAGAIN);
    assert(read(d, data, sizeof data) == sizeof data);
    assert(writev(w, split, 2) == 4);
    struct iovec out[] = {{data, 1}, {data + 1, 10}};
    assert(readv(r, out, 2) == 4 && !memcmp(data, "abcd", 4));
    assert(!close(r) && write(w, data, 1) == 1 && !close(d));
    int pid = fork(), status;
    assert(pid >= 0);
    if (!pid) {
        write(w, data, 1);
        _exit(99);
    }
    assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGPIPE);
    signal(SIGPIPE, SIG_IGN);
    FAIL(write(w, data, 1), EPIPE);
    assert(!write(w, NULL, 0) && !close(w));
}

int main(void)
{
    long base = syscall(10000);
    errors();
    int p[2];
    for (int i = 0; i < 1000; i++) {
        assert(!pipe(p) && p[0] == 3 && p[1] == 4);
        assert(!close(p[0]) && !close(p[1]));
    }
    assert(syscall(10000) == base);
    for (int i = 3; i < 1023; i++)
        assert(dup(0) == i);
    FAIL(pipe(p), EMFILE);
    assert(dup(0) == 1023);
    FAIL(dup(0), EMFILE);
    FAIL(fcntl(0, F_DUPFD, 3), EMFILE);
    for (int i = 3; i < 1024; i++)
        assert(!close(i));
    assert(syscall(10000) == base);
    puts("descriptors ok");
}
