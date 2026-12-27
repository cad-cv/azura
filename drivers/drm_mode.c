// KMS on one fixed pipeline: CRTC 1, connector 2, encoder 3, planes 4 and 5.
// Framebuffers wrap dumb buffers. The calls that are not atomic build a new
// state for drm_commit as well.
#include "drm.h"

enum { CRTC = DRM_CRTC, CONNECTOR = DRM_CONNECTOR, ENCODER = DRM_ENCODER, FIRST_FB = 16 };
#define FBS 32
static struct drm_fb fbs[FBS];

struct drm_fb *drm_fb_find(uint64_t id)
{
    struct drm_fb *f = &fbs[(id - FIRST_FB) % FBS];
    return id >= FIRST_FB && id < FIRST_FB + FBS && f->owner ? f : NULL;
}

unsigned drm_fb_id(struct drm_fb *f) { return f ? FIRST_FB + (f - fbs) : 0; }

static void number(char *out, unsigned n)
{
    char digits[8];
    unsigned used = 0;
    while (*out)
        out++;
    do
        digits[used++] = '0' + n % 10;
    while ((n /= 10) && used < sizeof digits);
    while (used)
        *out++ = digits[--used];
    *out = 0;
}

unsigned drm_modes(struct drm_modeinfo *out)
{
    static const uint16_t sizes[][2] = {{0, 0}, {1920, 1080}, {1280, 720}, {1024, 768},
                                        {800, 600}, {640, 480}};
    unsigned count = 0;
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        unsigned w = i ? sizes[i][0] : gpu.width, h = i ? sizes[i][1] : gpu.height;
        if (i && w == gpu.width && h == gpu.height)
            continue;
        struct drm_modeinfo m = {
            .clock = (w + 160) * (h + 30) * 60 / 1000, .hdisplay = w, .hsync_start = w + 48,
            .hsync_end = w + 80, .htotal = w + 160, .vdisplay = h, .vsync_start = h + 3,
            .vsync_end = h + 9, .vtotal = h + 30, .vrefresh = 60, .type = i ? 64 : 64 | 8};
        number(m.name, w);
        m.name[length(m.name)] = 'x';
        number(m.name, h);
        out[count++] = m;
    }
    return count;
}

int drm_list(struct space *s, uint64_t out, uint32_t *count, const void *items, unsigned n, unsigned size)
{
    unsigned room = *count;
    *count = n;
    return out && n && room >= n ? copy_to_user(s, out, items, n * size) : 0;
}

struct resources { uint64_t fbs, crtcs, connectors, encoders; uint32_t count[4], size[4]; };
static int resources(struct space *s, struct drm_client *c, struct resources *r)
{
    static const uint32_t ids[] = {CRTC, CONNECTOR, ENCODER};
    uint32_t mine[FBS], n = 0;
    for (unsigned i = 0; i < FBS; i++)
        if (fbs[i].owner == c)
            mine[n++] = FIRST_FB + i;
    r->size[0] = r->size[2] = 0;
    r->size[1] = r->size[3] = 8192;
    int err = drm_list(s, r->fbs, &r->count[0], mine, n, 4);
    err = err ? err : drm_list(s, r->crtcs, &r->count[1], ids, 1, 4);
    err = err ? err : drm_list(s, r->connectors, &r->count[2], ids + 1, 1, 4);
    return err ? err : drm_list(s, r->encoders, &r->count[3], ids + 2, 1, 4);
}

struct connector {
    uint64_t encoders, modes, props, values;
    uint32_t mode_count, prop_count, encoder_count, encoder, id, type, type_id;
    uint32_t connection, mm_width, mm_height, subpixel, pad;
};
static int connector(struct space *s, struct drm_client *client, struct connector *c)
{
    static const uint32_t encoder = ENCODER;
    struct drm_modeinfo all[DRM_MODES];
    if (c->id != CONNECTOR)
        return -ENOENT;
    c->encoder = ENCODER;
    c->type = 15; // virtual
    c->type_id = 1;
    c->connection = 1;
    c->mm_width = gpu.width * 254 / 960;
    c->mm_height = gpu.height * 254 / 960;
    c->subpixel = 1;
    int err = drm_list(s, c->modes, &c->mode_count, all, drm_modes(all), sizeof *all);
    err = err ? err : drm_object_props(s, client, CONNECTOR, c->props, c->values, &c->prop_count);
    return err ? err : drm_list(s, c->encoders, &c->encoder_count, &encoder, 1, 4);
}

static void drop_fb(struct drm_fb *f)
{
    drm_forget(f);
    f->owner = NULL;
    drm_unref(f->buffer);
}

