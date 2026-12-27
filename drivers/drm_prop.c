// Properties of the KMS objects, the blobs they refer to and the atomic call,
// which sets any number of them on a copy of the state and commits that.
#include "drm.h"

#define ATOMIC (1U << 31)
enum { RANGE = 2, IMMUTABLE = 4, ENUM = 8, BLOB = 16, OBJECT = 64, SIGNED = 128 };
enum { CRTC_TYPE = 0xcccccccc, CONNECTOR_TYPE = 0xc0c0c0c0, PLANE_TYPE = 0xeeeeeeee, FB_TYPE = 0xfbfbfbfb };
enum { FIRST = 100, TYPE_ = FIRST, FB_ID, CRTC_ID, SRC_X, SRC_Y, SRC_W, SRC_H, CRTC_X, CRTC_Y, CRTC_W, CRTC_H,
       DAMAGE, HOT_X, HOT_Y, ACTIVE, MODE_ID, DPMS, LAST };
static const struct {
    const char *name;
    uint32_t flags;
    uint64_t low, high; // or the object type
} props[] = {
    {"type", ENUM | IMMUTABLE, 0, 0},
    {"FB_ID", OBJECT | ATOMIC, FB_TYPE, 0},
    {"CRTC_ID", OBJECT | ATOMIC, CRTC_TYPE, 0},
    {"SRC_X", RANGE | ATOMIC, 0, UINT32_MAX},
    {"SRC_Y", RANGE | ATOMIC, 0, UINT32_MAX},
    {"SRC_W", RANGE | ATOMIC, 0, UINT32_MAX},
    {"SRC_H", RANGE | ATOMIC, 0, UINT32_MAX},
    {"CRTC_X", SIGNED | ATOMIC, INT32_MIN, INT32_MAX},
    {"CRTC_Y", SIGNED | ATOMIC, INT32_MIN, INT32_MAX},
    {"CRTC_W", RANGE | ATOMIC, 0, INT32_MAX},
    {"CRTC_H", RANGE | ATOMIC, 0, INT32_MAX},
    {"FB_DAMAGE_CLIPS", BLOB | ATOMIC, 0, 0},
    {"HOTSPOT_X", SIGNED | ATOMIC, INT32_MIN, INT32_MAX},
    {"HOTSPOT_Y", SIGNED | ATOMIC, INT32_MIN, INT32_MAX},
    {"ACTIVE", RANGE | ATOMIC, 0, 1},
    {"MODE_ID", BLOB | ATOMIC, 0, 0},
    {"DPMS", ENUM, 0, 0},
};
static const unsigned char on_crtc[] = {ACTIVE, MODE_ID, 0}, on_connector[] = {CRTC_ID, DPMS, 0},
    on_primary[] = {TYPE_, FB_ID, CRTC_ID, SRC_X, SRC_Y, SRC_W, SRC_H, CRTC_X, CRTC_Y, CRTC_W, CRTC_H, DAMAGE, 0},
    on_cursor[] = {TYPE_, FB_ID, CRTC_ID, SRC_X, SRC_Y, SRC_W, SRC_H, CRTC_X, CRTC_Y, CRTC_W, CRTC_H, HOT_X, HOT_Y, 0};

// Blobs. The creator holds one reference and the shown state another.
#define BLOBS 32
#define FIRST_BLOB 64
static struct drm_blob blobs[BLOBS];

struct drm_blob *drm_blob_new(struct drm_client *c, unsigned size)
{
    for (struct drm_blob *b = blobs; b < blobs + BLOBS; b++)
        if (!b->refs) {
            void *data = kmalloc(size);
            if (!data)
                return NULL;
            *b = (struct drm_blob){c, 1, size, data};
            return b;
        }
    return NULL;
}

void drm_blob_put(struct drm_blob *b)
{
    if (!--b->refs)
        kfree(b->data);
}

static struct drm_blob *find_blob(uint64_t id)
{
    return id >= FIRST_BLOB && id < FIRST_BLOB + BLOBS && blobs[id - FIRST_BLOB].refs ? &blobs[id - FIRST_BLOB] : NULL;
}

