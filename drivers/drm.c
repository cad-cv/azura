// /dev/dri/card0 with dumb buffers. drm_ioctl copies arguments by their encoded
// size as Linux does. A client that leaves gives its buffers and the screen
// back to /dev/fb0. drm_event.c reports refreshes, drm_cursor.c has the pointer.
#include "drm.h"

struct drm_client drm_clients[DRM_CLIENTS], *drm_master;
static struct drm_buffer buffers[DRM_BUFFERS];
bool drm_active;

struct drm_buffer *drm_handle(struct drm_client *c, unsigned handle)
{
    struct drm_buffer *b = &buffers[(handle - 1) % DRM_BUFFERS];
    return handle && handle <= DRM_BUFFERS && b->refs && (b->clients >> (c - drm_clients) & 1) ? b : NULL;
}

static void free_frames(struct gpu_buffer *g)
{
    for (size_t i = 0; i < g->pages && g->frames[i]; i++)
        free_pages(g->frames[i], 1);
    kfree(g->frames);
}

// Mappings keep their own references to the frames.
void drm_unref(struct drm_buffer *b)
{
    if (--b->refs)
        return;
    gpu_detach(&b->gpu);
    free_frames(&b->gpu);
}

// Handles are the same for all clients, but only valid where they were opened.
unsigned drm_open_handle(struct drm_client *c, struct drm_buffer *b)
{
    unsigned bit = 1U << (c - drm_clients);
    if (!(b->clients & bit)) {
        b->clients |= bit;
        b->refs++;
    }
    return b - buffers + 1;
}

static void close_handle(struct drm_client *c, struct drm_buffer *b)
{
    b->clients &= ~(1U << (c - drm_clients));
    drm_unref(b);
}

struct dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };

