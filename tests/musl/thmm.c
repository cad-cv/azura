// Race three queued syscalls against changes to the same user page.
// main verifies the old wait cannot consume data or touch a replacement.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#define PAGE 4096
#define FLAGS (MAP_ANONYMOUS | MAP_PRIVATE)
enum { UNMAP, PROTECT, MOVE, FIXED, READONLY, CONTROL };
enum { READER, POLLER, FUTEX, N };
static struct buffers {
    int word;
    struct pollfd poll;
    char byte;
} *buf;
static int fd[2][2], mode;
static atomic_int tid[N], round_no, done;

static void *worker(void *arg)
{
    long i = (long)arg;
    sigset_t mask, after;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    tid[i] = syscall(SYS_gettid);
    for (int round = 1;; round++) {
        while (round_no < round)
            sched_yield();
        if (round_no != round)
            return NULL;
        long rc;
        if (i == READER && mode == READONLY) {
            char first;
            struct iovec v[] = {{&first, 1}, {&buf->byte, 1}};
            rc = readv(fd[0][0], v, 2);
        } else if (i == READER)
            rc = read(fd[0][0], &buf->byte, 1);
        else if (i == POLLER)
            rc = ppoll(&buf->poll, 1, NULL, &mask);
        else
            rc = syscall(SYS_futex, &buf->word, mode == UNMAP ? 0 : 128, 0, NULL);
        if (mode == CONTROL || (mode == READONLY && i == FUTEX))
            assert(rc == (i != FUTEX));
        else
            assert(rc == -1 && errno == EFAULT);
        if (i == POLLER) {
            assert(!pthread_sigmask(SIG_BLOCK, NULL, &after));
            assert(!sigismember(&after, SIGUSR1));
        }
        done++;
    }
}

static void drain(int i)
{
    char ch;
    assert(read(fd[i][0], &ch, 1) == 1 && ch == 'x');
}

static void cycle(int change)
{
    mode = change;
    if (mode == UNMAP)
        assert(mmap(buf, PAGE, 3, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == buf);
    buf->word = 0;
    buf->poll = (struct pollfd){fd[1][0], POLLIN, 0};
    buf->byte = 'a';
    done = 0;
    round_no++;
    for (int i = 0; i < N; i++)
        while (!tid[i] || syscall(10001, tid[i]) != 1)
            sched_yield();

    struct buffers *moved = NULL;
    if (mode == CONTROL) {
        // A failed move and changes on an adjacent page must not cancel.
        assert(mremap(buf, PAGE, 2*PAGE, 0) == MAP_FAILED && errno == ENOMEM);
        assert(!mprotect((char *)buf + PAGE, PAGE, PROT_NONE));
        assert(!mprotect((char *)buf + PAGE, PAGE, 3));
    } else if (mode == READONLY) {
        // Revoke copyout while keeping the futex word readable.
        assert(!mprotect(buf, PAGE, PROT_READ));
    } else {
        if (mode == PROTECT) {
            assert(!mprotect(buf, PAGE, PROT_NONE));
            assert(!mprotect(buf, PAGE, 3));
        } else {
            if (mode == MOVE) {
                moved = mremap(buf, PAGE, 2*PAGE, MREMAP_MAYMOVE);
                assert(moved != MAP_FAILED && moved != buf);
            } else if (mode == UNMAP)
                assert(!munmap(buf, PAGE));
            assert(mmap(buf, PAGE, 3, FLAGS | MAP_FIXED, -1, 0) == buf);
        }
        buf->byte = 'b';
        buf->poll = (struct pollfd){fd[1][0], POLLIN, 123};
        buf->word = 42;
    }
    int wake = mode == UNMAP ? 1 : 129;
    assert(syscall(SYS_futex, &buf->word, wake, 1) == (mode == CONTROL || mode == READONLY));
    for (int i = 0; i < 2; i++)
        assert(write(fd[i][1], "x", 1) == 1);
    while (done != N)
        sched_yield();
    if (mode == CONTROL)
        assert(buf->byte == 'x' && buf->poll.revents == POLLIN);
    else if (mode == READONLY) {
        assert(buf->byte == 'a' && !buf->poll.revents);
        assert(!mprotect(buf, PAGE, 3));
        drain(0);
    } else {
        assert(buf->byte == 'b' && buf->poll.revents == 123 && buf->word == 42);
        drain(0);
    }
    drain(1);
    if (moved) {
        assert(moved->byte == 'a' && !moved->poll.revents && !moved->word);
        assert(!munmap(moved, 2*PAGE));
    }
}

// A writev that filled the pipe before sleeping must report the prefix.
static char full[65536];
static void *partial(void *arg)
{
    struct iovec v[] = {{full, sizeof full}, {&buf->byte, 1}};
    tid[0] = syscall(SYS_gettid);
    assert(writev(fd[0][1], v, 2) == sizeof full);
    return arg;
}

int main(void)
{
    assert(!pipe(fd[0]) && !pipe(fd[1]));
    long base = syscall(10000);
    buf = mmap(NULL, 2*PAGE, 3, FLAGS, -1, 0);
    assert(buf != MAP_FAILED);
    assert(mmap(buf, PAGE, 3, FLAGS | MAP_FIXED, -1, 0) == buf);
    pthread_t threads[N];
    for (long i = 0; i < N; i++)
        assert(!pthread_create(threads+i, NULL, worker, (void *)i));
    cycle(CONTROL);
    long pages = syscall(10000);
    for (int i = 0; i < 1000; i++) {
        cycle(UNMAP);
        cycle(PROTECT);
        cycle(MOVE);
        cycle(FIXED);
        cycle(READONLY);
        assert(syscall(10000) == pages);
    }
    cycle(CONTROL);
    round_no += 2;
    for (int i = 0; i < N; i++)
        assert(!pthread_join(threads[i], NULL));
    tid[0] = 0;
    assert(!pthread_create(threads, NULL, partial, NULL));
    while (!tid[0] || syscall(10001, tid[0]) != 1)
        sched_yield();
    assert(!mprotect(buf, PAGE, PROT_NONE));
    assert(!pthread_join(threads[0], NULL));
    assert(read(fd[0][0], full, sizeof full) == sizeof full);
    assert(!munmap(buf, 2*PAGE));
    assert(syscall(10000) == base);
    puts("thmm ok");
}