int drm_blob_call(struct space *s, struct drm_client *c, unsigned nr, uint64_t *d)
{
    uint32_t *v = (uint32_t *)d;
    struct drm_blob *b;
    if (nr == 0xac) { // GETPROPBLOB: id, length, data
        if (!(b = find_blob(v[0])))
            return -ENOENT;
        unsigned room = v[1];
        v[1] = b->length;
        return room == b->length && copy_to_user(s, d[1], b->data, room) ? -EFAULT : 0;
    }
    if (nr == 0xbe) { // DESTROYPROPBLOB
        if (!(b = find_blob(v[0])))
            return -ENOENT;
        if (b->owner != c)
            return -EPERM;
        b->owner = NULL;
        drm_blob_put(b);
        return 0;
    }
    if (!v[2] || v[2] > PAGE_SIZE) // CREATEPROPBLOB: data, length, id
        return -EINVAL;
    if (!(b = drm_blob_new(c, v[2])))
        return -ENOMEM;
    if (copy_from_user(s, b->data, d[0], v[2])) {
        drm_blob_put(b);
        return -EFAULT;
    }
    v[3] = FIRST_BLOB + (b - blobs);
    return 0;
}

static const unsigned char *props_of(unsigned object)
{
    switch (object) {
    case DRM_CRTC: return on_crtc;
    case DRM_CONNECTOR: return on_connector;
    case DRM_PRIMARY_PLANE: return on_primary;
    case DRM_CURSOR_PLANE: return on_cursor;
    default: return NULL;
    }
}

static bool has(unsigned object, unsigned prop)
{
    const unsigned char *p = props_of(object);
    while (p && *p && *p != prop)
        p++;
    return p && *p;
}

static uint64_t get(const struct drm_state *s, unsigned object, unsigned prop)
{
    const struct drm_plane *p = &s->plane[object == DRM_CURSOR_PLANE];
    switch (prop) {
    case TYPE_: return object == DRM_PRIMARY_PLANE ? 1 : 2;
    case FB_ID: return drm_fb_id(p->fb);
    case CRTC_ID: return (object == DRM_CONNECTOR ? s->connected : p->crtc) ? DRM_CRTC : 0;
    case SRC_X: return p->src_x;
    case SRC_Y: return p->src_y;
    case SRC_W: return p->src_w;
    case SRC_H: return p->src_h;
    case CRTC_X: return (int64_t)p->x;
    case CRTC_Y: return (int64_t)p->y;
    case CRTC_W: return p->w;
    case CRTC_H: return p->h;
    case HOT_X: return (int64_t)p->hot_x;
    case HOT_Y: return (int64_t)p->hot_y;
    case ACTIVE: return s->active;
    case MODE_ID: return s->mode ? FIRST_BLOB + (s->mode - blobs) : 0;
    case DPMS: return s->active ? 0 : 3; // on, off
    default: return 0;
    }
}

struct change {
    struct drm_state next;
    unsigned how;
    bool damaged;
    struct rect damage;
};

static int set_damage(struct change *n, uint64_t id)
{
    struct drm_blob *b = find_blob(id);
    n->damaged = false;
    if (!id)
        return 0;
    if (!b || b->length % 16)
        return -EINVAL;
    const int32_t *r = b->data; // x1, y1, x2, y2
    int32_t left = INT32_MAX, top = INT32_MAX, right = 0, bottom = 0;
    for (unsigned i = 0; i < b->length / 16; i++, r += 4) {
        if (r[0] < 0 || r[1] < 0 || r[2] < r[0] || r[3] < r[1])
            return -EINVAL;
        left = r[0] < left ? r[0] : left;
        top = r[1] < top ? r[1] : top;
        right = r[2] > right ? r[2] : right;
        bottom = r[3] > bottom ? r[3] : bottom;
    }
    n->damaged = true;
    n->damage = (struct rect){left, top, right - left, bottom - top};
    return 0;
}

