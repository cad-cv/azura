// Device directories in sysfs. sysdev_event builds the message about a
// directory from its path, its subsystem link and its uevent file. Writing
// "add" or "change" to uevent sends one, which is how udevadm trigger works.
#include <kernel/sysdev.h>
#include <kernel/mount.h>
#include <kernel/driver.h>

#define PATH 160

void text_add(char *out, size_t size, const char *text)
{
    size_t at = length(out);
    while (*text && at + 1 < size)
        out[at++] = *text++;
    out[at] = 0;
}

void text_number(char *out, size_t size, unsigned n)
{
    char digits[11] = "";
    unsigned at = sizeof digits - 1;
    do
        digits[--at] = '0' + n % 10;
    while (n /= 10);
    text_add(out, size, digits + at);
}

struct dentry *node_find(struct dentry *d, const char *path)
{
    while (d && *path) {
        size_t n = 0;
        while (path[n] && path[n] != '/')
            n++;
        struct dentry *c = d->children;
        for (; c; c = c->next) {
            size_t i = 0;
            while (i < n && c->name[i] == path[i])
                i++;
            if (i == n && !c->name[n])
                break;
        }
        d = c;
        path += n + (path[n] == '/');
    }
    return d;
}

static const char *leaf(const char *path)
{
    const char *name = path;
    for (; *path; path++)
        if (*path == '/')
            name = path + 1;
    return name;
}

// The way from a directory of this sysfs back up to its root.
static void climb(char *out, struct dentry *dir)
{
    *out = 0;
    for (; dir->parent && dir->parent != dir; dir = dir->parent)
        text_add(out, PATH, "../");
}

static void address(struct dentry *dir, char *out)
{
    struct dentry *up[16];
    unsigned n = 0;
    *out = 0;
    for (; n < 16 && dir->parent && dir->parent != dir; dir = dir->parent)
        up[n++] = dir;
    while (n) {
        text_add(out, PATH, "/");
        text_add(out, PATH, up[--n]->name);
    }
}

void sysdev_event(struct dentry *dir, const char *action, const char *more)
{
    static char message[2048]; // built and sent under the kernel lock
    static unsigned sequence;
    char path[PATH], group[64] = "", number[12] = "";
    struct dentry *link = node_find(dir, "subsystem"), *file = node_find(dir, "uevent");
    if (!link || !file)
        return;
    address(dir, path);
    char target[PATH];
    size_t n = link->node->size < PATH ? link->node->size : PATH - 1;
    inode_copy(link->node, 0, target, n, false);
    target[n] = 0;
    text_add(group, sizeof group, leaf(target));
    text_number(number, sizeof number, ++sequence);
    const char *parts[] = {action, "@", path, "\n", "ACTION=", action, "\nDEVPATH=", path, "\nSUBSYSTEM=", group,
                           "\nSEQNUM=", number, "\n", more ? more : "", more ? "\n" : ""};
    *message = 0;
    for (unsigned i = 0; i < sizeof parts / sizeof *parts; i++)
        text_add(message, sizeof message, parts[i]);
    n = length(message);
    n += stream_capture(file->node, message + n, sizeof message - n);
    for (size_t i = 0; i < n; i++)
        if (message[i] == '\n')
            message[i] = 0;
    uevent_broadcast(message, n);
}

struct announcement { const char *path, *action, *more; bool sent; };

static void announce(struct dentry *root, const void *arg)
{
    struct announcement *a = *(struct announcement *const *)arg;
    struct dentry *dir = a->sent ? NULL : node_find(root, a->path);
    if (dir) {
        a->sent = true;
        sysdev_event(dir, a->action, a->more);
    }
}

void sysdev_announce(const char *path, const char *action, const char *more)
{
    struct announcement a = {path, action, more, false}, *p = &a;
    sysfs_each(announce, &p);
}

static long trigger(struct dentry *file, const char *text)
{
    static const char *const actions[] = {"add", "remove", "change", "move", "online", "offline", "bind", "unbind"};
    for (unsigned i = 0; i < sizeof actions / sizeof *actions; i++)
        if (same(text, actions[i])) {
            sysdev_event(file->parent, actions[i], "SYNTH_UUID=0");
            return 0;
        }
    return -EINVAL;
}

bool sysdev_uevent(struct dentry *dir, const char *group, node_show *event, uintptr_t arg)
{
    char up[PATH];
    if (!dir)
        return false;
    climb(up, dir);
    text_add(up, sizeof up, group);
    return node_store(node_file(dir, "uevent", event, arg), trigger) && node_link(dir, "subsystem", up);
}

static void number(struct inode *n)
{
    emit("%u:%u\n", (unsigned)(n->arg >> 20), (unsigned)(n->arg & 0xfffff));
}

// Where a group lists its devices.
static struct dentry *list(struct dentry *root, const char *group)
{
    struct dentry *d = node_path(root, group);
    return *group == 'b' ? node_path(d, "devices") : d;
}

static void device_name(const struct sys_device *s, char *out, size_t size)
{
    *out = 0;
    text_number(out, size, s->major);
    text_add(out, size, ":");
    text_number(out, size, s->minor);
}

static bool link_to(struct dentry *dir, const char *name, const char *path)
{
    char target[PATH];
    if (!dir)
        return false;
    climb(target, dir);
    text_add(target, sizeof target, path);
    return node_link(dir, name, target);
}

struct dentry *sysdev_create(struct dentry *root, const struct sys_device *s)
{
    struct dentry *dir = node_path(root, s->path);
    char name[24];
    device_name(s, name, sizeof name);
    bool ok = sysdev_uevent(dir, s->group, s->event, s->arg) && link_to(list(root, s->group), leaf(s->path), s->path);
    if (ok && s->major)
        ok = node_file(dir, "dev", number, (uintptr_t)s->major << 20 | s->minor) &&
             link_to(node_path(root, "dev/char"), name, s->path);
    return ok ? dir : NULL;
}

void sysdev_remove(struct dentry *root, const struct sys_device *s)
{
    char name[24];
    device_name(s, name, sizeof name);
    prune_node(node_find(list(root, s->group), leaf(s->path)));
    if (s->major)
        prune_node(node_find(node_path(root, "dev/char"), name));
    prune_node(node_find(root, s->path));
}
