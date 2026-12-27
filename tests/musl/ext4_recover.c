// Workload for the journal recovery tests, driven by tests/journal.py. It runs
// the operations in /mnt/script and reports each completed sync, while other
// processes change unrelated files. With "check" on the kernel command line it
// only mounts the volume, which replays the log, and unmounts it again.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define CHECK(x)                                                                    \
    do {                                                                            \
        if (!(x)) {                                                                 \
            printf("ext4_recover.c line %d op %u errno %d\n", __LINE__, op, errno); \
            exit(1);                                                                \
        }                                                                           \
    } while (0)
#define HELD 8
static unsigned op;
static unsigned buffer[1 << 18]; // 1 MiB

// Every sector names the operation that wrote it and its place in the file.
static void fill(unsigned first, unsigned count)
{
    for (unsigned i = 0; i < count * 128; i += 2) {
        buffer[i] = op;
        buffer[i + 1] = first + i / 128;
    }
}

static void noise(void)
{
    static char junk[20000];
    for (unsigned i = 0;; i++) {
        char name[32], other[32];
        snprintf(name, sizeof name, "/mnt/noise/%u", i % 40);
        snprintf(other, sizeof other, "/mnt/noise/x%u", i % 7);
        int fd = open(name, O_CREAT | O_RDWR, 0600);
        CHECK(fd >= 0 && pwrite(fd, junk, sizeof junk, i % 13 * 30000) == sizeof junk);
        if (i % 5 == 0) {
            int *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            CHECK(p != MAP_FAILED);
            p[i % 1024] = i;
            CHECK(!munmap(p, 4096));
        }
        // Attributes move between the inode and a block that comes and goes.
        CHECK(!fsetxattr(fd, "user.size", junk, i * 37 % 3000, 0) && (i % 4 || !fremovexattr(fd, "user.size")));
        CHECK(!close(fd));
        if (i % 3 == 0)
            CHECK(!rename(name, other));
        if (i % 11 == 0)
            CHECK(!unlink(other) || errno == ENOENT);
        usleep(1000);
    }
}

// Small files that come and go under a share of the kernel lock.
static void churn(int id)
{
    static char junk[9000];
    char dir[32], name[48];
    snprintf(dir, sizeof dir, "/mnt/noise/churn%d", id);
    CHECK(!mkdir(dir, 0700));
    for (unsigned i = 0;; i++) {
        snprintf(name, sizeof name, "%s/%u", dir, i % 12);
        CHECK(!unlink(name) || errno == ENOENT);
        int fd = open(name, O_CREAT | O_EXCL | O_WRONLY | (i % 2 ? O_APPEND : 0), 0600);
        size_t size = i * 1237 % sizeof junk + 1, half = size / 2;
        CHECK(fd >= 0 && write(fd, junk, half) == (ssize_t)half &&
              write(fd, junk, size - half) == (ssize_t)(size - half));
        CHECK(!close(fd));
        if (i % 4 == 0)
            CHECK(!unlink(name));
        if (i % 8 == 0)
            usleep(1000);
    }
}

static void run(char kind, const char *a, const char *b)
{
    static int held[HELD];
    static unsigned holds;
    int fd;
    switch (kind) {
    case 'w': { // path first,count in sectors
        unsigned first, count;
        CHECK(sscanf(b, "%u,%u", &first, &count) == 2);
        fill(first, count);
        CHECK((fd = open(a, O_WRONLY)) >= 0);
        CHECK(pwrite(fd, buffer, count * 512, first * 512L) == (ssize_t)count * 512);
        CHECK(!close(fd));
        return;
    }
    case 'v': { // the same through a mapping, often into a hole, then saved
        unsigned first, count;
        CHECK(sscanf(b, "%u,%u", &first, &count) == 2 && (fd = open(a, O_RDWR)) >= 0);
        fill(first, count);
        size_t skip = first * 512L % 4096, len = skip + count * 512;
        char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, first * 512L - skip);
        CHECK(p != MAP_FAILED);
        memcpy(p + skip, buffer, count * 512);
        if (op % 2)
            CHECK(!munmap(p, len) && !fsync(fd));
        else
            CHECK(!msync(p, len, MS_SYNC) && !munmap(p, len));
        CHECK(!close(fd));
        break;
    }
    case 'c': CHECK((fd = open(a, O_CREAT | O_EXCL | O_WRONLY, 0644)) >= 0 && !close(fd)); return;
    case 't': CHECK(!truncate(a, atol(b) * 512)); return;
    case 'r': CHECK(!rename(a, b)); return;
    case 'x': CHECK(!syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2)); return;
    case 'h':
    case 'z': { // punch or zero, path first,count
        unsigned first, count;
        CHECK(sscanf(b, "%u,%u", &first, &count) == 2 && (fd = open(a, O_RDWR)) >= 0);
        CHECK(!fallocate(fd, kind == 'h' ? 3 : 0x11, first * 512L, count * 512L) && !close(fd));
        return;
    }
    case 'l': CHECK(!link(a, b)); return;
    case 'y': CHECK(!symlink(b, a)); return;
    case 'u': CHECK(!unlink(a)); return;
    case 'm': CHECK(!mkdir(a, 0755)); return;
    case 'd': CHECK(!rmdir(a)); return;
    case 'p': CHECK(!chmod(a, strtol(b, NULL, 8))); return;
    case 'o': // stays open, so a crash leaves a deleted inode behind
        if (holds >= HELD)
            CHECK(!close(held[holds % HELD]));
        CHECK((held[holds++ % HELD] = open(a, O_RDWR)) >= 0 && !unlink(a));
        return;
    case 's': sync(); break;
    case 'f': CHECK((fd = open(a, O_RDONLY)) >= 0 && !fsync(fd) && !close(fd)); break;
    default: CHECK(!"known operation");
    }
    printf("synced %u \n", op);
    fflush(stdout);
}

int main(void)
{
    static char line[2048];
    FILE *f = fopen("/proc/cmdline", "r");
    CHECK(f);
    bool check = fgets(line, sizeof line, f) && strstr(line, "check");
    CHECK(!fclose(f) && !mkdir("/mnt", 0755));
    CHECK(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    if (!check) {
        CHECK((f = fopen("/mnt/script", "r")) && !chdir("/mnt/t"));
        pid_t pid[3];
        for (int i = 0; i < 3; i++) {
            CHECK((pid[i] = fork()) >= 0);
            if (!pid[i])
                i ? churn(i) : noise();
        }
        for (op = 1; fgets(line, sizeof line, f); op++) {
            static char a[1024], b[1024];
            char kind;
            *a = *b = 0;
            CHECK(sscanf(line, " %c %1023s %1023s", &kind, a, b) >= 1);
            run(kind, a, b);
        }
        CHECK(!fclose(f));
        for (int i = 0; i < 3; i++)
            CHECK(!kill(pid[i], SIGKILL) && waitpid(pid[i], NULL, 0) == pid[i]);
        for (int fd = 3; fd < 32; fd++)
            close(fd);
        printf("script done\n");
        CHECK(!chdir("/"));
    }
    CHECK(!umount("/mnt") && !rmdir("/mnt"));
    return 0;
}
