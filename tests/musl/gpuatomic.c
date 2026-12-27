// The atomic DRM interface: planes, properties, blobs, events, and PRIME
// buffers shared with another process. "show" lines are compared with QEMU's
// screen, and the runner reads the cursor plane back through VNC.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { CRTC = 1, CONNECTOR, ENCODER, PRIMARY, CURSOR };
enum { EVENT = 1, TEST_ONLY = 0x100, NONBLOCKING = 0x200, MODESET = 0x400 };
static int card;

static int call(unsigned nr, void *data, unsigned size)
{
    return ioctl(card, 0xc0006400u | size << 16 | nr, data);
}

static void fails(int result, int error)
{
    if (result >= 0 || errno != error)
        printf("result %d errno %d, expected %d\n", result, errno, error);
    assert(result < 0 && errno == error);
}

static void answer(void)
{
    char c;
    fflush(stdout);
    assert(read(0, &c, 1) == 1 && c == '\n');
}

static void draw(volatile uint32_t *p, unsigned w, unsigned h, unsigned stride, unsigned seed)
{
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            p[y * stride / 4 + x] = (x * 7 + y * 13 + seed) * 0x010305 & 0xffffff;
}

struct target { uint32_t handle, pitch, fb; uint64_t size; volatile uint32_t *map; };
static uint32_t framebuffer(uint32_t handle, unsigned w, unsigned h, unsigned pitch)
{
    uint32_t f[26] = {0, w, h, 0x34325241, 0, handle, 0, 0, 0, pitch};
    assert(!call(0xb8, f, 104) && f[0]);
    return f[0];
}

static struct target make(unsigned w, unsigned h)
{
    struct { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; } d = {h, w, 32, 0, 0, 0, 0};
    assert(!call(0xb2, &d, 32));
    struct { uint32_t handle, pad; uint64_t offset; } m = {d.handle, 0, 0};
    assert(!call(0xb3, &m, 16));
    struct target t = {d.handle, d.pitch, framebuffer(d.handle, w, h, d.pitch), d.size,
                       mmap(NULL, d.size, 3, MAP_SHARED, card, m.offset)};
    assert(t.map != MAP_FAILED);
    return t;
}

// Properties by name, as every client looks them up.
static unsigned properties(unsigned object, uint32_t *ids, uint64_t *values)
{
    struct { uint64_t ids, values; uint32_t count, object, type, pad; } g = {(uintptr_t)ids, (uintptr_t)values, 32, object, 0, 0};
    assert(!call(0xb9, &g, 32) && g.count <= 32);
    return g.count;
}

struct property { uint64_t values, enums; uint32_t id, flags; char name[32]; uint32_t value_count, enum_count; };
static uint32_t find(unsigned object, const char *name, uint64_t *value)
{
    uint32_t ids[32];
    uint64_t values[32];
    for (unsigned n = properties(object, ids, values); n--;) {
        struct property p = {.id = ids[n]};
        assert(!call(0xaa, &p, 64));
        if (!strcmp(p.name, name)) {
            if (value)
                *value = values[n];
            return ids[n];
        }
    }
    return 0;
}

static uint64_t value(unsigned object, const char *name)
{
    uint64_t v;
    assert(find(object, name, &v));
    return v;
}

static struct request { uint32_t object[32], prop[32]; uint64_t value[32]; unsigned n; } request;
static void set(unsigned object, const char *name, uint64_t v)
{
    uint32_t id = find(object, name, NULL);
    assert(id);
    request.object[request.n] = object;
    request.prop[request.n] = id;
    request.value[request.n++] = v;
}

static int commit(uint32_t flags, uint64_t user)
{
    uint32_t ones[32];
    for (int i = 0; i < 32; i++)
        ones[i] = 1;
    struct { uint32_t flags, count; uint64_t objects, counts, props, values, reserved, user; } a = {
        flags, request.n, (uintptr_t)request.object, (uintptr_t)ones, (uintptr_t)request.prop,
        (uintptr_t)request.value, 0, user};
    int result = call(0xbc, &a, 56);
    if (!(flags & TEST_ONLY))
        request.n = 0;
    return result;
}

