// Exercise independent BSD and POSIX locks across fork, dup and exit.
// Parent synchronizes with the contender before releasing each lock.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

static void handler(int sig) { (void)sig; }

int main(void)
{
    int fd = open("/tmp/locks", O_RDWR | O_CREAT, 0600);
    int other = open("/tmp/locks", O_RDWR);
    int alias = dup(fd), p[2];
    assert(fd >= 0 && other >= 0 && alias >= 0 && !pipe(p));
    int independent = open("/tmp/locks", O_RDWR);
    assert(independent >= 0 && !unlink("/tmp/locks"));
    assert(!flock(independent, LOCK_SH));
    assert(!flock(fd, LOCK_SH));
    assert(flock(other, LOCK_EX | LOCK_NB) == -1 && errno == EAGAIN);
    assert(!close(independent) && !flock(alias, LOCK_UN));
    assert(!flock(fd, LOCK_EX));
    struct flock l = {.l_type = F_WRLCK, .l_len = 100};
    assert(!fcntl(fd, F_SETLK, &l));
    l = (struct flock){.l_type = F_UNLCK, .l_start = 20, .l_len = 10};
    assert(!fcntl(fd, F_SETLK, &l));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(!close(fd) && !close(alias));
        assert(flock(other, LOCK_SH | LOCK_NB) == -1 && errno == EAGAIN);
        for (int i = 0; i < 3; i++) {
            l = (struct flock){.l_type = F_RDLCK, .l_start = i * 20, .l_len = 1};
            assert(!fcntl(other, F_GETLK, &l));
            if (i == 1)
                assert(l.l_type == F_UNLCK);
            else {
                assert(l.l_type == F_WRLCK && l.l_pid == getppid());
                assert(l.l_start == (i ? 30 : 0) && l.l_len == (i ? 70 : 20));
            }
        }
        l = (struct flock){.l_type = F_WRLCK};
        assert(fcntl(other, F_SETLK, &l) == -1 && errno == EAGAIN);
        struct sigaction sa = {.sa_handler = handler};
        assert(!sigaction(SIGALRM, &sa, NULL));
        ualarm(50000, 0);
        assert(flock(other, LOCK_EX) == -1 && errno == EINTR);
        assert(write(p[1], "a", 1) == 1);
        assert(!flock(other, LOCK_EX));
        assert(write(p[1], "b", 1) == 1);
        assert(!fcntl(other, F_SETLKW, &l));
        _exit(0);
    }
    char c;
    assert(!close(p[1]));
    assert(read(p[0], &c, 1) == 1 && c == 'a');
    usleep(50000);
    assert(!flock(alias, LOCK_UN));
    assert(read(p[0], &c, 1) == 1 && c == 'b');
    usleep(50000);
    int independent2 = dup(other);
    assert(independent2 >= 0 && !close(other));
    int status;
    assert(waitpid(pid, &status, 0) == pid && !status);
    assert(flock(fd, LOCK_SH | LOCK_NB) == -1 && errno == EAGAIN);
    assert(!close(independent2));
    assert(!flock(fd, LOCK_SH | LOCK_NB));
    l = (struct flock){.l_type = F_WRLCK};
    assert(!fcntl(fd, F_SETLK, &l));
    puts("locks ok");
}
