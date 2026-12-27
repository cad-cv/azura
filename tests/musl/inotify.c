// inotify: names, cookies, self events, masks, coalescing, overflow, limits
// and polling, in ROOT (/tmp or ext4). Expectations match Linux.
#include "unix.h"
#include <poll.h>
#include <stdbool.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/syscall.h>

#ifdef __x86_64__
_Static_assert(SYS_inotify_init1 == 294 && SYS_inotify_add_watch == 254 &&
               SYS_inotify_rm_watch == 255, "ABI");
#else
_Static_assert(SYS_inotify_init1 == 26 && SYS_inotify_add_watch == 27 &&
               SYS_inotify_rm_watch == 28, "ABI");
#endif
#ifndef ROOT
#define ROOT "/tmp"
#define MAIN main
#endif
static int in;
static uint32_t cookie;
static char pending[65536] __attribute__((aligned(8)));
static int have, at;

static struct inotify_event *next(void)
{
    if (at == have) {
        have = read(in, pending, sizeof pending);
        at = 0;
        if (have < 0) {
            assert(errno == EAGAIN);
            have = 0;
            return NULL;
        }
    }
    struct inotify_event *e = (void *)(pending + at);
    assert(e->len % 16 == 0);
    at += sizeof *e + e->len;
    return e;
}

static void want(int line, int wd, uint32_t mask, const char *name)
{
    struct inotify_event *e = next();
    if (!e || e->wd != wd || e->mask != mask || strcmp(e->len ? e->name : "", name)) {
        printf("line %d want %d %x '%s' got %d %x '%s'\n", line, wd, mask, name, e ? e->wd : 0,
               e ? e->mask : 0, e && e->len ? e->name : "");
        abort();
    }
    cookie = e->cookie;
}
#define WANT(wd, mask, name) want(__LINE__, wd, mask, name)
#define NONE() want_none(__LINE__)

static void want_none(int line)
{
    struct inotify_event *e = next();
    if (e) {
        printf("line %d extra %d %x '%s'\n", line, e->wd, e->mask, e->len ? e->name : "");
        abort();
    }
}

static void put(const char *path, const char *text, int flags)
{
    int fd = open(path, O_WRONLY | flags, 0644);
    assert(fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !close(fd));
}

static void directory(void)
{
    char b[8];
    assert(!mkdir("d", 0755) && !mkdir("e", 0755));
    int d = inotify_add_watch(in, "d", IN_ALL_EVENTS), e = inotify_add_watch(in, "e", IN_ALL_EVENTS);
    assert(d > 0 && e == d + 1 && inotify_add_watch(in, "d", IN_ALL_EVENTS) == d);
    put("d/file", "hello", O_CREAT);
    WANT(d, IN_CREATE, "file");
    WANT(d, IN_OPEN, "file");
    WANT(d, IN_MODIFY, "file");
    WANT(d, IN_CLOSE_WRITE, "file");
    int fd = open("d/file", O_RDONLY);
    assert(read(fd, b, 8) == 5 && read(fd, b, 8) == 0 && !close(fd));
    WANT(d, IN_OPEN, "file");
    WANT(d, IN_ACCESS, "file");
    WANT(d, IN_CLOSE_NOWRITE, "file");
    assert(!chmod("d/file", 0600) && !truncate("d/file", 2));
    WANT(d, IN_ATTRIB, "file");
    WANT(d, IN_MODIFY, "file");
    fd = open("d/file", O_WRONLY | O_TRUNC);
    WANT(d, IN_OPEN, "file");
    WANT(d, IN_MODIFY, "file");
    close(fd);
    WANT(d, IN_CLOSE_WRITE, "file");
    assert(!mkdir("d/sub", 0755) && !symlink("x", "d/link"));
    if (mkfifo("d/fifo", 0600)) // not on every filesystem of the guest
        put("d/fifo", "", O_CREAT | O_EXCL);
    WANT(d, IN_CREATE | IN_ISDIR, "sub");
    WANT(d, IN_CREATE, "link");
    WANT(d, IN_CREATE, "fifo");
    while (at < have) // events of the substitute
        next();
    assert(!link("d/file", "e/hard"));
    WANT(e, IN_CREATE, "hard");
    // Renames pair up through the cookie.
    assert(!rename("d/file", "e/moved"));
    WANT(d, IN_MOVED_FROM, "file");
    uint32_t first = cookie;
    WANT(e, IN_MOVED_TO, "moved");
    assert(first && first == cookie);
    assert(!rename("d/sub", "d/sub2"));
    WANT(d, IN_MOVED_FROM | IN_ISDIR, "sub");
    assert(cookie != first);
    WANT(d, IN_MOVED_TO | IN_ISDIR, "sub2");
    assert(!unlink("e/moved") && !unlink("e/hard") && !rmdir("d/sub2"));
    WANT(e, IN_DELETE, "moved");
    WANT(e, IN_DELETE, "hard");
    WANT(d, IN_DELETE | IN_ISDIR, "sub2");
    assert(!unlink("d/link") && !unlink("d/fifo"));
    WANT(d, IN_DELETE, "link");
    WANT(d, IN_DELETE, "fifo");
    // The directory itself.
    assert(!chmod("d", 0700));
    WANT(d, IN_ATTRIB | IN_ISDIR, "");
    assert(!rename("d", "d2") && !rmdir("d2"));
    WANT(d, IN_MOVE_SELF, "");
    WANT(d, IN_DELETE_SELF, "");
    WANT(d, IN_IGNORED, "");
    assert(!inotify_rm_watch(in, e));
    WANT(e, IN_IGNORED, "");
    FAIL(inotify_rm_watch(in, e), EINVAL);
    assert(!rmdir("e"));
    NONE();
}

