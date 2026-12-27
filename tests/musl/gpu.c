// virtio-gpu below /dev/fb0 and /dev/dri/card0. Each "show" line makes the
// runner compare QEMU's screen with the pattern of that seed and size.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int card;
static unsigned color(unsigned seed, unsigned x, unsigned y)
{
    return (x * 7 + y * 13 + seed) * 0x010305 & 0xffffff;
}

static void draw(volatile uint32_t *p, unsigned w, unsigned h, unsigned stride, unsigned seed)
{
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            p[y * stride / 4 + x] = color(seed, x, y);
}

static void show(unsigned seed, unsigned w, unsigned h)
{
    printf("show %u %u %u\n", seed, w, h);
    fflush(stdout);
    char c;
    assert(read(0, &c, 1) == 1 && c == '\n');
}

// Touch the pages that output needs, or they count as lost.
static void warm(void)
{
    char deep[24576];
    memset(deep, 1, sizeof deep);
    asm volatile("" :: "r"(deep) : "memory");
    printf("begin %d\n", 1);
    fflush(stdout);
}

static void framebuffer(void)
{
    int fd = open("/dev/fb0", O_RDWR);
    unsigned v[40], f[20];
    assert(fd >= 0 && !ioctl(fd, 0x4600, v) && v[0] == 1024 && v[1] == 768);
    assert(!ioctl(fd, 0x4602, f) && f[12] == 4096 && f[6] >= 1920 * 1200 * 4);
    warm();
    long before = syscall(10000);
    volatile uint32_t *p = mmap(NULL, f[6], 3, MAP_SHARED, fd, 0);
    assert(p != MAP_FAILED);
    draw(p, 1024, 768, 4096, 1);
    show(1, 1024, 768);
    v[0] = v[2] = 1280;
    v[1] = v[3] = 720;
    assert(!ioctl(fd, 0x4601, v) && !ioctl(fd, 0x4602, f) && f[12] == 5120);
    draw(p, 1280, 720, 5120, 2);
    show(2, 1280, 720);
    v[0] = v[2] = 8000;
    assert(ioctl(fd, 0x4601, v) < 0 && errno == EINVAL);
    v[0] = v[2] = 1024;
    v[1] = v[3] = 768;
    assert(!ioctl(fd, 0x4601, v));
    draw(p, 1024, 768, 4096, 3);
    assert(!munmap((void *)p, f[6]));
    assert(syscall(10000) == before);
    show(3, 1024, 768); // also what was drawn right before the unmap
    static uint32_t row[1024];
    for (unsigned y = 0; y < 768; y++) {
        for (unsigned x = 0; x < 1024; x++)
            row[x] = color(4, x, y);
        assert(write(fd, row, sizeof row) == sizeof row);
    }
    show(4, 1024, 768);
    assert(!close(fd));
}

static int call(unsigned nr, void *data, unsigned size)
{
    return ioctl(card, 0xc0006400u | size << 16 | nr, data);
}

struct target { uint32_t handle, pitch, fb; uint64_t size; volatile uint32_t *map; };
static void make(struct target *t, unsigned w, unsigned h)
{
    struct { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; } d = {h, w, 32, 0, 0, 0, 0};
    assert(!call(0xb2, &d, 32) && d.handle && d.pitch >= w * 4 && d.size >= (uint64_t)d.pitch * h);
    struct { uint32_t handle, pad; uint64_t offset; } m = {d.handle, 0, 0};
    assert(!call(0xb3, &m, 16));
    *t = (struct target){d.handle, d.pitch, 0, d.size,
                         mmap(NULL, d.size, 3, MAP_SHARED, card, m.offset)};
    assert(t->map != MAP_FAILED && !t->map[0] && !t->map[d.size / 4 - 1]);
    assert(mmap(NULL, d.size + 4096, 3, MAP_SHARED, card, m.offset) == MAP_FAILED);
    uint32_t f[7] = {0, w, h, d.pitch, 32, 24, d.handle};
    assert(!call(0xae, f, 28) && f[0]);
    t->fb = f[0];
}

struct mode {
    uint32_t clock;
    uint16_t h[5], v[5];
    uint32_t refresh, flags, type;
    char name[32];
};
struct crtc {
    uint64_t connectors;
    uint32_t count, id, fb, x, y, gamma, valid;
    struct mode mode;
};

static void flip(uint32_t fb, uint64_t user)
{
    struct { uint32_t crtc, fb, flags, pad; uint64_t user; } f = {1, fb, 1, 0, user};
    assert(!call(0xb0, &f, 24));
    assert(call(0xb0, &f, 24) < 0 && errno == EBUSY);
    struct pollfd p = {card, POLLIN, 0};
    assert(poll(&p, 1, 1000) == 1 && p.revents == POLLIN);
    struct { uint32_t type, length; uint64_t user; uint32_t sec, usec, sequence, crtc; } e;
    assert(read(card, &e, sizeof e) == 32 && e.type == 2 && e.length == 32 && e.user == user);
    fcntl(card, F_SETFL, O_NONBLOCK);
    assert(read(card, &e, sizeof e) < 0 && errno == EAGAIN);
    fcntl(card, F_SETFL, 0);
}

struct vblank { uint32_t type, sequence; uint64_t user, usec; };
enum { RELATIVE = 1, EVENT = 1 << 26, NEXT_ON_MISS = 1 << 28 };

