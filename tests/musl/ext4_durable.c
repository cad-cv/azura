// The host kills this guest at random while writers dirty the cache. After
// each boot every record acknowledged by fsync must be on disk, and data
// written before a sync must survive whole. tests/disk.py passes the last
// acknowledged record in /last. A final boot without a kill verifies only.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGES 48
static unsigned page[1024];

static void fill(unsigned record, unsigned index)
{
    for (unsigned i = 0; i < 1024; i++)
        page[i] = record * 2654435761u + index * 40503u + i;
}

// Every record overwrites the log in place, which is not atomic. The kill
// can leave words of the next two records, but never of an older one.
static void verify(unsigned last)
{
    static unsigned got[1024];
    int fd = open("/mnt/log", O_RDONLY);
    assert(fd >= 0);
    for (unsigned i = 0; i < PAGES; i++) {
        assert(pread(fd, got, 4096, i * 4096) == 4096);
        bool good[1024] = {0};
        for (unsigned r = last; r <= last + 2; r++) {
            fill(r, i);
            for (unsigned j = 0; j < 1024; j++)
                good[j] |= got[j] == page[j];
        }
        for (unsigned j = 0; j < 1024; j++)
            assert(good[j]);
    }
    assert(!close(fd));
    // New files are never rewritten, so acknowledged ones must be whole.
    for (unsigned r = last > 60 ? last - 60 : 1; r <= last; r++) {
        char name[32];
        snprintf(name, sizeof name, "/mnt/f%u", r % 64);
        struct stat st;
        fd = open(name, O_RDONLY);
        assert(fd >= 0 && !fstat(fd, &st) && st.st_size == 3 * 4096 + 100);
        for (unsigned i = 0; i < 4; i++) {
            size_t n = i < 3 ? 4096 : 100;
            fill(r, i < 3 ? 1000 + i : 1002);
            assert(read(fd, got, 4096) == (ssize_t)n && !memcmp(got, page, n));
        }
        assert(!close(fd));
    }
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    char text[16] = {0};
    unsigned last = 0;
    int fd = open("/mnt/last", O_RDONLY);
    if (fd >= 0) {
        assert(read(fd, text, sizeof text - 1) > 0 && !close(fd));
        last = atoi(text);
        verify(last);
        printf("verified %u\n", last);
        fflush(stdout);
    }
    unsigned kills = 0;
    fd = open("/mnt/kills", O_CREAT | O_RDWR, 0600);
    assert(fd >= 0 && read(fd, &kills, 4) >= 0);
    if (kills == 3) {
        assert(!close(fd) && !umount("/mnt") && !rmdir("/mnt"));
        return 0;
    }
    kills++;
    assert(pwrite(fd, &kills, 4, 0) == 4 && !fsync(fd) && !close(fd));

    // Unrelated dirty data keeps write-back busy during every fsync.
    pid_t noise = fork();
    assert(noise >= 0);
    if (!noise) {
        static char junk[65536];
        int out = open("/mnt/noise", O_CREAT | O_RDWR, 0600);
        assert(out >= 0);
        for (unsigned i = 0;; i++)
            assert(pwrite(out, junk, sizeof junk, (i % 640) * sizeof junk) == sizeof junk);
    }
    int log = open("/mnt/log", O_CREAT | O_RDWR, 0600);
    assert(log >= 0);
    for (unsigned r = last + 1, done = 1;; r++, done++) {
        // Small steps redirty pages whose previous version is still in flight.
        for (unsigned i = 0; i < PAGES; i++) {
            fill(r, i);
            assert(pwrite(log, page, 4096, i * 4096) == 4096);
        }
        char name[32];
        snprintf(name, sizeof name, "/mnt/f%u", r % 64);
        assert(!unlink(name) || errno == ENOENT);
        int f = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        assert(f >= 0);
        for (unsigned i = 0; i < 3; i++) {
            fill(r, 1000 + i);
            assert(write(f, page, 4096) == 4096);
        }
        assert(write(f, page, 100) == 100 && !close(f));
        assert(!fsync(log));
        if (done >= 20) {
            printf("synced %u \n", r);
            fflush(stdout);
        }
    }
}
