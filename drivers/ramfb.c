// ramfb through fw_cfg of QEMU.
#include <kernel/driver.h>

uintptr_t fb_base;
size_t fb_size = RAMFB_SIZE;
bool fb_uncached;
#define BE32 __builtin_bswap32
#define BE64 __builtin_bswap64

void fb_init(void)
{
    if (fb_base)
        return;
    fw_select(0x19);
    uint32_t count;
    fw_read(&count, 4);
    for (unsigned i = 0; i < BE32(count); i++) {
        struct {
            uint32_t size;
            uint16_t key, reserved;
            char name[56];
        } file;
        fw_read(&file, sizeof file);
        if (!same(file.name, "etc/ramfb"))
            continue;
        uintptr_t pa = alloc_frames(RAMFB_SIZE / PAGE_SIZE, 512);
        if (!pa)
            return;
        framebuffer_nc(pa);
        memset(direct(pa), 0, RAMFB_SIZE);
        struct __attribute__((packed)) {
            uint64_t address;
            uint32_t format, flags, width, height, stride;
        } cfg = {BE64(pa), BE32(0x34325258), 0, BE32(1024), BE32(768), BE32(4096)};
        volatile struct {
            uint32_t ctrl, len;
            uint64_t addr;
        } dma = {BE32(((unsigned)__builtin_bswap16(file.key) << 16) | 0x18), BE32(sizeof cfg),
                 BE64(physical(&cfg))};
        fw_dma(physical((void *)&dma));
        while (BE32(dma.ctrl) & ~1U) {
        }
        fw_select(__builtin_bswap16(file.key));
        fw_read(&cfg, sizeof cfg);
        if (!dma.ctrl && BE64(cfg.address) == pa && BE32(cfg.stride) == 4096) {
            fb_base = pa;
            fb_uncached = true;
        }
        return;
    }
}

int fb_ioctl(struct space *s, unsigned cmd, uintptr_t arg)
{
    if (fb_base && !fb_uncached)
        return gpu_fb_ioctl(s, cmd, arg);
    // fb_var_screeninfo consists entirely of 32-bit fields.
    static const unsigned mode[40] = {1024, 768, 1024, 768, 0,          0,         32, 0,
                                      16,   8,   0,    8,   8,          0,         0,  8,
                                      0,    0,   0,    0,   [22] = ~0U, [23] = ~0U};
    unsigned requested[40];
    struct {
        char id[16];
        unsigned long start;
        unsigned length, type, aux, visual;
        uint16_t xstep, ystep, wrap, pad;
        unsigned stride;
        unsigned long mmio;
        unsigned mmio_len, accel;
        uint16_t capabilities, reserved[2];
    } fixed = {.id = "ramfb", .start = fb_base, .length = RAMFB_SIZE, .visual = 2, .stride = 4096};
    switch (cmd) {
    case 0x4600:
        return copy_to_user(s, arg, mode, sizeof mode);
    case 0x4601:
        if (copy_from_user(s, requested, arg, sizeof requested))
            return -EFAULT;
        for (unsigned i = 0; i < 20; i++)
            if (requested[i] != mode[i])
                return -EINVAL;
        return requested[20] ? -EINVAL : 0;
    case 0x4602:
        return copy_to_user(s, arg, &fixed, sizeof fixed);
    case 0x4606:
    case 0x4611:
        return 0;
    default:
        return -ENOTTY;
    }
}
