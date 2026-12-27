// Programs start while other CPUs write to the same files or replace them
// (kernel/exec_fast.c against share_file.c and share_name.c). A program that
// runs must never see its file change. Run with "check" it is such a program.
#include "smp.h"
#include <stdbool.h>
#include <sys/stat.h>

#define FILES 3
#define WORDS 512
#define MAGIC 0x5ca1ab1e0ddba115ul
static const volatile uint64_t stamp[WORDS] __attribute__((aligned(4096))) = {[0 ... WORDS - 1] = MAGIC};
static struct shared { atomic_int ran, busy, gone, wrote, stop; } *shared;
static char *image;
static size_t length;
static off_t place;

static int check(void)
{
    uint64_t first = stamp[0];
    for (int turn = 0; turn < 40; turn++) {
        for (int i = 0; i < WORDS; i++)
            if (stamp[i] != first)
                return 77;
        if (turn % 8 == 0)
            sched_yield();
    }
    return 0;
}

static void copy(const char *to)
{
    int fd = open(to, O_CREAT | O_EXCL | O_WRONLY, 0755);
    assert(fd >= 0);
    for (size_t at = 0; at < length;) {
        ssize_t n = write(fd, image + at, length - at);
        assert(n > 0);
        at += n;
    }
    assert(!close(fd));
}

static void runner(int self, int rounds)
{
    for (int i = 0; i < rounds; i++) {
        char path[64];
        snprintf(path, sizeof path, "/tmp/smpexec%d", (self + i) % FILES);
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            execl(path, path, "check", NULL);
            _exit(errno == ENOENT ? 78 : errno == ETXTBSY ? 79 : 80);
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid);
        if (!WIFEXITED(status) || (WEXITSTATUS(status) && WEXITSTATUS(status) != 78 && WEXITSTATUS(status) != 79))
            printf("status %x\n", status), fflush(stdout), _exit(1);
        atomic_fetch_add(WEXITSTATUS(status) == 78 ? &shared->gone : &shared->ran, 1);
    }
}

static bool single;

// With one CPU a writer that spins only keeps the programs from running.
static void pause_for(uint64_t loops)
{
    if (single) {
        usleep(loops / 100);
        return;
    }
    for (volatile uint64_t i = 0; i < loops; i++)
        ;
}

// All words of the page in one call, so a copy has the old or the new ones.
// The file stays open long enough for a program that slipped in to notice.
static void writer(int self)
{
    uint64_t page[WORDS];
    for (uint64_t i = 1; !shared->stop; i++) {
        char path[64];
        snprintf(path, sizeof path, "/tmp/smpexec%d", (int)(self + i) % FILES);
        pause_for(i * 7919 % 100000);
        int fd = open(path, O_WRONLY);
        if (fd < 0) {
            assert(errno == ETXTBSY || errno == ENOENT);
            atomic_fetch_add(&shared->busy, errno == ETXTBSY);
            continue;
        }
        for (int turn = 0; turn < 16; turn++) {
            for (int k = 0; k < WORDS; k++)
                page[k] = i << 16 | turn << 8 | self;
            assert(pwrite(fd, page, sizeof page, place) == sizeof page);
            pause_for(20000);
        }
        assert(!close(fd));
        atomic_fetch_add(&shared->wrote, 1);
    }
}

static void replacer(int self)
{
    for (int i = 0; !shared->stop; i++) {
        char path[64], fresh[64];
        snprintf(path, sizeof path, "/tmp/smpexec%d", i % FILES);
        snprintf(fresh, sizeof fresh, "/tmp/smpexec-%d", self);
        copy(fresh);
        if (i & 1)
            assert(!unlink(path));
        assert(!rename(fresh, path));
        usleep(200);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "check"))
        return check();
    printf("cpus=%d\n", cpus());
    single = cpus() == 1;
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int fd = open("/proc/self/exe", O_RDONLY);
    struct stat st;
    assert(shared != MAP_FAILED && fd >= 0 && !fstat(fd, &st));
    length = st.st_size;
    assert((image = malloc(length)));
    for (size_t at = 0; at < length;) {
        ssize_t n = read(fd, image + at, length - at);
        assert(n > 0);
        at += n;
    }
    close(fd);
    for (place = 0; place + sizeof stamp <= length && memcmp(image + place, (void *)stamp, sizeof stamp); place += 8)
        ;
    assert(place + sizeof stamp <= length);
    for (int i = 0; i < FILES; i++) {
        char path[64];
        snprintf(path, sizeof path, "/tmp/smpexec%d", i);
        unlink(path);
        copy(path);
    }
    int runners = 2 * cpus() + 2, others = 3;
    pid_t pid[64];
    assert(runners + others <= 64);
    for (int i = 0; i < runners + others; i++) {
        assert((pid[i] = fork()) >= 0);
        if (!pid[i]) {
            if (i < runners)
                runner(i, single ? 100 : 400);
            else if (i == runners)
                replacer(i);
            else
                writer(i);
            _exit(0);
        }
    }
    int bad = 0, status;
    for (int i = 0; i < runners + others; i++) {
        if (i == runners)
            shared->stop = 1;
        assert(waitpid(pid[i], &status, 0) == pid[i]);
        bad += status != 0;
    }
    for (int i = 0; i < FILES; i++) {
        char path[64];
        snprintf(path, sizeof path, "/tmp/smpexec%d", i);
        unlink(path);
    }
    printf("ran %d gone %d busy %d wrote %d bad %d\n", shared->ran, shared->gone, shared->busy, shared->wrote, bad);
    assert(!bad && shared->ran && (single || shared->wrote));
    puts("smpexec ok");
}