static void file(void)
{
    put("f", "one", O_CREAT);
    int w = inotify_add_watch(in, "f", IN_ALL_EVENTS), fd = open("f", O_WRONLY | O_APPEND);
    WANT(w, IN_OPEN, "");
    // Identical neighbours merge.
    for (int i = 0; i < 10; i++)
        assert(write(fd, "x", 1) == 1);
    WANT(w, IN_MODIFY, "");
    NONE();
    // Deletion shows as a changed link count until the last user is gone.
    assert(!unlink("f"));
    WANT(w, IN_ATTRIB, "");
    NONE();
    close(fd);
    WANT(w, IN_CLOSE_WRITE, "");
    WANT(w, IN_DELETE_SELF, "");
    WANT(w, IN_IGNORED, "");
    NONE();
    // Replacement by rename ends the watch on the old file.
    put("f", "old", O_CREAT);
    put("g", "new", O_CREAT);
    w = inotify_add_watch(in, "f", IN_ALL_EVENTS);
    assert(!rename("g", "f"));
    WANT(w, IN_ATTRIB, "");
    WANT(w, IN_DELETE_SELF, "");
    WANT(w, IN_IGNORED, "");
    // Vectors and positional calls count too.
    w = inotify_add_watch(in, "f", IN_ACCESS | IN_MODIFY);
    fd = open("f", O_RDWR);
    char b[4];
    struct iovec v = {b, 2};
    assert(pread(fd, b, 2, 0) == 2 && pwritev(fd, &v, 1, 0) == 2 && readv(fd, &v, 1) == 2);
    WANT(w, IN_ACCESS, "");
    WANT(w, IN_MODIFY, "");
    WANT(w, IN_ACCESS, "");
    close(fd);
    assert(!unlink("f"));
    WANT(w, IN_IGNORED, "");
    NONE();
}

static void masks(void)
{
    put("m", "", O_CREAT);
    assert(!symlink("m", "s"));
    FAIL(inotify_add_watch(in, "m", 0), EINVAL);
    FAIL(inotify_add_watch(in, "m", IN_MODIFY | IN_ONLYDIR), ENOTDIR);
    FAIL(inotify_add_watch(in, "absent", IN_MODIFY), ENOENT);
    FAIL(inotify_add_watch(0, "m", IN_MODIFY), EINVAL);
    FAIL(inotify_add_watch(-1, "m", IN_MODIFY), EBADF);
    FAIL(inotify_add_watch(in, (void *)1, IN_MODIFY), EFAULT);
    FAIL(inotify_init1(1), EINVAL);
    int w = inotify_add_watch(in, "m", IN_OPEN);
    FAIL(inotify_add_watch(in, "m", IN_OPEN | IN_MASK_CREATE), EEXIST);
    FAIL(inotify_add_watch(in, "m", IN_OPEN | IN_MASK_CREATE | IN_MASK_ADD), EINVAL);
    assert(inotify_add_watch(in, "s", IN_MODIFY | IN_MASK_ADD) == w);
    int link = inotify_add_watch(in, "s", IN_ALL_EVENTS | IN_DONT_FOLLOW);
    assert(link != w);
    put("m", "x", 0);
    WANT(w, IN_OPEN, "");
    WANT(w, IN_MODIFY, "");
    NONE();
    assert(inotify_add_watch(in, "m", IN_CLOSE_WRITE | IN_ONESHOT) == w);
    put("m", "x", 0);
    put("m", "x", 0);
    WANT(w, IN_CLOSE_WRITE, "");
    WANT(w, IN_IGNORED, "");
    NONE();
    assert(!inotify_rm_watch(in, link) && !unlink("s") && !unlink("m"));
    WANT(link, IN_IGNORED, "");
    // Children that were unlinked while open.
    assert(!mkdir("u", 0755));
    for (int i = 0; i < 2; i++) {
        w = inotify_add_watch(in, "u", IN_MODIFY | (i ? IN_EXCL_UNLINK : 0));
        int fd = open("u/a", O_CREAT | O_WRONLY, 0600);
        assert(!unlink("u/a") && write(fd, "x", 1) == 1);
        close(fd);
        if (!i)
            WANT(w, IN_MODIFY, "a");
        NONE();
    }
    assert(!rmdir("u"));
    WANT(w, IN_IGNORED, "");
}