static uint32_t blob(const void *data, uint32_t length)
{
    struct { uint64_t data; uint32_t length, id; } b = {(uintptr_t)data, length, 0};
    assert(!call(0xbd, &b, 16) && b.id);
    return b.id;
}

static void event(uint64_t user)
{
    struct pollfd p = {card, POLLIN, 0};
    assert(poll(&p, 1, 1000) == 1);
    struct { uint32_t type, length; uint64_t user; uint32_t sec, usec, sequence, crtc; } e;
    assert(read(card, &e, sizeof e) == 32 && e.type == 2 && e.user == user && e.crtc == CRTC);
}

static void plane(unsigned id, uint32_t fb, int x, int y, unsigned w, unsigned h)
{
    set(id, "FB_ID", fb);
    set(id, "CRTC_ID", fb ? CRTC : 0);
    set(id, "SRC_X", 0);
    set(id, "SRC_Y", 0);
    set(id, "SRC_W", w << 16);
    set(id, "SRC_H", h << 16);
    set(id, "CRTC_X", x);
    set(id, "CRTC_Y", y);
    set(id, "CRTC_W", w);
    set(id, "CRTC_H", h);
}

static void capabilities(void)
{
    uint32_t planes[4];
    struct { uint64_t ids; uint32_t count, pad; } r = {(uintptr_t)planes, 4, 0};
    assert(!call(0xb5, &r, 16) && r.count == 0);
    assert(!find(CONNECTOR, "CRTC_ID", NULL) && find(CONNECTOR, "DPMS", NULL));
    fails(commit(TEST_ONLY, 0), EINVAL);
    assert(!call(0x0d, (uint64_t[]){3, 1}, 16));
    r.count = 4;
    assert(!call(0xb5, &r, 16) && r.count == 2 && planes[0] == PRIMARY && planes[1] == CURSOR);
    assert(value(PRIMARY, "type") == 1 && value(CURSOR, "type") == 2);
    uint32_t formats[4], g[8] = {PRIMARY, [5] = 4};
    memcpy(g + 6, &(uint64_t){(uintptr_t)formats}, 8);
    assert(!call(0xb6, g, 32) && g[3] == 1 && g[5] == 2 && formats[0] == 0x34325258);

    // The kinds of a plane, as libdrm reads them.
    struct { uint64_t value; char name[32]; } kinds[3];
    uint64_t values[3];
    struct property p = {(uintptr_t)values, (uintptr_t)kinds, find(PRIMARY, "type", NULL), 0, "", 3, 3};
    assert(!call(0xaa, &p, 64) && p.flags == 12 && p.enum_count == 3 && !strcmp(kinds[2].name, "Cursor"));
}

static void sharing(struct target *t)
{
    struct { uint32_t handle, flags; int32_t fd; } p = {t->handle, O_CLOEXEC | O_RDWR, -1};
    assert(!call(0x2d, &p, 12) && p.fd >= 0 && fcntl(p.fd, F_GETFD) == FD_CLOEXEC);
    assert(lseek(p.fd, 0, SEEK_END) == (off_t)t->size && !lseek(p.fd, 0, SEEK_SET));
    assert(!ioctl(p.fd, 0x40086200, &(uint64_t){3}));
    fails(ioctl(p.fd, 0x40086200, &(uint64_t){0}), EINVAL);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    char control[CMSG_SPACE(4)] = {0}, byte = 0;
    struct iovec v = {&byte, 1};
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
    pid_t child = fork();
    if (!child) { // draws through its own card and the plain descriptor
        assert(!close(p.fd) && !close(card) && recvmsg(pair[1], &m, 0) == 1);
        int fd;
        memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m)), 4);
        card = open("/dev/dri/card0", O_RDWR);
        struct { uint32_t handle, pad; uint64_t offset; } o = {t->handle, 0, 0};
        fails(call(0xb3, &o, 16), ENOENT);
        struct { uint32_t handle, flags; int32_t fd; } in = {0, 0, fd};
        assert(!call(0x2e, &in, 12) && in.handle);
        uint32_t again = in.handle;
        assert(!call(0x2e, &in, 12) && in.handle == again);
        fails(call(0x2e, &(struct { uint32_t h, f; int32_t fd; }){0, 0, card}, 12), EINVAL);
        o.handle = in.handle;
        assert(!call(0xb3, &o, 16));
        volatile uint32_t *a = mmap(NULL, t->size, 3, MAP_SHARED, card, o.offset);
        volatile uint32_t *b = mmap(NULL, t->size, 3, MAP_SHARED, fd, 0);
        assert(a != MAP_FAILED && b != MAP_FAILED);
        assert(mmap(NULL, t->size + 4096, 3, MAP_SHARED, fd, 0) == MAP_FAILED);
        draw(a, 800, 300, t->pitch, 9);
        assert(b[t->pitch / 4 * 5 + 6] == a[t->pitch / 4 * 5 + 6]);
        for (unsigned y = 300; y < 600; y++)
            for (unsigned x = 0; x < 800; x++)
                b[y * t->pitch / 4 + x] = (x * 7 + y * 13 + 9) * 0x010305 & 0xffffff;
        _exit(0);
    }
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    *c = (struct cmsghdr){.cmsg_len = CMSG_LEN(4), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
    memcpy(CMSG_DATA(c), &p.fd, 4);
    assert(sendmsg(pair[0], &m, 0) == 1);
    int status;
    assert(waitpid(child, &status, 0) == child && !status && !close(p.fd) && !close(pair[0]) && !close(pair[1]));
}

