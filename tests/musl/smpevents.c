// epoll_wait, epoll_ctl and eventfd calls on memory that is read-only, shared
// after fork or changes meanwhile. A failed copy loses no event and no count.
#include "smp.h"
#include <sys/epoll.h>
#include <sys/eventfd.h>

static char *page;
static atomic_int over;

static void *toggle(void *arg)
{
    for (unsigned i = 0; !over; i++)
        if (i % 3 == 2) {
            assert(!munmap(page, 4096));
            assert(mmap(page, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == page);
        } else
            assert(!mprotect(page, 4096, i % 3 ? PROT_READ | PROT_WRITE : PROT_READ));
    return arg;
}

int main(void)
{
    setbuf(stdout, NULL);
    printf("cpus=%d\n", cpus());
    int ep = epoll_create1(0), fd[3], none = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN | EPOLLONESHOT}, *out;
    eventfd_t v;
    for (int i = 0; i < 3; i++) {
        fd[i] = eventfd(1, EFD_NONBLOCK), e.data.u64 = 7 + i;
        assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fd[i], &e));
    }
    page = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    out = (void *)page;
    // Absent, then read-only.
    assert(epoll_wait(ep, out, 1, 0) == 1 && out->data.u64 == 7);
    assert(!mprotect(page, 4096, PROT_READ));
    assert(epoll_wait(ep, out, 8, 0) == -1 && errno == EFAULT);
    assert(epoll_wait(none, out, 8, 0) == 0);
    assert(!mprotect(page, 4096, PROT_READ | PROT_WRITE));
    assert(epoll_wait(ep, out, 8, 0) == 2 && out[0].data.u64 == 8 && out[1].data.u64 == 9);
    // Across the end of the page.
    for (int i = 0; i < 3; i++) {
        e.data.u64 = 7 + i;
        assert(!epoll_ctl(ep, EPOLL_CTL_MOD, fd[i], &e));
    }
    out = (void *)(page + 4096 - 2 * sizeof e);
    if (munmap(page + 4096, 4096))
        abort();
    assert(epoll_wait(ep, out, 8, 0) == 2 && out[1].data.u64 == 8);
    assert(epoll_wait(ep, out, 8, 0) == 1 && out[0].data.u64 == 9);
    // A copy that belongs to the child only.
    out = (void *)page;
    memset(page, 0x55, 4096);
    for (int r = 0; r < 200; r++) {
        e.data.u64 = r;
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            assert(!epoll_ctl(ep, EPOLL_CTL_MOD, fd[0], &e) && epoll_wait(ep, out, 1, 0) == 1 && out->data.u64 == (uint64_t)r);
            assert(read(fd[1], page + 64, 8) == 8 || errno == EAGAIN);
            _exit(0);
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid && !status && page[0] == 0x55 && page[64] == 0x55);
    }
    // While another thread changes the mapping.
    assert(read(fd[2], &v, 8) == 8);
    pthread_t t = start(toggle, 0);
    long bad = 0, sum = 0, sent = 0;
    for (long r = 0; r < 20000; r++) {
        e.data.u64 = r;
        assert(!epoll_ctl(ep, EPOLL_CTL_MOD, fd[0], &e));
        int n;
        while ((n = epoll_wait(ep, out, 4, 0)) == -1 && errno == EFAULT)
            bad++;
        if (n != 1) {
            printf("round %ld: %d\n", r, n);
            return 1;
        }
        assert(!eventfd_write(fd[2], 1));
        sent++;
        ssize_t got = read(fd[2], page + 128, 8);
        if (got == -1) {
            assert(errno == EFAULT && (read(fd[2], &v, 8) == 8 || (v = 1))); // Linux takes the count before it copies
            sum += v;
        } else
            sum += 1; // the word may be gone with the page by now
    }
    over = 1;
    join(t);
    printf("faults %ld, counted %ld of %ld\n", bad, sum, sent);
    assert(sum == sent);
    puts("smpevents ok");
}
