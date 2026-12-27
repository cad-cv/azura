// Review: calls that run under a share next to those that take the kernel lock,
// at random, against a model of every file. Checked again after a new mount.
#include "smp.h"
#include <stdbool.h>
#include <dirent.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/statfs.h>

#define FILES 6
#define MOST 50000
struct model { int there, dir; size_t size; unsigned char data[MOST]; };
static struct model *all;
static int workers;
static unsigned seed;
static unsigned draw(unsigned n) { return seed = seed * 1103515245 + 12345, (seed >> 8) % n; }

static char *name(char *s, int id, int i, int dir)
{
    if (dir < 2)
        sprintf(s, "/mnt/common%d/w%d-%d", dir, id, i);
    else
        sprintf(s, "/mnt/own%d/f%d", id, i);
    return s;
}

static void verify(const char *path, struct model *m)
{
    static unsigned char got[MOST + 1];
    struct stat st;
    int f = open(path, O_RDONLY);
    if (!m->there) {
        assert(f < 0 && errno == ENOENT);
        return;
    }
    assert(f >= 0 && !fstat(f, &st));
    if ((size_t)st.st_size != m->size || read(f, got, sizeof got) != (ssize_t)m->size || memcmp(got, m->data, m->size)) {
        size_t at = 0;
        while (at < m->size && got[at] == m->data[at])
            at++;
        printf("%s size %ld want %zu differs at %zu got %d want %d\n", path, (long)st.st_size, m->size, at, got[at], m->data[at]);
        abort();
    }
    assert(!close(f));
}

static void put(int f, struct model *m, size_t pos, size_t len, bool seek)
{
    static unsigned char buf[MOST];
    static unsigned key;
    key += 7;
    for (size_t i = 0; i < len; i++)
        buf[i] = (key + i) * 13 + (i >> 8);
    if (seek)
        assert(lseek(f, pos, SEEK_SET) == (off_t)pos && write(f, buf, len) == (ssize_t)len);
    else
        assert(pwrite(f, buf, len, pos) == (ssize_t)len);
    if (pos > m->size)
        memset(m->data + m->size, 0, pos - m->size);
    memcpy(m->data + pos, buf, len);
    if (pos + len > m->size)
        m->size = pos + len;
}

