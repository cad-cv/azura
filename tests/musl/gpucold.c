// DRM ioctls, DRM events and raw USB disk transfers whose user memory is only
// on the disk. Calls may start over, but must neither fail nor act twice.
#include "evict.h"
#include <poll.h>
#include <stdint.h>
#include <sys/ioctl.h>

#define AT(n) ((void *)(AREA + (n) * PAGE - 8)) // crosses into page n
static int card;

static int call(unsigned nr, void *data, unsigned size)
{
    return ioctl(card, 0xc0006400u | size << 16 | nr, data);
}

// Run an ioctl whose argument has just left the memory.
static int cold(unsigned nr, const void *data, unsigned size)
{
    memcpy(AT(1), data, size);
    area_cold();
    return call(nr, AT(1), size);
}

struct dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct mode { uint32_t clock; uint16_t h[5], v[5]; uint32_t refresh, flags, type; char name[32]; };
struct crtc { uint64_t connectors; uint32_t count, id, fb, x, y, gamma, valid; struct mode mode; };
struct event { uint32_t type, length; uint64_t user; uint32_t sec, usec, sequence, crtc; };

static uint32_t buffer(unsigned expect)
{
    struct dumb d = {600, 800, 32, 0, 0, 0, 0};
    assert(!cold(0xb2, &d, 32));
    memcpy(&d, AT(1), 32);
    assert(d.handle == expect && d.pitch >= 3200 && d.size >= 600UL * d.pitch);
    uint32_t map[4] = {d.handle};
    assert(!cold(0xb3, map, 16));
    memcpy(map, AT(1), 16);
    long offset;
    memcpy(&offset, map + 2, 8);
    volatile unsigned *p = mmap(NULL, d.size, 3, MAP_SHARED, card, offset);
    assert(p != MAP_FAILED && !p[7] && (p[7] = 9) == 9 && !munmap((void *)p, d.size));
    uint32_t f[7] = {0, 800, 600, d.pitch, 32, 24, d.handle};
    assert(!cold(0xae, f, 28));
    memcpy(f, AT(1), 28);
    assert(f[0]);
    return f[0];
}

static void event(unsigned type, uint64_t user)
{
    struct pollfd p = {card, POLLIN, 0};
    assert(poll(&p, 1, 1000) == 1 && p.revents == POLLIN);
    area_cold();
    struct event e;
    assert(read(card, AT(5), sizeof e) == sizeof e);
    memcpy(&e, AT(5), sizeof e);
    assert(e.type == type && e.length == 32 && e.user == user);
    fcntl(card, F_SETFL, O_NONBLOCK);
    assert(read(card, AT(5), sizeof e) < 0 && errno == EAGAIN);
    fcntl(card, F_SETFL, 0);
}

