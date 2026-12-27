// Create, write, read and unlink small files from more processes than CPUs:
// each on its own names, all on the same few names, through one description and
// with O_APPEND. Checks contents, counts, and that all space comes back. On
// ext4 the disk checker looks at the volume afterwards.
#include "smp.h"
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>

#define NAMES 3
struct record { unsigned who, turn, check; char pad[52]; };
static struct { atomic_int made, gone; atomic_long torn; } *all;
static char base[32];
static int workers, rounds, common, single;

static unsigned draw(unsigned *seed) { return *seed = *seed * 1103515245 + 12345, *seed >> 8; }

static void fill(unsigned char *p, size_t n, unsigned key)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (key + i / 8) * 167 + i;
}

static void verify(int f, size_t size, unsigned key)
{
    static unsigned char want[40000], got[40001];
    struct stat st;
    assert(!fstat(f, &st) && (size_t)st.st_size == size && st.st_nlink <= 1);
    fill(want, size, key);
    assert(pread(f, got, sizeof got, 0) == (ssize_t)size && !memcmp(want, got, size));
}

// A file of its own, in its directory or among the others.
static void own(int id, unsigned turn, unsigned *seed)
{
    static unsigned char data[40000];
    char path[80];
    if (turn % 2)
        sprintf(path, "%s/own%d/f%u", base, id, turn % 5);
    else
        sprintf(path, "%s/all/w%d-%u", base, id, turn % 7);
    int flags = O_CREAT | O_EXCL | O_RDWR | (turn % 3 ? 0 : O_APPEND);
    int f = open(path, flags, 0600);
    assert(f >= 0);
    size_t size = 0, want = draw(seed) % (turn % 11 ? 9000 : 40000);
    unsigned key = id * 1000003 + turn;
    fill(data, want, key);
    while (size < want) {
        size_t part = draw(seed) % 7000 + 1;
        part = part > want - size ? want - size : part;
        assert(write(f, data + size, part) == (ssize_t)part);
        size += part;
    }
    verify(f, size, key);
    if (size && !(flags & O_APPEND)) { // again over the old data and beyond it
        size_t from = draw(seed) % size, part = draw(seed) % 5000 + 1;
        part = part > sizeof data - from ? sizeof data - from : part;
        size = from + part > size ? from + part : size;
        fill(data, size, key);
        assert(pwrite(f, data + from, part, from) == (ssize_t)part);
        verify(f, size, key);
    }
    assert(open(path, O_CREAT | O_EXCL | O_RDWR, 0600) == -1 && errno == EEXIST);
    int g = open(path, O_RDONLY);
    assert(g >= 0 && write(g, data, 1) == -1 && errno == EBADF);
    if (turn % 4)
        assert(!close(f) && !close(g) && !unlink(path));
    else { // still in use without a name
        assert(!unlink(path) && !close(f));
        verify(g, size, key);
        assert(!close(g));
    }
    assert(open(path, O_RDWR) == -1 && errno == ENOENT);
}