static int set(struct change *n, unsigned object, unsigned prop, uint64_t v)
{
    struct drm_plane *p = &n->next.plane[object == DRM_CURSOR_PLANE];
    if (!props_of(object) || !has(object, prop))
        return -ENOENT;
    uint32_t flags = props[prop - FIRST].flags;
    if ((flags & IMMUTABLE) || ((flags & RANGE) && v > props[prop - FIRST].high) ||
        ((flags & SIGNED) && (int64_t)v != (int32_t)v))
        return -EINVAL;
    if (object == DRM_PRIMARY_PLANE)
        n->how |= DRM_PRIMARY;
    if (object == DRM_CURSOR_PLANE)
        n->how |= prop == CRTC_X || prop == CRTC_Y ? DRM_MOVE : DRM_CURSOR;
    switch (prop) {
    case FB_ID:
        p->fb = drm_fb_find(v);
        return v && !p->fb ? -EINVAL : 0;
    case CRTC_ID:
        if (v && v != DRM_CRTC)
            return -EINVAL;
        *(object == DRM_CONNECTOR ? &n->next.connected : &p->crtc) = v;
        return 0;
    case SRC_X: p->src_x = v; return 0;
    case SRC_Y: p->src_y = v; return 0;
    case SRC_W: p->src_w = v; return 0;
    case SRC_H: p->src_h = v; return 0;
    case CRTC_X: p->x = v; return 0;
    case CRTC_Y: p->y = v; return 0;
    case CRTC_W: p->w = v; return 0;
    case CRTC_H: p->h = v; return 0;
    case HOT_X: p->hot_x = v; return 0;
    case HOT_Y: p->hot_y = v; return 0;
    case DAMAGE: return set_damage(n, v);
    case ACTIVE: n->next.active = v; return 0;
    case DPMS:
        if (v > 3)
            return -EINVAL;
        n->next.active = !v && n->next.mode;
        return 0;
    case MODE_ID: {
        struct drm_blob *b = find_blob(v);
        const struct drm_modeinfo *m = b ? b->data : NULL;
        if (v && (!b || b->length != sizeof *m || !m->hdisplay || !m->vdisplay))
            return -EINVAL;
        n->next.mode = b;
        return 0;
    }
    }
    return -EINVAL;
}

static int get_property(struct space *s, uint64_t *d)
{
    static const char *const types[] = {"Overlay", "Primary", "Cursor"}, *const power[] = {"On", "Standby", "Suspend",
                                                                                           "Off"};
    uint32_t *v = (uint32_t *)d; // values, enums, id, flags, name, counts
    unsigned id = v[4];
    if (id < FIRST || id >= LAST)
        return -ENOENT;
    uint32_t flags = props[id - FIRST].flags;
    v[5] = flags;
    memset(v + 6, 0, 32);
    memcpy(v + 6, props[id - FIRST].name, length(props[id - FIRST].name));
    uint64_t values[4] = {props[id - FIRST].low, props[id - FIRST].high, 2, 3};
    unsigned count = flags & (RANGE | SIGNED) ? 2 : flags & OBJECT ? 1 : id == TYPE_ ? 3 : flags & ENUM ? 4 : 0;
    struct { uint64_t value; char name[32]; } names[4] = {0};
    for (unsigned i = 0; (flags & ENUM) && i < count; i++) {
        const char *name = id == TYPE_ ? types[i] : power[i];
        names[i].value = values[i] = i;
        memcpy(names[i].name, name, length(name));
    }
    int err = drm_list(s, d[0], v + 14, values, count, 8);
    return err ? err : drm_list(s, d[1], v + 15, names, flags & ENUM ? count : 0, sizeof *names);
}

// For OBJ_GETPROPERTIES and GETCONNECTOR.
int drm_object_props(struct space *s, struct drm_client *c, unsigned object, uint64_t ids, uint64_t values,
                     uint32_t *count)
{
    uint32_t id[16];
    uint64_t value[16];
    unsigned n = 0, room = *count;
    for (const unsigned char *p = props_of(object); p && *p; p++)
        if (c->atomic || !(props[*p - FIRST].flags & ATOMIC)) {
            id[n] = *p;
            value[n++] = get(&drm_state, object, *p);
        }
    int err = drm_list(s, ids, count, id, n, 4);
    *count = room;
    return err ? err : drm_list(s, values, count, value, n, 8);
}

