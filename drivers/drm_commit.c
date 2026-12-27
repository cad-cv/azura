// The state of the display: one CRTC with a primary and a cursor plane. Every
// change is a complete new state, which drm_check validates and drm_commit
// shows. Tracked commits end on the next 60 Hz boundary after the host has the
// frame, reported by drm_tick.
#include "drm.h"

struct drm_state drm_state;
static struct {
    struct drm_client *client; // NULL when idle
    uint64_t user, frame;      // refresh that completes it
    bool event, flushed;
} flip;
static uint64_t flips;

static const struct drm_modeinfo *mode_of(const struct drm_state *s)
{
    return s->mode->data;
}

static bool lit(const struct drm_state *s)
{
    return s->mode && s->active && s->plane[0].fb;
}

int drm_check(const struct drm_state *s)
{
    if ((s->mode != NULL) != s->connected || (s->active && !s->mode))
        return -EINVAL;
    for (unsigned i = 0; i < 2; i++) {
        const struct drm_plane *p = &s->plane[i];
        if ((p->fb != NULL) != p->crtc)
            return -EINVAL;
        if (!p->fb)
            continue;
        if (!s->mode || ((p->src_x | p->src_y | p->src_w | p->src_h) & 0xffff))
            return -EINVAL;
        if ((uint64_t)p->src_x + p->src_w > (uint64_t)p->fb->width << 16 ||
            (uint64_t)p->src_y + p->src_h > (uint64_t)p->fb->height << 16)
            return -ENOSPC;
        if (p->w != p->src_w >> 16 || p->h != p->src_h >> 16)
            return -ERANGE; // no scaling
        // The host shows a whole screen and a 64x64 cursor, nothing in between.
        if (i ? p->w != 64 || p->h != 64 || p->fb->buffer->gpu.width != 64 || p->fb->buffer->gpu.height != 64
              : p->x || p->y || p->w != mode_of(s)->hdisplay || p->h != mode_of(s)->vdisplay)
            return -EINVAL;
    }
    return 0;
}

static struct rect visible(const struct drm_state *s)
{
    const struct drm_plane *p = &s->plane[0];
    return (struct rect){p->src_x >> 16, p->src_y >> 16, p->w, p->h};
}

static struct rect overlap(struct rect a, struct rect b)
{
    uint32_t left = a.x > b.x ? a.x : b.x, top = a.y > b.y ? a.y : b.y;
    uint32_t right = a.x + a.width < b.x + b.width ? a.x + a.width : b.x + b.width;
    uint32_t bottom = a.y + a.height < b.y + b.height ? a.y + a.height : b.y + b.height;
    return right > left && bottom > top ? (struct rect){left, top, right - left, bottom - top} : (struct rect){0};
}

bool drm_flip_pending(void) { return flip.client; }
uint64_t drm_flip_number(void) { return flips; }

int drm_commit(struct drm_client *c, const struct drm_state *next, unsigned how,
               const struct rect *damage, uint64_t user)
{
    struct drm_state old = drm_state;
    bool will = lit(next), was = lit(&old), track = (how & (DRM_TRACK | DRM_EVENT)) && next->active;
    struct rect r = {0}, before = {0};
    if (will)
        r = visible(next);
    if (was)
        before = visible(&old);
    bool same = was && will && old.plane[0].fb == next->plane[0].fb && !memcmp(&r, &before, sizeof r);
    bool send = will && (!same || (how & DRM_PRIMARY));
    if ((how & DRM_EVENT) && !next->active)
        return -EINVAL;
    if ((how & DRM_EVENT) && !drm_promise(c))
        return -ENOMEM;
    if (send && same && damage) {
        r = overlap(r, *damage);
        send = r.width;
    }
    // Before the flush, since the cursor's upload below may already see it done.
    if (track) {
        flips++;
        flip.flushed = !send;
    }
    if (send && !gpu_flush(&next->plane[0].fb->buffer->gpu, r, !same, track ? flips : 0)) {
        if (how & DRM_EVENT)
            c->promised--;
        return -EIO;
    }
    if (next->mode)
        next->mode->refs++;
    drm_state = *next;
    drm_active = next->mode;
    if (!next->mode && old.mode)
        gpu_fb_show(); // the console takes over
    else if (next->mode && !will && (was || !old.mode))
        gpu_blank();
    if (old.mode)
        drm_blob_put(old.mode);
    const struct drm_plane *p = &next->plane[1];
    if (how & (DRM_CURSOR | DRM_MOVE))
        drm_cursor_show(c, p->fb ? p->fb->buffer : NULL, p->x, p->y, p->hot_x, p->hot_y, !(how & DRM_CURSOR));
    if (track) {
        flip.client = c;
        flip.event = how & DRM_EVENT;
        flip.user = user;
        flip.frame = drm_sequence() + 1;
    }
    return 0;
}

void drm_flushed(uint64_t token)
{
    flip.flushed |= token == flips;
}

void drm_tick(void)
{
    drm_event_tick();
    if (!flip.client || !flip.flushed || drm_sequence() < flip.frame)
        return;
    struct drm_client *c = flip.client;
    flip.client = NULL;
    if (flip.event)
        drm_post(c, flip.user, 2);
    drm_wake();
}

void drm_off(void)
{
    struct drm_state none = {0};
    drm_commit(NULL, &none, drm_state.plane[1].fb ? DRM_CURSOR : 0, NULL, 0);
}

// Nobody may show a framebuffer that is going away.
void drm_forget(struct drm_fb *f)
{
    struct drm_state next = drm_state;
    if (next.plane[0].fb == f) {
        drm_off();
    } else if (next.plane[1].fb == f) {
        next.plane[1] = (struct drm_plane){0};
        drm_commit(NULL, &next, DRM_CURSOR, NULL, 0);
    }
}

void drm_commit_close(struct drm_client *c)
{
    if (flip.client == c)
        flip.client = NULL;
    drm_wake();
}
