// /dev/fb0 on virtio-gpu. The device shows a copy, so gpu_fb_tick sends the
// frame at 33 Hz while somebody maps it, and after writes. FBIOPUT_VSCREENINFO
// changes the resolution within the memory reserved at boot.
#include "gpu.h"

#define MOST (1920 * 1200 * 4UL)
static struct gpu_buffer screen;
static bool dirty, blank;

bool gpu_fb_init(void)
{
    if (fb_base) // ramfb came first
        return false;
    uintptr_t pa = alloc_frames((MOST + PAGE_SIZE - 1) / PAGE_SIZE, 512);
    if (!pa)
        return false;
    memset(direct(pa), 0, MOST);
    screen = (struct gpu_buffer){.width = 1024, .height = 768, .stride = 4096, .format = 2,
                                 .pages = (MOST + PAGE_SIZE - 1) / PAGE_SIZE, .base = pa};
    if (!gpu_attach(&screen)) {
        screen.resource = 0;
        return false;
    }
    fb_base = pa;
    fb_size = screen.pages * PAGE_SIZE;
    gpu_fb_show();
    return true;
}

static struct rect whole(void)
{
    return (struct rect){0, 0, screen.width, screen.height};
}

void gpu_fb_show(void)
{
    if (!screen.resource || blank)
        gpu_blank();
    else
        gpu_flush(&screen, whole(), true, 0);
}

void gpu_fb_dirty(void) { dirty = true; }

static bool mapped(void)
{
    for (size_t i = 0; i < screen.pages; i++)
        if (page_refs(fb_base + i * PAGE_SIZE) > 1)
            return true;
    return false;
}

void gpu_fb_tick(void)
{
    static unsigned ticks;
    if (!screen.resource || drm_active || blank || ++ticks % 3 || gpu_busy())
        return;
    bool now = mapped();
    if (now || dirty)
        gpu_flush(&screen, whole(), false, 0);
    dirty = now; // once more after the last unmap
}

static int set_mode(const unsigned *want, bool test)
{
    unsigned w = want[0], h = want[1];
    if (w < 64 || h < 64 || w > 8192 || h > 8192 || w % 8 || (size_t)w * h * 4 > MOST ||
        want[2] > w || want[3] > h || want[4] || want[5] || want[6] != 32 || want[7])
        return -EINVAL;
    if (test || (w == screen.width && h == screen.height))
        return 0;
    struct gpu_buffer next = screen;
    next.width = w;
    next.height = h;
    next.stride = w * 4;
    if (!gpu_attach(&next))
        return -ENOMEM;
    struct gpu_buffer old = screen;
    screen = next;
    if (!drm_active)
        gpu_fb_show();
    gpu_detach(&old);
    return 0;
}

int gpu_fb_ioctl(struct space *s, unsigned cmd, uintptr_t arg)
{
    unsigned mode[40] = {screen.width, screen.height, screen.width, screen.height,
                         [6] = 32, [8] = 16, 8, [11] = 8, 8, [15] = 8,
                         [22] = gpu.width * 254 / 960, gpu.height * 254 / 960};
    struct {
        char id[16];
        unsigned long start;
        unsigned length, type, aux, visual;
        uint16_t xstep, ystep, wrap, pad;
        unsigned stride;
        unsigned long mmio;
        unsigned mmio_len, accel;
        uint16_t capabilities, reserved[2];
    } fixed = {.id = "virtio_gpu", .start = fb_base, .length = fb_size, .visual = 2,
               .stride = screen.stride};
    switch (cmd) {
    case 0x4600:
        return copy_to_user(s, arg, mode, sizeof mode);
    case 0x4601: {
        unsigned want[40];
        if (copy_from_user(s, want, arg, sizeof want))
            return -EFAULT;
        int err = set_mode(want, (want[21] & 15) == 2); // FB_ACTIVATE_TEST
        if (err)
            return err;
        mode[0] = mode[2] = want[0];
        mode[1] = mode[3] = want[1];
        return copy_to_user(s, arg, mode, sizeof mode);
    }
    case 0x4602:
        return copy_to_user(s, arg, &fixed, sizeof fixed);
    case 0x4606: // pan, there is only one page
        return 0;
    case 0x4611:
        blank = arg != 0;
        if (!drm_active)
            gpu_fb_show();
        return 0;
    default:
        return -ENOTTY;
    }
}