// Everybody makes and removes the same names. Each one was made as often as it
// was removed, and whoever has it open finds whole writes in it.
static void rival(int id, unsigned turn)
{
    char path[80];
    unsigned char page[6000];
    sprintf(path, "%s/all/common%u", base, turn % NAMES);
    int f = open(path, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (f >= 0)
        all->made++;
    else {
        assert(errno == EEXIST);
        f = open(path, O_RDWR);
        assert(f >= 0 || errno == ENOENT);
    }
    if (f >= 0) {
        memset(page, id + 1, sizeof page);
        assert(pwrite(f, page, sizeof page, 0) == sizeof page);
        for (int i = 0; i < 3; i++) {
            assert(pread(f, page, sizeof page, 0) == sizeof page);
            for (unsigned j = 1; j < sizeof page; j++)
                all->torn += page[j] != page[0];
        }
        assert(!close(f));
    }
    if (!unlink(path))
        all->gone++;
    else
        assert(errno == ENOENT);
}

static void note(int id, unsigned turn)
{
    struct record r = {.who = id, .turn = turn, .check = id * 7919 + turn};
    memset(r.pad, id, sizeof r.pad);
    assert(write(common, &r, sizeof r) == sizeof r && write(single, &r, sizeof r) == sizeof r);
}

static void worker(int id)
{
    char path[80];
    unsigned seed = id * 77 + 1;
    sprintf(path, "%s/own%d", base, id);
    assert(!mkdir(path, 0700));
    sprintf(path, "%s/log", base);
    common = open(path, O_WRONLY | O_APPEND);
    assert(common >= 0);
    for (int i = 0; i < rounds; i++) {
        own(id, i, &seed);
        rival(id, i);
        note(id, i);
    }
    assert(!close(common));
    sprintf(path, "%s/own%d", base, id);
    assert(!rmdir(path));
    _exit(0);
}

// Every record of everybody once, and those of each one in order.
static void count(const char *name)
{
    char path[80];
    struct record r;
    unsigned next[256] = {0}, total = 0;
    sprintf(path, "%s/%s", base, name);
    int f = open(path, O_RDONLY);
    assert(f >= 0);
    while (read(f, &r, sizeof r) == sizeof r) {
        assert(r.who < (unsigned)workers && r.check == r.who * 7919 + r.turn && r.turn == next[r.who]++);
        for (unsigned i = 0; i < sizeof r.pad; i++)
            assert(r.pad[i] == (char)r.who);
        total++;
    }
    assert(total == (unsigned)(workers * rounds) && !close(f) && !unlink(path));
}

static volatile int over;
static void *blink(void *arg)
{
    while (!over) {
        assert(mmap(arg, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == arg);
        assert(!munmap(arg, 8192));
    }
    return NULL;
}

// The source goes away while others write from it.
static void *from_hole(void *arg)
{
    char path[80], *hole = arg;
    sprintf(path, "%s/hole%d", base, gettid());
    for (int i = 0; i < 1500; i++) {
        int f = open(path, O_CREAT | O_RDWR, 0600);
        struct stat st;
        assert(f >= 0);
        ssize_t n = write(f, hole, 8192);
        assert((n > 0 && n <= 8192) || (n == -1 && errno == EFAULT));
        assert(!fstat(f, &st) && st.st_size == (n > 0 ? n : 0) && !close(f) && !unlink(path));
    }
    return NULL;
}

static void holes(void)
{
    char *hole = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    pthread_t b = start(blink, (long)hole), t[3];
    for (int i = 0; i < 3; i++)
        t[i] = start(from_hole, (long)hole);
    for (int i = 0; i < 3; i++)
        join(t[i]);
    over = 1;
    join(b);
    munmap(hole, 8192);
}

static void turn(void)
{
    char path[80];
    all->made = all->gone = 0;
    sprintf(path, "%s/all", base);
    assert(!mkdir(path, 0755));
    sprintf(path, "%s/log", base);
    assert(!close(open(path, O_CREAT | O_WRONLY, 0600)));
    sprintf(path, "%s/single", base);
    single = open(path, O_CREAT | O_RDWR, 0600);
    assert(single >= 0);
    pid_t pids[64];
    for (int i = 0; i < workers; i++)
        if (!(pids[i] = fork()))
            worker(i);
    for (int i = 0; i < workers; i++) {
        int status;
        assert(waitpid(pids[i], &status, 0) == pids[i] && !status);
    }
    assert(!close(single));
    count("log");
    count("single");
    holes();
    for (int i = 0; i < NAMES; i++) {
        sprintf(path, "%s/all/common%d", base, i);
        all->gone += !unlink(path);
    }
    assert(all->made == all->gone && !all->torn);
    sprintf(path, "%s/all", base);
    assert(!rmdir(path));
}

#ifdef EXT4
static const int disk = 1;
#else
static const int disk = 0;
#endif

int main(void)
{
    struct statfs before, after;
    strcpy(base, disk ? "/mnt" : "/tmp/smpfiles");
    assert(!mkdir(base, 0755));
    if (disk)
        assert(!mount("/dev/vda", base, "ext4", 0, NULL));
    all = mmap(NULL, sizeof *all, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    workers = 2 * cpus() + 2 > 40 ? 40 : 2 * cpus() + 2;
    rounds = cpus() > 1 ? 400 : 60;
    over = 0;
    turn(); // the caches of the kernel fill up
    over = 0;
    assert(!statfs(base, &before));
    long free = pages();
    turn();
    if (disk)
        assert(!umount(base) && !mount("/dev/vda", base, "ext4", 0, NULL));
    assert(!statfs(base, &after) && before.f_bfree == after.f_bfree && before.f_ffree == after.f_ffree);
    long lost = free - pages();
    if (!disk && (lost > 64 || lost < -64))
        printf("pages lost %ld\n", lost);
    assert(disk || (lost <= 64 && lost >= -64));
    assert(!disk || !umount(base));
    assert(!rmdir(base));
    printf("cpus=%d\n", cpus());
    puts("smpfiles ok");
    return 0;
}
