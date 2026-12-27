// USB keyboards in boot protocol, mice and tablets through their report
// descriptor. bind registers an evdev device, done turns reports into events
// and hid_tick repeats held keys, which USB keyboards leave to the host.
#include "xhci.h"

struct field {
    uint16_t page, usage, bit;
    unsigned char size, report;
    bool relative, sign;
};
struct hid {
    struct usb_device *usb;
    unsigned dci, size;
    int input;
    bool keyboard, numbered;
    unsigned char report[64], keys[8];
    unsigned buttons;
    int last[2];
    unsigned count, held; // key that repeats
    uint64_t repeat;
    struct field fields[32];
};
static struct hid hids[USB_DEVICES]; // usb is NULL in a free one

// Linux key codes by HID keyboard usage, 0x00 to 0x73, then modifiers.
static const unsigned char codes[0x74] = {
    0,   0,   0,   0,   30,  48,  46,  32,  18,  33,  34,  35,  23,  36,  37,  38,
    50,  49,  24,  25,  16,  19,  31,  20,  22,  47,  17,  45,  21,  44,  2,   3,
    4,   5,   6,   7,   8,   9,   10,  11,  28,  1,   14,  15,  57,  12,  13,  26,
    27,  43,  43,  39,  40,  41,  51,  52,  53,  58,  59,  60,  61,  62,  63,  64,
    65,  66,  67,  68,  87,  88,  99,  70,  119, 110, 102, 104, 111, 107, 109, 106,
    105, 108, 103, 69,  98,  55,  74,  78,  96,  79,  80,  81,  75,  76,  77,  71,
    72,  73,  82,  83,  86,  127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190,
    191, 192, 193, 194};
static const unsigned char modifiers[8] = {29, 42, 56, 125, 97, 54, 100, 126};

static void set(unsigned char *map, unsigned bit)
{
    map[bit / 8] |= 1U << bit % 8;
}

static uint32_t item(const unsigned char *d, unsigned size)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v |= (uint32_t)d[i] << 8 * i;
    return v;
}

// Collect the input fields that are buttons, axes or a wheel.
static void parse(struct hid *h, const unsigned char *d, unsigned len, int *max)
{
    unsigned page = 0, size = 0, count = 0, report = 0, used = 0, low = 0, bit[8] = {0}, slot = 0;
    uint16_t usages[16];
    unsigned char ids[8] = {0};
    int least = 0, most = 0;
    for (unsigned i = 0; i < len;) {
        unsigned tag = d[i] & 0xfc, n = (d[i] & 3) == 3 ? 4 : d[i] & 3;
        if (i + 1 + n > len)
            break;
        uint32_t v = item(d + i + 1, n);
        int sign = n == 1 ? (signed char)v : n == 2 ? (short)v : (int)v;
        i += 1 + n;
        switch (tag) {
        case 0x04: page = v; break;
        case 0x14: least = sign; break;
        case 0x24: most = least < 0 ? sign : (int)v; break;
        case 0x74: size = v; break;
        case 0x94: count = v; break;
        case 0x84:
            report = v;
            h->numbered = true;
            for (slot = 0; slot < 7 && ids[slot] && ids[slot] != v; slot++) {
            }
            ids[slot] = v;
            break;
        case 0x08:
            if (used < 16)
                usages[used++] = v;
            break;
        case 0x18: low = v; break;
        case 0x28:
            for (unsigned u = low; u <= v && used < 16; u++)
                usages[used++] = u;
            break;
        case 0x80:
            for (unsigned k = 0; k < count && k < 4096 && size && size <= 32; k++, bit[slot] += size) {
                unsigned usage = used ? usages[k < used ? k : used - 1] : 0;
                bool wanted = page == 9 ? usage && usage <= 8
                                        : page == 1 && (usage == 0x30 || usage == 0x31 || usage == 0x38);
                if ((v & 3) != 2 || !wanted || h->count == 32)
                    continue;
                h->fields[h->count++] = (struct field){page, usage, bit[slot], size, report,
                                                       v & 4, least < 0};
                if (page == 1 && usage < 0x32 && !(v & 4))
                    max[usage - 0x30] = most;
            }
            used = 0;
            break;
        case 0x90: case 0xb0: case 0xa0: case 0xc0: used = 0; break;
        default: break;
        }
    }
}

static void listen(struct hid *h)
{
    usb_transfer(h->usb, h->dci, &(struct segment){physical(h->report), h->size}, 1);
}

static bool describe(struct hid *h, struct input_info *info, unsigned interface, unsigned len)
{
    unsigned char *d = kmalloc(len);
    if (!d)
        return false;
    int n = usb_control(h->usb, 0x81, 6, 0x2200, interface, d, len);
    if (n > 0)
        parse(h, d, n, info->abs_max);
    kfree(d);
    for (unsigned i = 0; i < h->count; i++) {
        struct field *f = h->fields + i;
        unsigned type = f->page == 9 ? 1 : f->relative ? 2 : 3;
        set(info->bits[0], type);
        set(info->bits[type], f->page == 9 ? 271 + f->usage : f->usage == 0x38 ? 8 : f->usage - 0x30U);
    }
    return h->count;
}