static void waiting(void)
{
    char small[sizeof(struct inotify_event) + 15], big[4096];
    int fd = inotify_init(), ep = epoll_create1(0), bytes;
    assert(!mkdir("w", 0755) && inotify_add_watch(fd, "w", IN_CREATE | IN_DELETE) == 1);
    struct pollfd p = {fd, POLLIN, 0};
    struct epoll_event e = {.events = EPOLLIN | EPOLLET};
    assert(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e) && !poll(&p, 1, 0) && !epoll_wait(ep, &e, 1, 0));
    pid_t pid = fork();
    if (!pid) {
        usleep(30000);
        put("w/a", "", O_CREAT);
        usleep(30000);
        _exit(unlink("w/a"));
    }
    assert(epoll_wait(ep, &e, 1, 5000) == 1 && !epoll_wait(ep, &e, 1, 0));
    assert(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
    assert(!ioctl(fd, FIONREAD, &bytes) && bytes == 32);
    FAIL(read(fd, small, sizeof small), EINVAL);
    FAIL(write(fd, small, 1), EBADF);
    assert(read(fd, big, sizeof big) == 32);
    // Sleep in read itself.
    assert(read(fd, big, sizeof big) == 32 && ((struct inotify_event *)big)->mask == IN_DELETE);
    reap(pid);
    // Only whole records that fit are returned.
    put("w/b", "", O_CREAT);
    put("w/a-name-longer-than-sixteen", "", O_CREAT);
    assert(read(fd, big, 70) == 32 && read(fd, big, 70) == 48);
    put("w/c", "", O_CREAT);
    FAIL(read(fd, (void *)8, 64), EFAULT);
    assert(!unlink("w/c") && !unlink("w/b") && !unlink("w/a-name-longer-than-sixteen") && !rmdir("w"));
    char path[64], name[64] = {0};
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    assert(readlink(path, name, sizeof name) > 0 && !strcmp(name, "anon_inode:inotify"));
    struct stat st;
    assert(!fstat(fd, &st) && (st.st_mode & 0777) == 0600);
    close(fd);
    close(ep);
}

static void overflow(void)
{
    int fd = inotify_init1(IN_NONBLOCK), n, total = 0, lost = 0;
    put("o", "", O_CREAT);
    int w = inotify_add_watch(fd, "o", IN_ACCESS | IN_MODIFY), file = open("o", O_RDWR);
    char c = 0;
    for (int i = 0; i < 10000; i++)
        assert(pwrite(file, &c, 1, 0) == 1 && pread(file, &c, 1, 0) == 1);
    while ((n = read(fd, pending, sizeof pending)) > 0)
        for (int i = 0; i < n; total++) {
            struct inotify_event *e = (void *)(pending + i);
            i += sizeof *e + e->len;
            if (e->mask == IN_Q_OVERFLOW) {
                assert(e->wd == -1 && i == n);
                lost++;
            } else
                assert(e->wd == w && !lost);
        }
    assert(lost == 1 && total == 16384 + 1);
    // The queue works again afterwards.
    assert(pwrite(file, &c, 1, 0) == 1 && read(fd, pending, sizeof pending) == 16);
    close(file);
    unlink("o");
    close(fd);
}

int MAIN(void)
{
    alarm(28);
    assert(!chdir(ROOT));
    assert(!mkdir("inotify-test", 0755) && !chdir("inotify-test"));
    umask(022);
    in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    assert(in >= 0 && fcntl(in, F_GETFD) == FD_CLOEXEC);
    directory();
    file();
    masks();
    waiting();
    overflow();
    // Closing an instance with live watches and queued events.
    assert(inotify_add_watch(in, ".", IN_ALL_EVENTS) > 0);
    put("last", "", O_CREAT);
    close(in);
    assert(!unlink("last") && !chdir("..") && !rmdir("inotify-test"));
    puts("inotify ok");
    return 0;
}
