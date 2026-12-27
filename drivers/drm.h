// DRM state shared by drm.c (clients, buffers), drm_event.c (refreshes),
// drm_cursor.c, drm_mode.c (KMS objects), drm_commit.c (what is shown),
// drm_prop.c (properties, atomic) and drm_prime.c (sharing).
#pragma once
#include "gpu.h"

#define DRM_BUFFERS 32
#define DRM_CLIENTS 8
#define DRM_EVENTS 16
#define DRM_SPAN 28 // each buffer owns 256 MiB of mmap offsets
struct drm_client {
    bool open, planes, atomic; // capabilities it asked for
    struct edges edges;
    struct { uint32_t type, length; uint64_t user; uint32_t sec, usec, sequence, crtc; } events[DRM_EVENTS];
    unsigned head, tail;
    unsigned promised; // events to come, which have their room already
    struct { uint64_t frame, user; } waits[8]; // zero frame in a free entry
};

struct drm_buffer {
    struct gpu_buffer gpu;
    unsigned refs; // one per handle, framebuffer and dma-buf
    unsigned clients; // that have a handle, by index
};
struct drm_fb {
    struct drm_client *owner; // NULL in a free entry
    struct drm_buffer *buffer;
    unsigned width, height, format;
};
struct drm_modeinfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh, flags, type;
    char name[32];
};
_Static_assert(sizeof(struct drm_modeinfo) == 68, "drm_mode_modeinfo");
#define DRM_MODES 6
unsigned drm_modes(struct drm_modeinfo *); // fills in at most DRM_MODES
struct drm_blob {
    struct drm_client *owner; // NULL once it was destroyed, or never had one
    unsigned refs, length;
    void *data;
};
struct drm_plane {
    struct drm_fb *fb;
    bool crtc; // both or neither
    int32_t x, y, hot_x, hot_y;
    uint32_t w, h, src_x, src_y, src_w, src_h; // the source in 16.16
};
struct drm_state {
    bool active, connected;
    struct drm_blob *mode; // NULL while the console has the screen
    struct drm_plane plane[2]; // primary, cursor
};
enum { DRM_CRTC = 1, DRM_CONNECTOR, DRM_ENCODER, DRM_PRIMARY_PLANE, DRM_CURSOR_PLANE };
extern struct drm_state drm_state;
int drm_check(const struct drm_state *);
// Show a checked state. The first bits say which planes were touched. TRACK
// makes the commit pending until its refresh, EVENT reports that as well.
enum { DRM_PRIMARY = 1, DRM_CURSOR = 2, DRM_MOVE = 4, DRM_TRACK = 8, DRM_EVENT = 16 };
int drm_commit(struct drm_client *, const struct drm_state *, unsigned how, const struct rect *damage, uint64_t user);
bool drm_flip_pending(void);
uint64_t drm_flip_number(void);
void drm_off(void);
void drm_forget(struct drm_fb *);
void drm_commit_close(struct drm_client *);
struct drm_blob *drm_blob_new(struct drm_client *, unsigned size);
void drm_blob_put(struct drm_blob *);
int drm_blob_call(struct space *, struct drm_client *, unsigned nr, uint64_t *);
int drm_prop_call(struct space *, struct drm_client *, unsigned nr, uint64_t *);
int drm_object_props(struct space *, struct drm_client *, unsigned object, uint64_t ids, uint64_t values,
                     uint32_t *count);
int drm_atomic(struct task *, struct drm_client *, uint64_t *);
void drm_prop_close(struct drm_client *);
struct drm_fb *drm_fb_find(uint64_t id);
unsigned drm_fb_id(struct drm_fb *);
// Lists are copied when the caller left enough room, the count always is.
int drm_list(struct space *, uint64_t out, uint32_t *count, const void *items, unsigned n, unsigned size);
void drm_prime_init(void);
int drm_prime_call(struct task *, struct drm_client *, unsigned nr, uint32_t *);
unsigned drm_open_handle(struct drm_client *, struct drm_buffer *);
size_t drm_offset(struct drm_buffer *); // of its mapping
uintptr_t drm_page(size_t offset);
void drm_pause(struct task *); // until something happens or a refresh passed
void drm_wake(void);
extern struct drm_client drm_clients[DRM_CLIENTS], *drm_master;
struct drm_buffer *drm_handle(struct drm_client *, unsigned handle);
void drm_unref(struct drm_buffer *);
bool drm_promise(struct drm_client *); // room for one drm_post
void drm_post(struct drm_client *, uint64_t user, unsigned type);
int drm_wait_vblank(struct task *, struct drm_client *, uint64_t *);
long drm_read(struct task *, struct file *, uintptr_t, size_t, long *, bool partial);
int drm_events(struct file *);
void drm_event_tick(void);
int drm_cursor(struct drm_client *, const uint32_t *, bool hot);
void drm_cursor_show(struct drm_client *, struct drm_buffer *, uint32_t x, uint32_t y, uint32_t hot_x, uint32_t hot_y,
                     bool move);
void drm_cursor_close(struct drm_client *);
uint64_t drm_sequence(void);
// Mode setting calls, 0xa0 to 0xbf. data is the kernel copy of the argument.
int drm_mode_call(struct space *, struct drm_client *, unsigned nr, void *data);
void drm_mode_close(struct drm_client *);
