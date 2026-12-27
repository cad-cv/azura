// Display changes and the hardware cursor of /dev/dri/card0. The runner is a
// VNC client that resizes the display and reads the cursor back.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static int card;
static int call(unsigned nr, void *data, unsigned size)
{
    return ioctl(card, 0xc0006400u | size << 16 | nr, data);
}

static void answer(void)
{
    char c;
    fflush(stdout);
    assert(read(0, &c, 1) == 1 && c == '\n');
}

struct mode {
    uint32_t clock;
    uint16_t h[5], v[5];
    uint32_t refresh, flags, type;
    char name[32];
};

static struct mode preferred(void)
{
    struct mode modes[16];
    struct {
        uint64_t encoders, modes, props, values;
        uint32_t mode_count, prop_count, encoder_count, encoder, id, type, type_id, state, mm[2], subpixel, pad;
    } c = {.id = 2, .modes = (uintptr_t)modes, .mode_count = 16};
    assert(!call(0xa7, &c, 80) && c.mode_count >= 5 && (modes[0].type & 8));
    return modes[0];
}

static uint32_t *make(unsigned w, unsigned h, uint32_t *handle, uint32_t *pitch)
{
    struct { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; } d = {h, w, 32, 0, 0, 0, 0};
    assert(!call(0xb2, &d, 32));
    struct { uint32_t handle, pad; uint64_t offset; } m = {d.handle, 0, 0};
    assert(!call(0xb3, &m, 16));
    uint32_t *p = mmap(NULL, d.size, 3, MAP_SHARED, card, m.offset);
    assert(p != MAP_FAILED);
    *handle = d.handle;
    *pitch = d.pitch;
    return p;
}

struct cursor { uint32_t flags, crtc; int32_t x, y; uint32_t width, height, handle; int32_t hot_x, hot_y; };

int main(void)
{
    card = open("/dev/dri/card0", O_RDWR);
    assert(card >= 0);
    alarm(20);
    struct mode m = preferred();
    assert(m.h[0] != 1600);
    puts("resize ready");
    fflush(stdout);
    while ((m = preferred()).h[0] != 1600)
        usleep(10000);
    assert(m.v[0] == 900 && !strcmp(m.name, "1600x900"));

    uint32_t handle, pitch, connector = 2;
    uint32_t *p = make(1600, 900, &handle, &pitch);
    for (unsigned y = 0; y < 900; y++)
        for (unsigned x = 0; x < 1600; x++)
            p[y * pitch / 4 + x] = (x * 7 + y * 13 + 8) * 0x010305 & 0xffffff;
    uint32_t fb[7] = {0, 1600, 900, pitch, 32, 24, handle};
    assert(!call(0xae, fb, 28));
    struct {
        uint64_t connectors;
        uint32_t count, id, fb, x, y, gamma, valid;
        struct mode mode;
    } set = {(uintptr_t)&connector, 1, 1, fb[0], 0, 0, 0, 1, m};
    assert(!call(0xa2, &set, 104));
    puts("show 8 1600 900");
    answer();

    uint32_t small, big;
    p = make(64, 64, &small, &pitch);
    make(128, 128, &big, &(uint32_t){0});
    for (unsigned y = 0; y < 64; y++)
        for (unsigned x = 0; x < 64; x++)
            p[y * 64 + x] = 0xff000055 | x << 16 | y << 8;
    struct cursor c = {1, 1, 0, 0, 64, 64, small, 3, 4};
    struct cursor wrong[] = {c, c, c, c, c};
    wrong[0].flags = 4;
    wrong[1].crtc = 2;
    wrong[2].handle = 99;
    wrong[3].handle = big;
    wrong[4].width = 128;
    static const int errors[] = {EINVAL, ENOENT, ENOENT, EINVAL, EINVAL};
    for (int i = 0; i < 5; i++)
        assert(call(0xbb, wrong + i, 36) < 0 && errno == errors[i]);
    assert(!call(0xbb, &c, 36));
    // The host keeps the picture, even when the handle is gone.
    assert(!call(0xb4, &small, 4));
    puts("cursor ready");
    answer();
    for (int i = 0; i < 200; i++) {
        c = (struct cursor){.flags = 2, .crtc = 1, .x = i - 20, .y = i};
        assert(!call(0xa3, &c, 28));
    }
    int master = card;
    card = open("/dev/dri/card0", O_RDWR);
    assert(call(0xa3, &c, 28) < 0 && errno == EACCES && !close(card));
    card = master;
    c = (struct cursor){.flags = 1, .crtc = 1};
    assert(!call(0xa3, &c, 28) && !close(card));
    puts("gpudisplay ok");
}