static void graphics(void)
{
    assert((card = open("/dev/dri/card0", O_RDWR)) >= 0);
    struct { int v[4]; uint64_t n[2], date[2], desc[2]; } version = {.n = {31, (uintptr_t)AT(20)}};
    assert(!cold(0, &version, 64) && !memcmp(AT(20), "virtio_gpu", 10));

    struct { uint64_t p[4]; uint32_t n[4], size[4]; } r = {
        .p = {0, (uintptr_t)AT(20), (uintptr_t)AT(22), (uintptr_t)AT(24)}, .n = {0, 1, 1, 1}};
    assert(!cold(0xa0, &r, 64));
    uint32_t ids[2];
    memcpy(ids, AT(20), 4);
    memcpy(ids + 1, AT(22), 4);
    struct {
        uint64_t encoders, modes, props, values;
        uint32_t mode_count, prop_count, encoder_count, encoder, id, type, type_id, state, mm[2], subpixel, pad;
    } c = {.modes = (uintptr_t)AT(30), .mode_count = 16, .id = ids[1]};
    assert(!cold(0xa7, &c, 80));
    memcpy(&c, AT(1), 80);
    assert(c.state == 1 && c.mode_count >= 5);
    static struct mode modes[16];
    memcpy(modes, AT(30), c.mode_count * sizeof *modes);
    struct mode *m = modes;
    while (m->h[0] != 800)
        assert(++m < modes + c.mode_count);

    // A call that acted twice would leave a gap in the handles.
    uint32_t a = buffer(1), b = buffer(2);
    struct crtc set = {(uintptr_t)AT(40), 1, ids[0], a, 0, 0, 0, 1, *m};
    memcpy(AT(40), ids + 1, 4);
    assert(!cold(0xa2, &set, 104));
    struct crtc get = {.id = ids[0]};
    assert(!cold(0xa1, &get, 104));
    memcpy(&get, AT(1), 104);
    assert(get.fb == a && get.valid && get.mode.h[0] == 800);
    for (unsigned i = 0; i < 4; i++) {
        struct { uint32_t crtc, fb, flags, pad; uint64_t user; } f = {ids[0], i % 2 ? a : b, 1, 0, 70 + i};
        assert(!cold(0xb0, &f, 24));
        event(2, 70 + i);
    }
    uint16_t clip[4] = {0, 0, 800, 600};
    memcpy(AT(50), clip, 8);
    struct { uint32_t fb, flags, color, count; uint64_t clips; } dirty = {a, 0, 0, 1, (uintptr_t)AT(50)};
    assert(!cold(0xb1, &dirty, 24));
    struct { uint32_t type, sequence; uint64_t user, usec; } v = {.type = 1};
    assert(!cold(0x3a, &v, 24)); // now
    memcpy(&v, AT(1), 24);
    unsigned now = v.sequence;
    v.type = 1, v.sequence = 3;
    assert(!cold(0x3a, &v, 24)); // waits for three more
    memcpy(&v, AT(1), 24);
    assert(v.sequence - now >= 3);
    v.type = 1 | 1 << 26, v.sequence = 2, v.user = 99;
    assert(!cold(0x3a, &v, 24));
    event(1, 99);
    assert(!cold(0xaf, &a, 4) && !cold(0xb4, &(uint32_t){1}, 4));
    assert(call(0xb4, AT(1), 4) < 0 && !close(card)); // it went only once
}

static uint32_t word(long at) { return at / 4 * 2654435761u; } // written by the host

static void compare(const unsigned char *p, long at, size_t len)
{
    for (size_t i = (4 - at % 4) % 4; i + 4 <= len; i += 4) {
        uint32_t v;
        memcpy(&v, p + i, 4);
        assert(v == word(at + i));
    }
}

static void disk(void)
{
    enum { LONG = 10 << 20 }; // more than one call may keep in the cache
    int fd = open("/dev/sda", O_RDWR);
    assert(fd >= 0);
    area_cold();
    assert(pread(fd, AREA + 100, 100001, 32762) == 100001);
    compare(AREA + 100, 32762, 100001);
    area_cold();
    assert(lseek(fd, 4096, SEEK_SET) == 4096 && read(fd, AREA + 10, LONG) == LONG);
    assert(lseek(fd, 0, SEEK_CUR) == 4096 + LONG);
    compare(AREA + 10, 4096, LONG);
    for (int positional = 0; positional < 2; positional++) {
        long at = 1 << 20;
        memset(AREA, 5 + positional, LONG);
        for (long i = 0; i < LONG; i += 4096)
            memcpy(AREA + i, &i, sizeof i);
        area_cold();
        assert(lseek(fd, at, SEEK_SET) == at);
        assert((positional ? pwrite(fd, AREA, LONG, at) : write(fd, AREA, LONG)) == LONG);
        assert(lseek(fd, 0, SEEK_CUR) == at + (positional ? 0 : LONG) && !fsync(fd));
        area_cold();
        assert(pread(fd, AREA + PAGE, LONG, at) == LONG);
        for (long i = 0, v; i < LONG; i += 4096) {
            memcpy(&v, AREA + PAGE + i, sizeof v);
            assert(v == i && AREA[PAGE + i + 8] == 5 + positional && AREA[PAGE + i + 4095] == 5 + positional);
        }
    }
    assert(!close(fd));
}

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    area_map();
    memset(AREA, 0, AREA_SIZE);
    disk();
    graphics();
    area_unmap();
    assert(!rmdir("/mnt"));
    puts("gpucold ok");
}
