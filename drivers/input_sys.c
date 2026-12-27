// Input devices in sysfs, two directories each as on Linux: inputN with what
// the device can do, from which udev tells keyboards and mice apart, and below
// it eventN for the node.
#include "input.h"
#include <kernel/sysdev.h>
#include <kernel/boot.h>

struct names { char parent[64], event[80], node[16]; struct sys_device dev[2]; };
enum { NAME, PROPERTIES, BUS, VENDOR, PRODUCT, VERSION, EMPTY, EV, KEY, REL, ABS };

// 64 bits to a word, the highest first, without leading zeros.
static void mask(const unsigned char *map, unsigned size)
{
    bool some = false;
    for (unsigned at = size / 8; at--;) {
        uint64_t word;
        memcpy(&word, map + at * 8, 8);
        if (!some && !word && at)
            continue;
        emit(some ? " %x" : "%x", word);
        some = true;
    }
}

// The argument is the slot and one of the names above.
static void show(struct inode *n)
{
    const struct input_device *d = &input_devices[n->arg >> 8];
    unsigned what = n->arg & 255;
    if (what == NAME)
        emit("%s", d->name);
    else if (what >= BUS && what <= VERSION)
        emit("%04x", (uint64_t)d->id[what - BUS]);
    else if (what >= EV)
        mask(d->bits[what - EV], what == KEY ? 96 : 8);
    else if (what == PROPERTIES)
        mask(d->prop, 8);
    else
        emit("0");
    emit("\n");
}

static void show_parent(struct inode *n)
{
    const struct input_device *d = &input_devices[n->arg];
    emit("PRODUCT=%x/%x/%x/%x\nNAME=\"%s\"\nPROP=", (uint64_t)d->id[0], (uint64_t)d->id[1], (uint64_t)d->id[2],
         (uint64_t)d->id[3], d->name);
    mask(d->prop, 8);
    static const char *const names[] = {"EV", "KEY", "REL", "ABS"};
    for (unsigned type = 0; type < 4; type++) {
        if (type && !(d->bits[0][0] & 1U << type))
            continue;
        emit("\n%s=", names[type]);
        mask(d->bits[type], type == 1 ? 96 : 8);
    }
    emit("\n");
}

static void show_event(struct inode *n)
{
    emit("MAJOR=13\nMINOR=%u\nDEVNAME=input/event%u\n", (unsigned)n->arg + 64, (unsigned)n->arg);
}

static void names(struct names *n, unsigned i)
{
    *n = (struct names){0};
    text_add(n->parent, sizeof n->parent, "devices/platform/");
    text_add(n->parent, sizeof n->parent, input_devices[i].virtio.config ? "virtio/input/input" : "usb/input/input");
    text_number(n->parent, sizeof n->parent, i);
    text_add(n->event, sizeof n->event, n->parent);
    text_add(n->event, sizeof n->event, "/event");
    text_number(n->event, sizeof n->event, i);
    n->dev[0] = (struct sys_device){n->parent, "class/input", 0, 0, show_parent, i};
    n->dev[1] = (struct sys_device){n->event, "class/input", 13, 64 + i, show_event, i};
}

static bool add(struct dentry *root, unsigned i)
{
    static const struct { const char *dir, *name; unsigned what; } files[] = {
        {"", "name", NAME}, {"", "properties", PROPERTIES}, {"id", "bustype", BUS}, {"id", "vendor", VENDOR},
        {"id", "product", PRODUCT}, {"id", "version", VERSION}, {"capabilities", "ev", EV},
        {"capabilities", "key", KEY}, {"capabilities", "rel", REL}, {"capabilities", "abs", ABS},
        {"capabilities", "msc", EMPTY}, {"capabilities", "led", EMPTY}, {"capabilities", "snd", EMPTY},
        {"capabilities", "ff", EMPTY}, {"capabilities", "sw", EMPTY},
    };
    struct names n;
    names(&n, i);
    struct dentry *dir = sysdev_create(root, &n.dev[0]);
    bool ok = dir != NULL;
    for (unsigned k = 0; ok && k < sizeof files / sizeof *files; k++)
        ok = node_file(node_path(dir, files[k].dir), files[k].name, show, i << 8 | files[k].what);
    dir = ok ? sysdev_create(root, &n.dev[1]) : NULL;
    return node_link(dir, "device", "..");
}

void input_appear(struct dentry *root, const void *index)
{
    unsigned i = *(const unsigned *)index;
    if (!add(root, i))
        klog(KERN_WARN, "sysfs: no memory for input%u", i);
}

void input_vanish(struct dentry *root, const void *index)
{
    struct names n;
    names(&n, *(const unsigned *)index);
    sysdev_remove(root, &n.dev[1]);
    sysdev_remove(root, &n.dev[0]);
}

void input_announce(unsigned i, const char *action)
{
    struct names n;
    names(&n, i);
    bool last = *action == 'r'; // the event node leaves before its parent
    sysdev_announce(n.dev[last].path, action, NULL);
    sysdev_announce(n.dev[!last].path, action, NULL);
}

bool input_sysfs(struct dentry *root)
{
    if (!node_path(root, "class/input"))
        return false;
    for (unsigned i = 0; i < input_count; i++)
        if (input_devices[i].used_slot && !add(root, i))
            return false;
    return true;
}