struct crtc {
    uint64_t connectors;
    uint32_t connector_count, id, fb, x, y, gamma, valid;
    struct drm_modeinfo mode;
};
static int get_crtc(struct crtc *c)
{
    const struct drm_plane *p = &drm_state.plane[0];
    if (c->id != CRTC)
        return -ENOENT;
    c->fb = drm_fb_id(p->fb);
    c->x = p->src_x >> 16;
    c->y = p->src_y >> 16;
    c->gamma = 0;
    c->valid = drm_state.mode != NULL;
    memset(&c->mode, 0, sizeof c->mode);
    if (drm_state.mode)
        memcpy(&c->mode, drm_state.mode->data, sizeof c->mode);
    return 0;
}

static int set_crtc(struct space *s, struct drm_client *client, struct crtc *c)
{
    if (c->id != CRTC)
        return -ENOENT;
    if (!c->valid) {
        if (c->connector_count)
            return -EINVAL;
        drm_off();
        return 0;
    }
    uint32_t id, w = c->mode.hdisplay, h = c->mode.vdisplay;
    struct drm_state next = drm_state;
    struct drm_fb *f = c->fb == UINT32_MAX ? next.plane[0].fb : drm_fb_find(c->fb);
    if (!f)
        return -ENOENT;
    if (c->connector_count != 1 || !w || !h)
        return c->connector_count == 1 ? -ENOSPC : -EINVAL;
    if (copy_from_user(s, &id, c->connectors, 4))
        return -EFAULT;
    if (id != CONNECTOR)
        return -ENOENT;
    if (c->x > 8192 || c->y > 8192)
        return -ENOSPC;
    next.plane[0] = (struct drm_plane){.fb = f, .crtc = true, .w = w, .h = h, .src_x = c->x << 16,
                                       .src_y = c->y << 16, .src_w = w << 16, .src_h = h << 16};
    next.active = next.connected = true;
    if (!(next.mode = drm_blob_new(NULL, sizeof c->mode)))
        return -ENOMEM;
    memcpy(next.mode->data, &c->mode, sizeof c->mode);
    int err = drm_check(&next);
    err = err ? err : drm_commit(client, &next, DRM_PRIMARY, NULL, 0);
    drm_blob_put(next.mode);
    return err;
}

// plane, crtc, fb, flags, then the target and the source with height first
static int set_plane(struct drm_client *c, const uint32_t *v)
{
    if (v[0] != DRM_PRIMARY_PLANE && v[0] != DRM_CURSOR_PLANE)
        return -ENOENT;
    struct drm_state next = drm_state;
    struct drm_plane *p = &next.plane[v[0] == DRM_CURSOR_PLANE], was = *p;
    if (!v[2])
        *p = (struct drm_plane){0};
    else {
        struct drm_fb *f = drm_fb_find(v[2]);
        if (!f || v[1] != CRTC)
            return -ENOENT;
        *p = (struct drm_plane){f, true, v[4], v[5], was.hot_x, was.hot_y, v[6], v[7], v[8], v[9], v[11], v[10]};
    }
    int err = drm_check(&next);
    return err ? err : drm_commit(c, &next, v[0] == DRM_CURSOR_PLANE ? DRM_CURSOR : DRM_PRIMARY, NULL, 0);
}

static int get_plane(struct space *s, uint32_t *v)
{
    static const uint32_t formats[] = {0x34325258, 0x34325241};
    uint64_t out;
    if (v[0] != DRM_PRIMARY_PLANE && v[0] != DRM_CURSOR_PLANE)
        return -ENOENT;
    const struct drm_plane *p = &drm_state.plane[v[0] == DRM_CURSOR_PLANE];
    memcpy(&out, v + 6, 8);
    v[1] = p->crtc ? CRTC : 0;
    v[2] = drm_fb_id(p->fb);
    v[3] = 1; // possible CRTCs
    v[4] = 0; // gamma
    return drm_list(s, out, v + 5, formats, 2, 4);
}

static int add_fb(struct drm_client *c, uint32_t *id, unsigned w, unsigned h, unsigned pitch,
                  unsigned handle, unsigned format)
{
    struct drm_buffer *b = drm_handle(c, handle);
    if (!b)
        return -ENOENT;
    if (!w || !h || pitch != b->gpu.stride || w > pitch / 4 || h > b->gpu.height)
        return -EINVAL;
    for (unsigned i = 0; i < FBS; i++)
        if (!fbs[i].owner) {
            fbs[i] = (struct drm_fb){c, b, w, h, format};
            b->refs++;
            *id = FIRST_FB + i;
            return 0;
        }
    return -ENOMEM;
}