static int create_dumb(struct drm_client *c, struct dumb *d)
{
    if (!d->width || !d->height || d->width > 8192 || d->height > 8192 || d->bpp != 32 || d->flags)
        return -EINVAL;
    unsigned i = 0;
    while (i < DRM_BUFFERS && buffers[i].refs)
        i++;
    if (i == DRM_BUFFERS)
        return -ENOMEM;
    struct gpu_buffer g = {.width = d->width, .height = d->height, .format = 2,
                           .stride = (d->width * 4 + 63) & ~63U};
    d->pitch = g.stride;
    d->size = ((uint64_t)g.stride * d->height + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    g.pages = d->size / PAGE_SIZE;
    if (g.pages > free_page_count() / 2)
        return -ENOMEM;
    g.frames = kmalloc(g.pages * sizeof *g.frames);
    if (!g.frames)
        return -ENOMEM;
    memset(g.frames, 0, g.pages * sizeof *g.frames);
    for (size_t k = 0; k < g.pages; k++) {
        if (!(g.frames[k] = alloc_pages(1))) {
            free_frames(&g);
            return -ENOMEM;
        }
        page_zero(direct(g.frames[k]));
    }
    if (!gpu_attach(&g)) {
        free_frames(&g);
        return -ENOMEM;
    }
    buffers[i] = (struct drm_buffer){g, 1, 1U << (c - drm_clients)};
    d->handle = i + 1;
    return 0;
}

static int string(struct space *s, uint64_t *field, const char *text)
{
    size_t n = length(text), room = field[0];
    field[0] = n;
    return room && field[1] ? copy_to_user(s, field[1], text, room < n ? room : n) : 0;
}

static int capability(uint64_t *v)
{
    switch (v[0]) {
    case 1: v[1] = 1; return 0;                    // dumb buffers
    case 3: v[1] = 24; return 0;                   // preferred depth
    case 4: case 6: v[1] = 1; return 0;            // shadow, monotonic timestamps
    case 8: case 9: v[1] = 64; return 0;           // cursor size
    case 18: v[1] = 1; return 0;                   // events name their CRTC
    case 5: v[1] = 3; return 0;                    // PRIME import and export
    case 2: case 7: case 16: case 17: case 19: v[1] = 0; return 0;
    default: return -EINVAL;
    }
}

static long drm_ioctl(struct task *t, struct file *f, unsigned cmd, uintptr_t arg)
{
    struct drm_client *c = f->driver;
    struct space *s = &t->proc->mm->space;
    uint64_t data[32] = {0};
    unsigned size = cmd >> 16 & 0x3fff, nr = cmd & 0xff;
    uint32_t *word = (uint32_t *)data;
    if ((cmd >> 8 & 0xff) != 'd')
        return -ENOTTY;
    if (size > sizeof data)
        return -EINVAL;
    if ((cmd >> 30 & 1) && copy_from_user(s, data, arg, size))
        return -EFAULT;
    int err = 0;
    switch (nr) {
    case 0x00: // VERSION
        word[0] = 0, word[1] = 1, word[2] = 0;
        err = string(s, data + 2, "virtio_gpu");
        err = err ? err : string(s, data + 4, "0");
        err = err ? err : string(s, data + 6, "virtio GPU");
        break;
    case 0x01: err = string(s, data, "virtio0"); break;
    case 0x02: word[0] = c - drm_clients + 1; break; // GET_MAGIC
    case 0x07: word[0] = 1, word[1] = 4, word[2] = 0, word[3] = 1; break;
    case 0x11: break; // AUTH_MAGIC, every client counts as authenticated
    case 0x09: case 0xb4: { // GEM_CLOSE, DESTROY_DUMB
        struct drm_buffer *b = drm_handle(c, word[0]);
        if (!b)
            return -EINVAL;
        close_handle(c, b);
        break;
    }
    case 0x0c: err = capability(data); break;
    case 0x0d: // SET_CLIENT_CAP: stereo, all planes, atomic, aspect ratio, cursor hot spot
        if (data[1] > (data[0] == 3 ? 2 : 1))
            return -EINVAL;
        if (data[0] == 2)
            c->planes = data[1];
        else if (data[0] == 3)
            c->planes = c->atomic = data[1];
        else if (data[0] != 1 && data[0] != 4 && (data[0] != 6 || !c->atomic))
            return -EINVAL;
        break;
    case 0x2d: case 0x2e: err = drm_prime_call(t, c, nr, word); break;
    case 0xbc:
        if (drm_master != c)
            return -EACCES;
        err = drm_atomic(t, c, data);
        if (t->state == WAITING)
            return 0;
        break;
    case 0x1e:
        if (drm_master && drm_master != c)
            return -EBUSY;
        drm_master = c;
        break;
    case 0x1f:
        if (drm_master != c)
            return -EINVAL;
        drm_master = NULL;
        break;
    case 0x3a:
        err = drm_wait_vblank(t, c, data);
        if (t->state == WAITING)
            return 0;
        break;
    case 0xb2: err = create_dumb(c, (struct dumb *)data); break;
    case 0xb3:
        if (!drm_handle(c, word[0]))
            return -ENOENT;
        data[1] = (uint64_t)word[0] << DRM_SPAN;
        break;
    default:
        if (nr < 0xa0 || nr > 0xbf)
            return -EINVAL;
        err = drm_mode_call(s, c, nr, data);
    }
    if (!err && cmd >> 31 && copy_to_user(s, arg, data, size))
        err = -EFAULT;
    return err;
}

static int drm_open(struct file *f)
{
    struct drm_client *c = drm_clients;
    while (c < drm_clients + DRM_CLIENTS && c->open)
        c++;
    if (c == drm_clients + DRM_CLIENTS)
        return -EMFILE;
    *c = (struct drm_client){.open = true};
    if (!drm_master)
        drm_master = c;
    f->driver = c;
    f->edges = &c->edges;
    return 0;
}

static void drm_close(struct file *f)
{
    struct drm_client *c = f->driver;
    c->open = false;
    if (drm_master == c)
        drm_master = NULL;
    drm_mode_close(c);
    drm_cursor_close(c);
    for (struct drm_buffer *b = buffers; b < buffers + DRM_BUFFERS; b++)
        if (b->refs && (b->clients >> (c - drm_clients) & 1))
            close_handle(c, b);
}

size_t drm_offset(struct drm_buffer *b) { return (size_t)(b - buffers + 1) << DRM_SPAN; }

static int drm_map(struct file *f, size_t *where, size_t len)
{
    size_t offset = *where;
    struct drm_buffer *b = drm_handle(f->driver, offset >> DRM_SPAN);
    size_t at = offset & ((1UL << DRM_SPAN) - 1);
    if (!b || offset >> DRM_SPAN > DRM_BUFFERS)
        return -EINVAL;
    return at + len > b->gpu.pages * PAGE_SIZE ? -EINVAL : 0;
}

uintptr_t drm_page(size_t offset)
{
    return buffers[(offset >> DRM_SPAN) - 1].gpu.frames[(offset & ((1UL << DRM_SPAN) - 1)) / PAGE_SIZE];
}

void drm_init(void)
{
    static const struct cdev card = {
        .name = "dri/card0", .mode = CHR | 0660, .gid = 27, .major = 226, .minor = 0, .open = drm_open,
        .close = drm_close, .read = drm_read, .ioctl = drm_ioctl, .events = drm_events,
        .map = drm_map, .page = drm_page};
    cdev_add(&card);
    drm_prime_init();
}
