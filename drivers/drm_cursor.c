// Hardware cursor of the only CRTC. drm_cursor serves the CURSOR ioctls with a
// 64x64 dumb buffer, which stays referenced while the host shows it.
#include "drm.h"

#define SIDE 64
static struct {
    struct drm_client *client;
    struct drm_buffer *buffer; // NULL when hidden
    uint32_t x, y, hot_x, hot_y;
} cursor;

static bool send(bool move)
{
    return gpu_cursor(cursor.buffer ? cursor.buffer->gpu.resource : 0, cursor.x, cursor.y,
                      cursor.hot_x, cursor.hot_y, move);
}

static void replace(struct drm_buffer *b)
{
    struct drm_buffer *old = cursor.buffer;
    if (b)
        b->refs++;
    cursor.buffer = b;
    send(false);
    if (old)
        drm_unref(old);
}

// From the cursor plane of an atomic commit. move leaves the picture alone.
void drm_cursor_show(struct drm_client *c, struct drm_buffer *b, uint32_t x, uint32_t y,
                     uint32_t hot_x, uint32_t hot_y, bool move)
{
    cursor.x = x;
    cursor.y = y;
    if (move && cursor.buffer == b) {
        send(true);
        return;
    }
    cursor.client = c;
    cursor.hot_x = hot_x < SIDE ? hot_x : 0;
    cursor.hot_y = hot_y < SIDE ? hot_y : 0;
    if (b)
        gpu_upload(&b->gpu);
    replace(b);
}

// flags, crtc, x, y, width, height, handle and in the second version the hot
// spot. Flag 1 sets the picture, 2 the position.
int drm_cursor(struct drm_client *c, const uint32_t *v, bool hot)
{
    if (!v[0] || (v[0] & ~3U))
        return -EINVAL;
    if (v[1] != 1)
        return -ENOENT;
    struct drm_buffer *b = NULL;
    if ((v[0] & 1) && v[6]) {
        b = drm_handle(c, v[6]);
        if (!b)
            return -ENOENT;
        if (v[4] != SIDE || v[5] != SIDE || b->gpu.width != SIDE || b->gpu.height != SIDE)
            return -EINVAL;
        if (!gpu_upload(&b->gpu))
            return -EIO;
    }
    if (v[0] & 2) {
        cursor.x = v[2];
        cursor.y = v[3];
    }
    if (v[0] & 1) {
        cursor.client = c;
        drm_state.plane[1] = (struct drm_plane){0}; // no longer what the plane shows
        cursor.hot_x = hot && v[7] < SIDE ? v[7] : 0;
        cursor.hot_y = hot && v[8] < SIDE ? v[8] : 0;
        replace(b);
    } else if (!send(true))
        return -EIO;
    return 0;
}

void drm_cursor_close(struct drm_client *c)
{
    if (cursor.client != c)
        return;
    cursor.client = NULL;
    if (cursor.buffer)
        replace(NULL);
}