static int page_flip(struct drm_client *c, uint32_t *v)
{
    struct drm_fb *f = drm_fb_find(v[1]);
    if (v[0] != CRTC || !f)
        return -ENOENT;
    if (v[2] & ~1U || v[3])
        return -EINVAL;
    struct drm_state next = drm_state;
    if (drm_flip_pending() || !next.active || !next.plane[0].fb)
        return drm_flip_pending() ? -EBUSY : -EINVAL;
    next.plane[0].fb = f;
    int err = drm_check(&next);
    uint64_t user;
    memcpy(&user, v + 4, 8);
    return err ? err : drm_commit(c, &next, DRM_PRIMARY | DRM_TRACK | (v[2] & 1 ? DRM_EVENT : 0), NULL, user);
}

static int dirty_fb(struct space *s, uint32_t *v)
{
    struct drm_fb *f = drm_fb_find(v[0]);
    uint64_t clips;
    memcpy(&clips, v + 4, 8);
    if (!f)
        return -ENOENT;
    if (v[3] > 256 || (v[3] && !clips))
        return -EINVAL;
    struct rect r = {0, 0, f->width, f->height};
    for (unsigned i = 0, left = ~0U, top = ~0U, right = 0, bottom = 0; i < v[3]; i++) {
        uint16_t c[4]; // x1, y1, x2, y2
        if (copy_from_user(s, c, clips + i * 8, 8))
            return -EFAULT;
        left = c[0] < left ? c[0] : left;
        top = c[1] < top ? c[1] : top;
        right = c[2] > right ? c[2] : right;
        bottom = c[3] > bottom ? c[3] : bottom;
        if (right > f->width || bottom > f->height || left >= right || top >= bottom)
            return -EINVAL;
        r = (struct rect){left, top, right - left, bottom - top};
    }
    if (f != drm_state.plane[0].fb || !drm_state.active)
        return 0; // copied once it is shown
    return gpu_flush(&f->buffer->gpu, r, false, 0) ? 0 : -EIO;
}

int drm_mode_call(struct space *s, struct drm_client *c, unsigned nr, void *data)
{
    uint32_t *v = data;
    bool changes = nr == 0xa2 || nr == 0xa3 || nr == 0xb0 || nr == 0xb1 || nr == 0xbb ||
                   nr == 0xab || nr == 0xb7 || nr == 0xba;
    if (changes && drm_master != c)
        return -EACCES;
    switch (nr) {
    case 0xa0: return resources(s, c, data);
    case 0xa1: return get_crtc(data);
    case 0xa2: return set_crtc(s, c, data);
    case 0xa3: case 0xbb: return drm_cursor(c, data, nr == 0xbb);
    case 0xa4: case 0xa5: return -ENOSYS; // no gamma table
    case 0xa6:
        if (v[0] != ENCODER)
            return -ENOENT;
        v[1] = 5; // virtual
        v[2] = CRTC;
        v[3] = 1;
        v[4] = 0;
        return 0;
    case 0xa7: return connector(s, c, data);
    case 0xaa: case 0xab: case 0xb9: case 0xba: return drm_prop_call(s, c, nr, data);
    case 0xac: case 0xbd: case 0xbe: return drm_blob_call(s, c, nr, data);
    case 0xad: {
        struct drm_fb *f = drm_fb_find(v[0]);
        if (!f)
            return -ENOENT;
        uint32_t info[6] = {f->width, f->height, f->buffer->gpu.stride, 32, 24, 0};
        memcpy(v + 1, info, sizeof info);
        return 0;
    }
    case 0xae:
        if (v[4] != 32 || (v[5] != 24 && v[5] != 32))
            return -EINVAL;
        return add_fb(c, v, v[1], v[2], v[3], v[6], 0x34325258);
    case 0xb8:
        if (v[3] != 0x34325258 && v[3] != 0x34325241) // XR24, AR24
            return -EINVAL;
        if (v[4] || v[13])
            return -EINVAL;
        return add_fb(c, v, v[1], v[2], v[9], v[5], v[3]);
    case 0xaf: {
        struct drm_fb *f = drm_fb_find(v[0]);
        if (!f || f->owner != c)
            return -ENOENT;
        drop_fb(f);
        return 0;
    }
    case 0xb0: return page_flip(c, v);
    case 0xb1: return dirty_fb(s, v);
    case 0xb5: { // the primary and cursor planes only show up on request
        static const uint32_t planes[] = {DRM_PRIMARY_PLANE, DRM_CURSOR_PLANE};
        return drm_list(s, *(uint64_t *)data, v + 2, planes, c->planes ? 2 : 0, 4);
    }
    case 0xb6: return get_plane(s, v);
    case 0xb7: return set_plane(c, v);
    default: return -EINVAL;
    }
}

void drm_mode_close(struct drm_client *c)
{
    for (unsigned i = 0; i < FBS; i++)
        if (fbs[i].owner == c)
            drop_fb(fbs + i);
    drm_commit_close(c);
    drm_prop_close(c);
}