int main(void)
{
    alarm(25);
    card = open("/dev/dri/card0", O_RDWR);
    assert(card >= 0);
    uint64_t prime[2] = {5, 0};
    assert(!call(0x0c, prime, 16) && prime[1] == 3);
    capabilities();

    struct { uint32_t clock; uint16_t h[5], v[5]; uint32_t refresh, flags, type; char name[32]; } modes[16], *m = modes;
    struct {
        uint64_t encoders, modes, props, values;
        uint32_t mode_count, prop_count, encoder_count, encoder, id, type, type_id, state, mm[2], subpixel, pad;
    } c = {.modes = (uintptr_t)modes, .mode_count = 16, .id = CONNECTOR};
    assert(!call(0xa7, &c, 80) && c.prop_count == 2);
    while (m->h[0] != 800)
        m++;
    struct target a = make(800, 600), b = make(800, 600), small = make(64, 64);
    draw(a.map, 800, 600, a.pitch, 5);
    draw(b.map, 800, 600, b.pitch, 6);
    uint32_t mode = blob(m, sizeof *m);
    struct { uint32_t id, length; uint64_t data; } get = {mode, sizeof *m, (uintptr_t)(modes + 15)};
    assert(!call(0xac, &get, 16) && get.length == 68 && !memcmp(modes + 15, m, 68));

    // A complete modeset, first tried without its permission and its parts.
    set(CRTC, "ACTIVE", 1);
    set(CRTC, "MODE_ID", mode);
    set(CONNECTOR, "CRTC_ID", CRTC);
    plane(PRIMARY, a.fb, 0, 0, 800, 600);
    fails(commit(TEST_ONLY, 0), EINVAL);
    assert(!commit(TEST_ONLY | MODESET, 0) && !value(CRTC, "ACTIVE") && !value(PRIMARY, "FB_ID"));
    fails(commit(TEST_ONLY | MODESET | EVENT, 0), EINVAL);
    request.value[2] = 0; // no connector
    fails(commit(TEST_ONLY | MODESET, 0), EINVAL);
    request.value[2] = CRTC;
    request.value[7] = 700 << 16; // SRC_W, would need scaling
    fails(commit(TEST_ONLY | MODESET, 0), ERANGE);
    request.value[7] = 801 << 16;
    fails(commit(TEST_ONLY | MODESET, 0), ENOSPC);
    request.value[7] = 800 << 16;
    assert(!commit(MODESET, 0));
    assert(value(CRTC, "ACTIVE") == 1 && value(PRIMARY, "FB_ID") == a.fb && value(CONNECTOR, "CRTC_ID") == CRTC);
    printf("show 5 800 600\n");
    answer();

    // The state keeps the mode when its blob is destroyed.
    assert(!call(0xbe, &mode, 4));
    get = (typeof(get)){value(CRTC, "MODE_ID"), sizeof *m, (uintptr_t)(modes + 15)};
    assert(!call(0xac, &get, 16) && !memcmp(modes + 15, m, 68));

    // Flips with an event. A second one has to wait or be refused.
    set(PRIMARY, "FB_ID", b.fb);
    assert(!commit(NONBLOCKING | EVENT, 77));
    set(PRIMARY, "FB_ID", a.fb);
    fails(commit(NONBLOCKING, 0), EBUSY);
    event(77);
    printf("show 6 800 600\n");
    answer();
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < 30; i++) {
        set(PRIMARY, "FB_ID", i % 2 ? b.fb : a.fb);
        assert(!commit(0, 0)); // sleeps until the refresh
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    printf("30 blocking commits in %ld ms\n", ms);
    assert(ms >= 400);

    // Only the damaged part of the same framebuffer is copied.
    draw(b.map, 800, 600, b.pitch, 7);
    uint32_t clip = blob((int32_t[]){0, 0, 800, 300, 0, 300, 800, 600}, 32);
    set(PRIMARY, "FB_DAMAGE_CLIPS", clip);
    assert(!commit(0, 0) && !call(0xbe, &clip, 4));
    printf("show 7 800 600\n");
    answer();

    // The cursor plane has one size and may leave the screen.
    for (unsigned y = 0; y < 64; y++)
        for (unsigned x = 0; x < 64; x++)
            small.map[y * small.pitch / 4 + x] = 0xff000055 | x << 16 | y << 8;
    plane(CURSOR, a.fb, 0, 0, 800, 600);
    fails(commit(0, 0), EINVAL);
    plane(CURSOR, small.fb, 10, 20, 64, 64);
    set(CURSOR, "HOTSPOT_X", 3);
    set(CURSOR, "HOTSPOT_Y", 4);
    assert(!commit(NONBLOCKING | EVENT, 78));
    event(78);
    puts("cursor ready");
    answer();
    // Both planes at once, as compositors do. The upload of the cursor must not
    // swallow the end of the flip, or its event never comes.
    struct target other = make(64, 64);
    for (int i = 0; i < 60; i++) {
        set(PRIMARY, "FB_ID", i % 2 ? b.fb : a.fb);
        set(CURSOR, "FB_ID", i % 2 ? small.fb : other.fb);
        assert(!commit(NONBLOCKING | EVENT, 100 + i));
        event(100 + i);
    }
    set(CURSOR, "CRTC_X", (uint64_t)-20);
    assert(!commit(0, 0) && (int64_t)value(CURSOR, "CRTC_X") == -20 && value(CURSOR, "FB_ID") == small.fb);
    assert(!call(0xaf, &small.fb, 4) && !value(CURSOR, "FB_ID") && value(CRTC, "ACTIVE"));

    // Another process draws into a buffer that is already on the screen.
    sharing(&b);
    set(PRIMARY, "FB_ID", b.fb);
    assert(!commit(0, 0));
    printf("show 9 800 600\n");
    answer();

    // Off and on again, by the atomic and the old way.
    set(CRTC, "ACTIVE", 0);
    fails(commit(0, 0), EINVAL);
    set(CRTC, "ACTIVE", 0);
    assert(!commit(MODESET, 0) && value(CONNECTOR, "DPMS") == 3);
    set(PRIMARY, "FB_ID", a.fb);
    fails(commit(EVENT, 1), EINVAL);
    struct { uint64_t value; uint32_t prop, connector; } dpms = {0, find(CONNECTOR, "DPMS", NULL), CONNECTOR};
    assert(!call(0xab, &dpms, 16) && value(CRTC, "ACTIVE") == 1);
    uint32_t v[12] = {PRIMARY, CRTC, a.fb, 0, 0, 0, 800, 600, 0, 0, 600 << 16, 800 << 16};
    assert(!call(0xb7, v, 48) && value(PRIMARY, "FB_ID") == a.fb);
    printf("show 5 800 600\n");
    answer();

    // Losing the shown framebuffer gives the screen back.
    assert(!call(0xaf, &a.fb, 4) && !value(CRTC, "ACTIVE") && !value(CRTC, "MODE_ID"));
    assert(!close(card));
    puts("gpuatomic ok");
}