static void refreshes(void)
{
    struct vblank v = {.type = RELATIVE};
    assert(!call(0x3a, &v, 24));
    unsigned now = v.sequence;
    v = (struct vblank){.type = RELATIVE, .sequence = 3};
    assert(!call(0x3a, &v, 24) && v.sequence - now >= 3 && v.sequence - now < 30);
    v = (struct vblank){.type = 2 | RELATIVE};
    assert(call(0x3a, &v, 24) < 0 && errno == EINVAL); // no second CRTC

    // Requests come back in the order of their time.
    for (int i = 0; i < 2; i++) {
        v = (struct vblank){.type = RELATIVE | EVENT, .sequence = 8 - 4 * i, .user = 100 + i};
        assert(!call(0x3a, &v, 24));
    }
    v = (struct vblank){.type = EVENT | NEXT_ON_MISS, .sequence = now, .user = 102};
    assert(!call(0x3a, &v, 24) && v.sequence != now);
    static const int order[] = {102, 101, 100};
    unsigned last = now;
    for (int i = 0; i < 3; i++) {
        struct { uint32_t type, length; uint64_t user; uint32_t sec, usec, sequence, crtc; } e;
        assert(read(card, &e, sizeof e) == 32 && e.type == 1 && e.user == (unsigned)order[i] && e.crtc == 1);
        assert(e.sequence > last);
        last = e.sequence;
    }
    int n = 0;
    for (v = (struct vblank){.type = RELATIVE | EVENT, .sequence = 5}; !call(0x3a, &v, 24); n++)
        v = (struct vblank){.type = RELATIVE | EVENT, .sequence = 5};
    assert(errno == ENOMEM && n == 8);
    char all[1024];
    for (int got = 0; got < 8;) {
        long r = read(card, all, sizeof all);
        assert(r > 0 && r % 32 == 0);
        got += r / 32;
    }
}

static void modesetting(void)
{
    struct stat st;
    card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    assert(card >= 0 && !fstat(card, &st) && st.st_rdev == (226 << 8));
    char name[32] = "";
    struct { int v[4]; uint64_t n[2], date[2], desc[2]; } version = {.n = {31, (uintptr_t)name}};
    assert(!call(0, &version, 64) && !strcmp(name, "virtio_gpu") && version.n[0] == 10);
    uint64_t cap[2] = {1, 0};
    assert(!call(0x0c, cap, 16) && cap[1] == 1);

    uint32_t ids[3] = {0};
    struct { uint64_t p[4]; uint32_t n[4], size[4]; } r = {.p = {0, (uintptr_t)ids, (uintptr_t)(ids + 1), (uintptr_t)(ids + 2)}, .n = {0, 1, 1, 1}};
    assert(!call(0xa0, &r, 64) && r.n[1] == 1 && r.n[2] == 1 && r.n[3] == 1);
    struct mode modes[16];
    struct {
        uint64_t encoders, modes, props, values;
        uint32_t mode_count, prop_count, encoder_count, encoder, id, type, type_id, state, mm[2], subpixel, pad;
    } c = {.id = ids[1]};
    assert(!call(0xa7, &c, 80) && c.state == 1 && c.mode_count >= 5 && c.mode_count <= 16);
    c.modes = (uintptr_t)modes;
    assert(!call(0xa7, &c, 80) && (modes[0].type & 8));
    struct mode *m = modes;
    while (m->h[0] != 800)
        m++;

    struct target a, b;
    make(&a, 800, 600);
    make(&b, 800, 600);
    draw(a.map, 800, 600, a.pitch, 5);
    struct crtc set = {.connectors = (uintptr_t)(ids + 1), .count = 1, .id = ids[0], .fb = a.fb, .valid = 1, .mode = *m};
    assert(!call(0xa2, &set, 104));
    show(5, 800, 600);
    draw(b.map, 800, 600, b.pitch, 6);
    flip(b.fb, 77);
    show(6, 800, 600);
    struct crtc get = {.id = ids[0]};
    assert(!call(0xa1, &get, 104) && get.fb == b.fb && get.valid && get.mode.h[0] == 800);

    // Only the dirty rectangle has to arrive.
    draw(b.map, 800, 600, b.pitch, 7);
    uint16_t clip[4] = {0, 0, 800, 600};
    struct { uint32_t fb, flags, color, count; uint64_t clips; } dirty = {b.fb, 0, 0, 1, (uintptr_t)clip};
    assert(!call(0xb1, &dirty, 24));
    show(7, 800, 600);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 30; i++)
        flip(i % 2 ? b.fb : a.fb, i);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    printf("30 flips in %ld ms\n", ms);
    assert(ms >= 400);

    refreshes();

    // A second client is not master and cannot take buffers or the screen.
    int first = card;
    card = open("/dev/dri/card0", O_RDWR);
    assert(call(0xa2, &set, 104) < 0 && errno == EACCES);
    struct { uint32_t handle, pad; uint64_t offset; } steal = {a.handle, 0, 0};
    assert(call(0xb3, &steal, 16) < 0 && errno == ENOENT);
    assert(!close(card));
    card = first;

    // The mapping outlives the buffer.
    assert(!call(0xaf, &a.fb, 4) && !call(0xb4, &a.handle, 4));
    a.map[5] = 9;
    assert(a.map[5] == 9 && !munmap((void *)a.map, a.size) && !munmap((void *)b.map, b.size));
}

int main(void)
{
    framebuffer();
    modesetting();
    assert(!close(card));
    show(4, 1024, 768); // the console is back
    puts("gpu ok");
}
