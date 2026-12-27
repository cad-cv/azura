// Filesystem stream listener and parallel clients. With server or client
// arguments the same binary runs the two background console jobs.
#include "unix.h"

static struct sockaddr_un path = PATH_ADDR;

static int server(int backlog)
{
    int fd = endpoint(SOCK_STREAM);
    assert(!bind(fd, SA(path), sizeof path) && !listen(fd, backlog));
    return fd;
}

static void serve(int fd)
{
    char c;
    int peer = accept(fd, NULL, NULL);
    assert(peer >= 0 && read(peer, &c, 1) == 1 && c == 'x');
    assert(write(peer, "y", 1) == 1);
    close(peer);
}

static int connect_one(void)
{
    int fd = endpoint(SOCK_STREAM);
    assert(!connect(fd, SA(path), sizeof path));
    return fd;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "client")) {
        echo(connect_one());
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "server")) {
        int fd = server(1);
        assert(creat("/tmp/listening", 0600) >= 0);
        serve(fd);
        return 0;
    }
    struct stat st;
    int fd = server(1), other = endpoint(SOCK_STREAM);
    assert(!stat(path.sun_path, &st) && S_ISSOCK(st.st_mode));
    FAIL(bind(other, SA(path), sizeof path), EADDRINUSE);
    FAIL(open(path.sun_path, O_RDONLY), ENXIO);
    int client = connect_one();
    FAIL(connect(other, SA(path), sizeof path), ECONNREFUSED);
    struct sockaddr_un n = {0};
    socklen_t len = sizeof n;
    int peer = accept(fd, SA(n), &len);
    assert(peer >= 0 && len == 2 && n.sun_family == AF_UNIX);
    len = sizeof n;
    assert(!getsockname(peer, SA(n), &len) && len == 3 + strlen(path.sun_path));
    assert(!strcmp(path.sun_path, n.sun_path));
    memset(&n, 0, sizeof n);
    len = 4;
    assert(!getpeername(client, SA(n), &len) && len == 3 + strlen(path.sun_path));
    assert(!strcmp(n.sun_path, "/t"));
    assert(!unlink(path.sun_path));
    FAIL(connect(other, SA(path), sizeof path), ENOENT);
    assert(write(peer, "z", 1) == 1 && read(client, &n, 1) == 1);
    close(peer);
    close(client);
    close(fd);
    close(creat(path.sun_path, 0600));
    FAIL(connect(other, SA(path), sizeof path), ECONNREFUSED);
    assert(!unlink(path.sun_path));
    close(other);

    fd = server(32);
    for (int i = 0; i < 64; i++) {
        client = connect_one();
        assert(write(client, "x", 1) == 1);
        serve(fd);
        char c;
        assert(read(client, &c, 1) == 1 && c == 'y');
        close(client);
    }
    for (int i = 0; i < 32; i++) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            close(fd);
            echo(connect_one());
            _exit(0);
        }
    }
    for (int i = 0; i < 32; i++)
        serve(fd);
    for (int i = 0; i < 32; i++)
        reap(-1);
    client = connect_one();
    close(fd);
    FAIL(read(client, &n, 1), ECONNRESET);
    close(client);
    other = endpoint(SOCK_STREAM);
    FAIL(connect(other, SA(path), sizeof path), ECONNREFUSED);
    FAIL(bind(other, SA(path), sizeof path), EADDRINUSE);
    assert(!unlink(path.sun_path));
    close(other);
    puts("sockpath ok");
}
