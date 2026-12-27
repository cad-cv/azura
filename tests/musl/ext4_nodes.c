// FIFOs, sockets and device nodes on ext4. They work like those on tmpfs and
// keep their type, numbers and owner across a remount.
#include "cred.h"
#include <sys/socket.h>
#include <sys/sysmacros.h>
#include <sys/un.h>

static const struct sockaddr_un name = {.sun_family = AF_UNIX, .sun_path = "/mnt/dir/sock"};

static void check(const char *path, mode_t mode, dev_t dev)
{
    struct stat st;
    CHECK(!lstat(path, &st) && st.st_mode == mode && st.st_rdev == dev && !st.st_size && !st.st_blocks);
}

static void fifo(void)
{
    char c = 0;
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        int fd = open("/mnt/fifo", O_WRONLY);
        _exit(fd < 0 || write(fd, "f", 1) != 1);
    }
    int fd = open("/mnt/fifo", O_RDONLY), status;
    CHECK(fd >= 0 && read(fd, &c, 1) == 1 && c == 'f' && !read(fd, &c, 1) && !close(fd));
    CHECK(waitpid(pid, &status, 0) == pid && !status);
}

static void user(void)
{
    CHECK(!chdir("/mnt/open"));
    DENY(mknod("null", S_IFCHR | 0666, makedev(1, 3)), EPERM);
    CHECK(!mknod("pipe", S_IFIFO | 0600, 0) && !mknod("plain", 0640, 0));
}

int main(void)
{
    char buf[8] = "xxxxxxx";
    struct stat st;
    umask(0);
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    CHECK(!chmod("/mnt", 0755) && !mkdir("/mnt/dir", 0755) && !mkdir("/mnt/open", 0777));
    CHECK(!mknod("/mnt/fifo", S_IFIFO | 0640, 0));
    CHECK(!mknod("/mnt/zero", S_IFCHR | 0666, makedev(1, 5)));
    CHECK(!mknod("/mnt/null", S_IFCHR | 0666, makedev(1, 3)));
    CHECK(!mknod("/mnt/large", S_IFBLK | 0600, makedev(259, 70000)));
    DENY(mknod("/mnt/zero", S_IFCHR | 0666, 0), EEXIST);
    DENY(mknod("/mnt/bad", S_IFDIR | 0777, 0), EPERM);
    CHECK(!as_user(1000, 1000, NULL, 0, user));
    int s = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(s >= 0 && c >= 0 && !bind(s, (void *)&name, sizeof name) && !listen(s, 1));
    CHECK(!connect(c, (void *)&name, sizeof name) && !close(c));
    DENY(bind(socket(AF_UNIX, SOCK_STREAM, 0), (void *)&name, sizeof name), EADDRINUSE);
    CHECK(!close(4) && !close(s)); // the descriptor of the refused socket
    fifo();
    CHECK(!rename("/mnt/fifo", "/mnt/dir/fifo") && !link("/mnt/dir/fifo", "/mnt/fifo"));
    CHECK(!mknod("/mnt/gone", S_IFIFO | 0600, 0) && !unlink("/mnt/gone"));
    CHECK(!umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    check("/mnt/fifo", S_IFIFO | 0640, 0);
    check("/mnt/dir/sock", S_IFSOCK | 0777, 0);
    check("/mnt/zero", S_IFCHR | 0666, makedev(1, 5));
    check("/mnt/large", S_IFBLK | 0600, makedev(259, 70000));
    CHECK(!stat("/dev/null", &st) && st.st_rdev == makedev(1, 3));
    CHECK(!stat("/mnt/open/pipe", &st) && st.st_uid == 1000 && S_ISFIFO(st.st_mode));
    CHECK(!stat("/mnt/open/plain", &st) && st.st_uid == 1000 && st.st_mode == (S_IFREG | 0640));
    fifo();
    int fd = open("/mnt/zero", O_RDWR);
    CHECK(fd >= 0 && read(fd, buf, 8) == 8 && !buf[0] && !buf[7] && !close(fd));
    fd = open("/mnt/null", O_RDWR);
    CHECK(fd >= 0 && write(fd, buf, 8) == 8 && !read(fd, buf, 8) && !close(fd));
    DENY(open("/mnt/large", O_RDONLY), ENXIO);
    DENY(open("/mnt/dir/sock", O_RDONLY), ENXIO);
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    DENY(connect(c, (void *)&name, sizeof name), ECONNREFUSED);
    CHECK(!close(c) && !truncate("/mnt/open/plain", 100));
    CHECK(!mount(NULL, "/mnt", NULL, MS_REMOUNT | MS_RDONLY, NULL));
    fifo(); // only the names are read-only
    DENY(mknod("/mnt/more", S_IFIFO | 0600, 0), EROFS);
    CHECK(!umount("/mnt") && !rmdir("/mnt"));
    puts("nodes ok");
    return 0;
}