static void work(int id, double end)
{
    char path[80], other[80];
    seed = id * 7919 + 3;
    sprintf(path, "/mnt/own%d", id);
    assert(!mkdir(path, 0700));
    while (now() < end) {
        int i = draw(FILES), f;
        struct model *m = &all[id * FILES + i];
        name(path, id, i, m->dir);
        if (!m->there) {
            m->dir = draw(3);
            f = open(name(path, id, i, m->dir), O_CREAT | O_RDWR | O_EXCL, 0600);
            assert(f >= 0);
            m->there = 1;
            m->size = 0;
            for (int k = draw(4); k--;)
                put(f, m, m->size, draw(9000) + 1, k & 1);
            assert(!close(f));
            continue;
        }
        unsigned what = draw(24);
        switch (what) {
        case 0 ... 4: case 5 ... 7:
            f = open(path, O_RDWR);
            assert(f >= 0);
            for (int k = draw(3) + 1; k--;) {
                size_t pos = what < 5 ? m->size : draw(m->size + 1), len = draw(12000) + 1;
                if (pos + len < MOST)
                    put(f, m, pos, len, draw(2));
            }
            assert(!close(f));
            break;
        case 8 ... 11:
            assert(!unlink(path));
            m->there = 0;
            break;
        case 12: { // longer or shorter
            size_t size = draw(MOST);
            assert(!truncate(path, size));
            if (size > m->size)
                memset(m->data + m->size, 0, size - m->size);
            m->size = size;
            break;
        }
        case 13:
            f = open(path, O_RDWR);
            assert(f >= 0 && !(draw(2) ? fsync(f) : fdatasync(f)) && !close(f));
            break;
        case 14: {
            int dir = draw(3);
            assert(!rename(path, name(other, id, i, dir)));
            m->dir = dir;
            break;
        }
        case 15:
            sprintf(other, "/mnt/own%d/link%d", id, i);
            assert(!link(path, other));
            verify(other, m);
            assert(!unlink(path) && !rename(other, path));
            break;
        case 16:
            f = open(path, O_RDWR);
            assert(f >= 0);
            if (m->size) {
                unsigned char *p = mmap(NULL, m->size, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
                size_t at = draw(m->size);
                assert(p != MAP_FAILED && !memcmp(p, m->data, m->size));
                p[at] = m->data[at] = draw(256);
                size_t len = draw(6000) + 1;
                if (m->size + len < MOST) // a mapping and a write under a share
                    put(f, m, m->size, len, false);
                assert(!munmap(p, m->size));
            }
            assert(!close(f));
            break;
        case 17: { // a hole
            size_t pos = m->size + draw(20000), len = draw(5000) + 1;
            f = open(path, O_WRONLY);
            assert(f >= 0);
            if (pos + len < MOST)
                put(f, m, pos, len, false);
            assert(!close(f));
            break;
        }
        case 18:
            f = open(path, O_RDWR | O_TRUNC);
            assert(f >= 0);
            m->size = 0;
            put(f, m, 0, draw(20000) + 1, true);
            assert(!close(f));
            break;
        case 19: { // still open, without a name, and one of the same name
            f = open(path, O_RDWR);
            assert(f >= 0 && !unlink(path));
            int g = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
            assert(g >= 0);
            if (m->size + 9000 < MOST) {
                struct model *copy = malloc(sizeof *copy);
                *copy = *m;
                put(f, copy, copy->size, 8000, false);
                static unsigned char got[MOST];
                assert(pread(f, got, MOST, 0) == (ssize_t)copy->size && !memcmp(got, copy->data, copy->size));
                free(copy);
            }
            m->size = 0;
            put(g, m, 0, draw(9000) + 1, true);
            assert(!close(f) && !close(g));
            break;
        }
        case 20: {
            struct statfs s;
            struct stat st;
            assert(!statfs("/mnt", &s) && !stat(path, &st) && st.st_nlink == 1 && !chmod(path, draw(2) ? 0600 : 0640));
            assert(s.f_bfree <= s.f_blocks && s.f_ffree <= s.f_files);
            break;
        }
        case 21: {
            int seen = 0, want = 0;
            sprintf(other, "/mnt/own%d", id);
            DIR *d = opendir(other);
            assert(d);
            for (struct dirent *e; (e = readdir(d));)
                seen += e->d_name[0] == 'f';
            closedir(d);
            for (int k = 0; k < FILES; k++)
                want += all[id * FILES + k].there && all[id * FILES + k].dir == 2;
            assert(seen == want);
            break;
        }
        default:
            verify(path, m);
        }
    }
    _exit(0);
}

static void check(void)
{
    char path[80];
    for (int id = 0; id < workers; id++)
        for (int i = 0; i < FILES; i++)
            verify(name(path, id, i, all[id * FILES + i].dir), &all[id * FILES + i]);
}

int main(void)
{
    char path[80];
    assert(!mkdir("/mnt", 0755) || errno == EEXIST);
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    assert(!mkdir("/mnt/common0", 0755) && !mkdir("/mnt/common1", 0755));
    workers = 2 * cpus() + 2;
    all = mmap(NULL, sizeof *all * FILES * workers, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(all != MAP_FAILED);
    pid_t pid[64];
    double end = now() + (cpus() > 1 ? 12 : 3);
    for (int i = 0; i < workers; i++)
        if (!(pid[i] = fork()))
            work(i, end);
    for (int i = 0; i < workers; i++) {
        int status;
        assert(waitpid(pid[i], &status, 0) == pid[i] && !status);
    }
    check();
    assert(!umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    check();
    for (int id = 0; id < workers; id++) {
        for (int i = 0; i < FILES; i++)
            if (all[id * FILES + i].there)
                assert(!unlink(name(path, id, i, all[id * FILES + i].dir)));
        sprintf(path, "/mnt/own%d", id);
        assert(!rmdir(path));
    }
    assert(!rmdir("/mnt/common0") && !rmdir("/mnt/common1") && !umount("/mnt") && !rmdir("/mnt"));
    puts("smpmix ok");
    return 0;
}
