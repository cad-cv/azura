// Programs on ext4 run from shared cache pages. Writers must not reach a
// running image, its data must not reach the file and unlink must keep it.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PROG "/tmp/mnt/prog"
// Large enough to span whole shared pages in both segments.
static const unsigned char text[5 * 4096] = {[0 ... 5 * 4096 - 1] = 0x5a};
static unsigned char data[5 * 4096] = {[0 ... 5 * 4096 - 1] = 0xa5};
static unsigned char buf[4096];

static void intact(void)
{
    for (size_t i = 0; i < sizeof text; i++)
        assert(((volatile const unsigned char *)text)[i] == 0x5a);
}

// Runs from the disk: dirty the data, report, wait, check again.
static int child(void)
{
    intact();
    for (size_t i = 0; i < sizeof data; i++) {
        assert(data[i] == 0xa5);
        data[i] = i;
    }
    assert(write(1, "r", 1) == 1);
    char c;
    assert(read(0, &c, 1) == 1);
    intact();
    for (size_t i = 0; i < sizeof data; i++)
        assert(data[i] == (unsigned char)i);
    return 0;
}

static int in[2], out[2];

static void start(void)
{
    pid_t pid = fork();
    if (!pid) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        execl(PROG, "prog", "child", (char *)0);
        _exit(2);
    }
    char c;
    assert(pid > 0 && read(out[0], &c, 1) == 1 && c == 'r');
}

// Instances share the pipe, so any one of them may take the byte and end.
static void finish(void)
{
    int status;
    assert(write(in[1], "x", 1) == 1);
    assert(wait(&status) > 0 && !status);
}

static void install(void)
{
    int src = open("/proc/self/exe", O_RDONLY), dst = open(PROG, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    assert(src >= 0 && dst >= 0);
    ssize_t n;
    while ((n = read(src, buf, sizeof buf)) > 0)
        assert(write(dst, buf, n) == n);
    assert(!n && !close(src) && !close(dst));
}

// The file still equals the binary this test runs from.
static void unchanged(void)
{
    static unsigned char other[4096];
    int a = open("/proc/self/exe", O_RDONLY), b = open(PROG, O_RDONLY);
    assert(a >= 0 && b >= 0);
    ssize_t n;
    while ((n = read(a, buf, sizeof buf)) > 0)
        assert(read(b, other, sizeof other) == n && !memcmp(buf, other, n));
    assert(!n && !read(b, other, 1) && !close(a) && !close(b));
}

static void scribble(int fd, size_t bytes)
{
    memset(buf, 0xee, sizeof buf);
    assert(!lseek(fd, 0, SEEK_SET));
    for (size_t i = 0; i < bytes; i += sizeof buf)
        assert(write(fd, buf, sizeof buf) == sizeof buf);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "child"))
        return child();
    struct stat st;
    mkdir("/tmp/mnt", 0755);
    assert(!mount("/dev/vda", "/tmp/mnt", "ext4", 0, NULL));
    assert(!pipe(in) && !pipe(out));
    install();

    // Two instances share the file but not their data.
    start();
    start();
    assert(open(PROG, O_WRONLY) == -1 && errno == ETXTBSY);
    assert(open(PROG, O_RDWR) == -1 && errno == ETXTBSY);
    assert(open(PROG, O_RDONLY | O_TRUNC) == -1 && errno == ETXTBSY);
    assert(truncate(PROG, 0) == -1 && errno == ETXTBSY);
    unchanged();
    finish();
    assert(open(PROG, O_WRONLY) == -1 && errno == ETXTBSY);
    finish();
    unchanged();

    // An open writer forces a private copy that later writes cannot reach.
    int fd = open(PROG, O_RDWR);
    assert(fd >= 0 && !fstat(fd, &st));
    start();
    scribble(fd, st.st_size);
    assert(!ftruncate(fd, 0) && !close(fd));
    finish();

    // The blocks of an unlinked running program must not be reused.
    install();
    start();
    assert(!unlink(PROG));
    fd = open("/tmp/mnt/filler", O_RDWR | O_CREAT, 0644);
    assert(fd >= 0);
    scribble(fd, 8 << 20);
    assert(!fsync(fd) && !close(fd));
    finish();
    assert(!unlink("/tmp/mnt/filler") && !close(in[0]) && !close(in[1]) && !close(out[0]) && !close(out[1]));
    assert(!umount("/tmp/mnt") && !rmdir("/tmp/mnt"));
    return 0;
}