static int set_one(struct drm_client *c, unsigned object, unsigned prop, uint64_t value)
{
    struct change n = {.next = drm_state};
    if (has(object, prop) && (props[prop - FIRST].flags & ATOMIC))
        return -EINVAL; // only in an atomic commit
    int err = set(&n, object, prop, value);
    err = err ? err : drm_check(&n.next);
    return err ? err : drm_commit(c, &n.next, n.how, NULL, 0);
}

int drm_prop_call(struct space *s, struct drm_client *c, unsigned nr, uint64_t *d)
{
    uint32_t *v = (uint32_t *)d;
    switch (nr) {
    case 0xaa: return get_property(s, d);
    case 0xab: return set_one(c, v[3], v[2], d[0]);  // value, property, connector
    case 0xb9: // ids, values, count, object, type
        if (v[5] == drm_fb_id(drm_fb_find(v[5])) || v[5] == DRM_ENCODER) {
            v[4] = 0;
            return v[5] ? 0 : -ENOENT;
        }
        return props_of(v[5]) ? drm_object_props(s, c, v[5], d[0], d[1], v + 4) : -ENOENT;
    default: return set_one(c, v[3], v[2], d[0]); // 0xba: value, property, object, type
    }
}

static bool modeset(const struct drm_state *a, const struct drm_state *b)
{
    if (a->active != b->active || a->connected != b->connected || !a->mode != !b->mode)
        return true;
    return a->mode && a->mode != b->mode && memcmp(a->mode->data, b->mode->data, sizeof(struct drm_modeinfo));
}

enum { EVENT = 1, TEST_ONLY = 0x100, NONBLOCKING = 0x200, ALLOW_MODESET = 0x400 };

// flags, object count, objects, property counts, properties, values, zero, user
int drm_atomic(struct task *t, struct drm_client *c, uint64_t *d)
{
    struct space *s = &t->proc->mm->space;
    uint32_t flags = d[0], objects = d[0] >> 32;
    struct change n = {.next = drm_state};
    if (!c->atomic || (flags & ~(uint32_t)(EVENT | TEST_ONLY | NONBLOCKING | ALLOW_MODESET)) || d[5] ||
        (flags & (EVENT | TEST_ONLY)) == (EVENT | TEST_ONLY) || objects > 64)
        return -EINVAL;
    if (t->progress) { // committed before it went to sleep
        if (drm_flip_pending() && drm_flip_number() == t->progress)
            drm_pause(t);
        return 0;
    }
    for (unsigned i = 0, at = 0; i < objects; i++) {
        uint32_t object, count, prop;
        uint64_t value;
        if (copy_from_user(s, &object, d[1] + 4 * i, 4) || copy_from_user(s, &count, d[2] + 4 * i, 4))
            return -EFAULT;
        if (!props_of(object))
            return -ENOENT;
        if (count > 64)
            return -EINVAL;
        for (; count--; at++) {
            if (copy_from_user(s, &prop, d[3] + 4 * at, 4) || copy_from_user(s, &value, d[4] + 8 * at, 8))
                return -EFAULT;
            int err = prop == DPMS ? -EINVAL : set(&n, object, prop, value);
            if (err)
                return err;
        }
    }
    int err = drm_check(&n.next);
    if (err)
        return err;
    if (modeset(&drm_state, &n.next) && !(flags & ALLOW_MODESET))
        return -EINVAL;
    if ((flags & EVENT) && !n.next.active)
        return -EINVAL;
    if (flags & TEST_ONLY)
        return 0;
    if (drm_flip_pending()) {
        if (flags & NONBLOCKING)
            return -EBUSY;
        drm_pause(t);
        return 0;
    }
    err =
        drm_commit(c, &n.next, n.how | DRM_TRACK | (flags & EVENT ? DRM_EVENT : 0), n.damaged ? &n.damage : NULL, d[6]);
    if (!err && !(flags & (NONBLOCKING | EVENT)) && drm_flip_pending()) {
        t->progress = drm_flip_number();
        drm_pause(t);
    }
    return err;
}

void drm_prop_close(struct drm_client *c)
{
    for (struct drm_blob *b = blobs; b < blobs + BLOBS; b++)
        if (b->refs && b->owner == c) {
            b->owner = NULL;
            drm_blob_put(b);
        }
}
