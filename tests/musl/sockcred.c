// Peer identities are sampled at connection, message credentials at send.
// Exercise automatic binding, explicit credentials and stored options.
#include "unix.h"

static void verify(struct ucred u, pid_t pid)
{
    assert(u.pid == pid && u.uid == getuid() && u.gid == getgid());
}
static void peer(int fd, pid_t pid)
{
    struct ucred u;
    socklen_t len = sizeof u;
    assert(!getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &u, &len) && len == sizeof u);
    verify(u, pid);
}
static int option(int fd, int name)
{
    int val;
    socklen_t len = sizeof val;
    assert(!getsockopt(fd, SOL_SOCKET, name, &val, &len) && len == sizeof val);
    return val;
}
static void set(int fd, int name, int val)
{
    assert(!setsockopt(fd, SOL_SOCKET, name, &val, sizeof val));
}

int main(void)
{
    int s = endpoint(SOCK_STREAM);
    struct sockaddr_un a = ABSTRACT;
    assert(!bind(s, SA(a), 6) && !listen(s, 2));
    set(s, SO_PASSCRED, 1);
    set(s, SO_REUSEADDR, 1);
    set(s, SO_SNDBUF, 8192);
    set(s, SO_RCVBUF, 16384);
    assert(option(s, SO_PASSCRED) && option(s, SO_REUSEADDR));
    assert(option(s, SO_SNDBUF) == 16384 && option(s, SO_RCVBUF) == 32768);
    assert(option(s, SO_TYPE) == SOCK_STREAM && option(s, SO_ACCEPTCONN));
    assert(!option(s, SO_ERROR));
    struct linger l = {1, 4};
    assert(!setsockopt(s, SOL_SOCKET, SO_LINGER, &l, sizeof l));
    FAIL(setsockopt(s, SOL_SOCKET, 999, &l, sizeof l), ENOPROTOOPT);
    union {
        struct cmsghdr c;
        char data[CMSG_SPACE(sizeof(struct ucred))];
    } u = {0};
    char b = 'x';
    struct iovec v = {&b, 1};
    struct msghdr h = {
        .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.data, .msg_controllen = sizeof u};
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(s);
        int c = endpoint(SOCK_STREAM);
        set(c, SO_PASSCRED, 1);
        assert(!connect(c, SA(a), 6));
        peer(c, getppid());
        struct cmsghdr *m = CMSG_FIRSTHDR(&h);
        m->cmsg_level = SOL_SOCKET;
        m->cmsg_type = SCM_CREDENTIALS;
        m->cmsg_len = CMSG_LEN(sizeof(struct ucred));
        struct ucred me = {getppid(), getuid(), getgid()};
        memcpy(CMSG_DATA(m), &me, sizeof me);
        // Only CAP_SYS_ADMIN may name another process.
        unsigned header[2] = {0x20080522, 0}, caps[6];
        assert(!syscall(90, header, caps));
        caps[0] &= ~(1u << 21);
        assert(!syscall(91, header, caps));
        FAIL(sendmsg(c, &h, 0), EPERM);
        me.pid = getpid();
        memcpy(CMSG_DATA(m), &me, sizeof me);
        assert(sendmsg(c, &h, 0) == 1 && write(c, "y", 1) == 1);
        _exit(0);
    }
    socklen_t len = sizeof a;
    int p = accept(s, SA(a), &len);
    assert(p >= 0 && len == 8 && !a.sun_path[0]);
    peer(p, child);
    for (int i = 0; i < 2; i++) {
        h.msg_controllen = sizeof u;
        struct sockaddr_un src;
        h.msg_name = &src;
        h.msg_namelen = sizeof src;
        assert(recvmsg(p, &h, 0) == 1 && b == 'x' + i);
        assert(h.msg_namelen == len && !memcmp(&src, &a, len));
        struct cmsghdr *m = CMSG_FIRSTHDR(&h);
        assert(m && m->cmsg_level == SOL_SOCKET && m->cmsg_type == SCM_CREDENTIALS);
        struct ucred got;
        memcpy(&got, CMSG_DATA(m), sizeof got);
        verify(got, child);
    }
    reap(child);
    close(s);
    close(p);
    int sv[2];
    pair(SOCK_STREAM, sv);
    peer(sv[0], getpid());
    close(sv[0]);
    close(sv[1]);
    puts("sockcred ok");
}
