// virtio-gpu 2D. gpu.c owns the queue and host resources, gpu_fb.c puts
// /dev/fb0 on top, drm.c exposes dumb buffers through /dev/dri/card0.
#pragma once
#include <kernel/driver.h>

struct gpu_buffer {
    unsigned width, height, stride, format, resource;
    size_t pages;
    uintptr_t *frames; // NULL for one contiguous run at base
    uintptr_t base;
};
struct rect { uint32_t x, y, width, height; };
extern struct gpu_state {
    bool present;
    unsigned width, height; // what the display prefers
    unsigned changes;       // counts display events
} gpu;
bool gpu_attach(struct gpu_buffer *);  // create the host resource
void gpu_detach(struct gpu_buffer *);
void gpu_blank(void); // no scanout
// Copy a rectangle to the host and show it. A nonzero token goes to
// drm_flushed from the interrupt.
bool gpu_flush(const struct gpu_buffer *, struct rect, bool flip, uint64_t token);
bool gpu_upload(const struct gpu_buffer *); // all of it, before it returns
bool gpu_cursor(unsigned resource, uint32_t x, uint32_t y, uint32_t hot_x, uint32_t hot_y, bool move);
bool gpu_busy(void);
bool gpu_fb_init(void);
void gpu_fb_show(void); // scan out the console again
void gpu_fb_tick(void);
struct virtio;
void gpu_cursor_init(struct virtio *);
void drm_init(void);
void drm_hotplug(void);
void drm_flushed(uint64_t token);
void drm_tick(void);
extern bool drm_active; // a client owns the scanout