static bool hid_bind(struct usb_device *u, const unsigned char *in, const unsigned char *end)
{
    const unsigned char *class = usb_find(in, end, 0x21), *e = in;
    while ((e = usb_find(e, end, 5)) && !((e[2] & 0x80) && (e[3] & 3) == 3)) {
    }
    if (in[5] != 3 || !e || !class || class[0] < 9)
        return false;
    struct hid *h = &hids[u - usb_devices];
    *h = (struct hid){.usb = u, .dci = usb_dci(e[2]), .size = e[4] | (e[5] & 7) << 8,
                      .keyboard = in[6] == 1 && in[7] == 1, .last = {-1, -1}};
    if (h->size > sizeof h->report)
        h->size = sizeof h->report;
    struct input_info info = {.id = {3, u->vendor, u->product, u->version}};
    memcpy(info.name, u->name, sizeof info.name);
    set(info.bits[0], 0);
    if (usb_control(u, 0, 9, u->configuration, 0, NULL, 0) < 0 || !usb_endpoints(u, in, end, 0))
        goto fail;
    usb_control(u, 0x21, 10, 0, in[2], NULL, 0); // report changes only
    if (h->keyboard) {
        if (usb_control(u, 0x21, 11, 0, in[2], NULL, 0) < 0)
            goto fail;
        set(info.bits[0], 1);
        set(info.bits[0], 20); // EV_REP
        for (unsigned i = 0; i < sizeof codes; i++)
            if (codes[i])
                set(info.bits[1], codes[i]);
        for (unsigned i = 0; i < 8; i++)
            set(info.bits[1], modifiers[i]);
    } else {
        if (in[6] == 1 && in[7] == 2)
            usb_control(u, 0x21, 11, 1, in[2], NULL, 0);
        if (!describe(h, &info, in[2], class[7] | class[8] << 8))
            goto fail;
    }
    h->input = input_register(&info);
    if (h->input < 0)
        goto fail;
    u->data = h;
    listen(h);
    return true;
fail:
    h->usb = NULL;
    return false;
}

static bool contains(const unsigned char *keys, unsigned char key)
{
    for (unsigned i = 2; i < 8; i++)
        if (keys[i] == key)
            return true;
    return false;
}

static void key(struct hid *h, unsigned code, bool down)
{
    if (!code)
        return;
    input_event(h->input, 1, code, down);
    if (down) {
        h->held = code;
        h->repeat = monotonic_ns() + 250000000;
    } else if (h->held == code)
        h->held = 0;
}

static void keyboard_report(struct hid *h)
{
    unsigned char *now = h->report, *old = h->keys;
    if (now[2] == 1) // too many keys, the report names none
        return;
    for (unsigned i = 0; i < 8; i++)
        if ((now[0] ^ old[0]) & 1 << i)
            input_event(h->input, 1, modifiers[i], now[0] >> i & 1);
    for (unsigned i = 2; i < 8; i++) {
        if (old[i] > 3 && old[i] < sizeof codes && !contains(now, old[i]))
            key(h, codes[old[i]], false);
    }
    for (unsigned i = 2; i < 8; i++) {
        if (now[i] > 3 && now[i] < sizeof codes && !contains(old, now[i]))
            key(h, codes[now[i]], true);
    }
    memcpy(old, now, 8);
    input_flush(h->input);
}

static int extract(const struct hid *h, const struct field *f, unsigned bits)
{
    uint32_t v = 0;
    unsigned at = f->bit + (h->numbered ? 8 : 0);
    if (at + f->size > bits)
        return 0;
    for (unsigned i = 0; i < f->size; i++, at++)
        v |= (uint32_t)(h->report[at / 8] >> at % 8 & 1) << i;
    if (f->sign && f->size < 32 && v >> (f->size - 1))
        v |= ~0U << f->size;
    return v;
}

static void pointer_report(struct hid *h, unsigned length)
{
    bool any = false;
    for (unsigned i = 0; i < h->count; i++) {
        struct field *f = h->fields + i;
        if (h->numbered && h->report[0] != f->report)
            continue;
        int v = extract(h, f, length * 8);
        if (f->page == 9) {
            unsigned mask = 1U << f->usage;
            if (!v == !(h->buttons & mask))
                continue;
            h->buttons ^= mask;
            input_event(h->input, 1, 271 + f->usage, v);
        } else if (f->relative) {
            if (!v)
                continue;
            input_event(h->input, 2, f->usage == 0x38 ? 8 : f->usage - 0x30, v);
        } else {
            unsigned axis = f->usage - 0x30;
            if (axis > 1 || h->last[axis] == v)
                continue;
            h->last[axis] = v;
            input_event(h->input, 3, axis, v);
        }
        any = true;
    }
    if (any)
        input_flush(h->input);
}

static void hid_done(struct usb_device *u, unsigned dci, unsigned code, unsigned left)
{
    struct hid *h = u->data;
    if (dci != h->dci)
        return;
    if (code != CC_SUCCESS && code != CC_SHORT) {
        usb_request_work(u);
        return;
    }
    unsigned length = left < h->size ? h->size - left : 0;
    if (!h->keyboard)
        pointer_report(h, length);
    else if (length >= 8)
        keyboard_report(h);
    listen(h);
}

static void hid_work(struct usb_device *u) // after an error
{
    struct hid *h = u->data;
    if (usb_recover(u, h->dci) &&
        usb_control(u, 2, 1, 0, 0x80 | h->dci / 2, NULL, 0) >= 0)
        listen(h);
}

void hid_tick(void)
{
    uint64_t now = monotonic_ns();
    for (unsigned i = 0; i < USB_DEVICES; i++) {
        struct hid *h = hids + i;
        if (!h->usb || !h->held || now < h->repeat)
            continue;
        h->repeat = now + 33000000;
        input_event(h->input, 1, h->held, 2);
        input_flush(h->input);
    }
}

static void hid_unbind(struct usb_device *u)
{
    struct hid *h = u->data;
    h->usb = NULL;
    input_unregister(h->input);
}

const struct usb_class usb_hid = {hid_bind, hid_done, hid_work, hid_unbind};
