// Synchronize with real queue membership before opening the peer or
// killing a blocked child. Verify wait status, endpoint and page cleanup.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static const char path[] = "/tmp/fifo";
static char data[65536];

static void queued(int pid)
{
    for (int i = 0; i < 100; i++) {
        if (syscall(10001, pid) == 1)
            return;
        usleep(1000);
    }
    assert(0);
}

static void rendezvous(int child)
{
    int pid = fork();
    assert(pid >= 0);
    if (pid)
        queued(pid);
    int mode = pid ? !child : child;
    int fd = open(path, mode);
    assert(fd >= 0);
    if (mode)
        assert(write(fd, "!", 1) == 1);
    else {
        assert(read(fd, data, 2) == 1 && *data == '!');
        assert(!read(fd, data, 1));
    }
    assert(!close(fd));
    if (!pid)
        _exit(0);
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
}

static void teardown(int mode)
{
    long base = syscall(10000);
    int p[2], status;
    assert(!pipe(p));
    if (mode == 1)
        assert(write(p[1], data, sizeof data) == sizeof data);
    int pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(!close(p[mode == 1 ? 0 : 1]));
        if (!mode)
            read(p[0], data, 1);
        if (mode == 1)
            write(p[1], data, 1);
        if (mode == 2) {
            struct pollfd f = {p[0], POLLIN, 0};
            ppoll(&f, 1, NULL, NULL);
        }
        if (mode == 3)
            open(path, O_RDONLY);
        _exit(99);
    }
    assert(!close(p[mode == 1 ? 1 : 0]));
    queued(pid);
    assert(!kill(pid, SIGSEGV));
    assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    if (mode == 1) {
        assert(read(p[0], data, sizeof data) == sizeof data && !read(p[0], data, 1));
        assert(!close(p[0]));
    } else {
        assert(write(p[1], data, 1) < 0 && errno == EPIPE);
        assert(!close(p[1]));
    }
    assert(syscall(10000) == base);
}

int main(void)
{
    long base = syscall(10000);
    assert(!mkfifo(path, 0600));
    struct stat st;
    assert(!stat(path, &st) && S_ISFIFO(st.st_mode));
    assert(open(path, O_WRONLY | O_NONBLOCK) < 0 && errno == ENXIO);
    int r = open(path, O_RDONLY | O_NONBLOCK);
    assert(r >= 0 && !read(r, data, 1));
    struct pollfd f = {r, POLLIN, 0};
    assert(!poll(&f, 1, 0));
    int w = open(path, O_WRONLY | O_NONBLOCK);
    assert(w >= 0 && read(r, data, 1) < 0 && errno == EAGAIN);
    assert(!close(w) && poll(&f, 1, 0) == 1 && f.revents == POLLHUP && !close(r));
    int rw = open(path, O_RDWR);
    assert(rw >= 0 && write(rw, "x", 1) == 1 && read(rw, data, 1) == 1 && !close(rw));
    rendezvous(O_RDONLY);
    rendezvous(O_WRONLY);
    for (int i = 0; i < 4; i++)
        teardown(i);
    assert(!unlink(path) && syscall(10000) == base);
    puts("rendezvous ok");
}
