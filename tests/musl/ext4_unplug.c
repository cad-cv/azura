// The disk fails for good in the middle of commits, see unplug() in
// tests/journal.py. Every waiting call has to end with an error, and the volume
// can still be unmounted.
#include "cred.h"
#include <sys/mman.h>
#include <sys/wait.h>

static char data[1 << 16];

static int refused(void) { return errno == EIO || errno == EROFS; }

// Each kind waits for the journal in its own way.
static void work(int id, int started)
{
    char name[32], other[32];
    snprintf(name, sizeof name, "/mnt/file%d", id);
    snprintf(other, sizeof other, "/mnt/other%d", id);
    int fd = open(name, O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, sizeof data));
    char *p = mmap(NULL, sizeof data, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(p != MAP_FAILED);
    for (unsigned i = 0;; i++) {
        int bad = 0;
        switch (id) {
        case 0: // overwrites and fsync
            bad = pwrite(fd, data, sizeof data, 0) < 0 || fsync(fd);
            break;
        case 1: // fills the log until it has to be emptied
            bad = pwrite(fd, data, sizeof data, i % 64 * (1L << 24)) < 0 || (i % 64 == 63 && ftruncate(fd, sizeof data));
            break;
        case 2: // names only
            bad = rename(i & 1 ? other : name, i & 1 ? name : other);
            break;
        case 3: // mapped stores
            p[i % sizeof data] = i;
            bad = msync(p, sizeof data, MS_SYNC);
        }
        if (bad) {
            CHECK(refused());
            _exit(0);
        }
        if (i == 3)
            CHECK(write(started, "x", 1) == 1);
    }
}

int main(void)
{
    int ready[2], status;
    CHECK(!pipe(ready) && !mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int idle = open("/mnt/idle", O_CREAT | O_RDWR, 0600), fd = open("/mnt/marker", O_CREAT | O_RDWR, 0600);
    CHECK(idle >= 0 && fd >= 0);
    for (int i = 0; i < 4; i++)
        if (!fork())
            work(i, ready[1]);
    for (int i = 0; i < 4; i++)
        CHECK(read(ready[0], data, 1) == 1);
    alarm(30);
    CHECK(write(fd, "UNPLUG NOW", 10) == 10 || refused());
    DENY(fsync(fd), EIO);
    for (int i = 0; i < 4; i++)
        CHECK(wait(&status) > 0 && !status);
    DENY(fsync(idle), EIO); // and it does not become a success later
    DENY(fsync(idle), EIO);
    CHECK(open("/mnt/new", O_CREAT | O_RDWR, 0600) < 0 && refused());
    CHECK(!close(fd) && !close(idle) && !umount("/mnt"));
    CHECK(mount("/dev/vda", "/mnt", "ext4", 0, NULL) < 0 && !rmdir("/mnt"));
    puts("unplug ok");
    return 0;
}
