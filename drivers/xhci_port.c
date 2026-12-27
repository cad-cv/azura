// USB ports, enumeration and hubs.
#include "xhci.h"
#include <kernel/boot.h>

struct usb_device usb_devices[USB_DEVICES];
static bool changed;

void usb_ports_changed(void)
{
    changed = true;
    drivers_pending = true;
}

void usb_request_work(struct usb_device *u)
{
    u->pending = true;
    drivers_pending = true;
}

const unsigned char *usb_find(const unsigned char *at, const unsigned char *end, unsigned type)
{
    for (at += at[0]; at + 2 <= end && at[0] >= 2 && at + at[0] <= end; at += at[0]) {
        if (at[1] == type && (type != 5 || at[0] >= 7))
            return at;
        if (at[1] == 4)
            break; // the next interface
    }
    return NULL;
}

bool usb_connected(struct usb_device *u)
{
    uint32_t s = xhci_port(u->root_port);
    return (s & 1) && !(s & 1 << 17);
}

static struct usb_device *behind(struct usb_device *hub, unsigned root_port, unsigned port)
{
    for (unsigned i = 0; i < USB_DEVICES; i++) {
        struct usb_device *u = usb_devices + i;
        if (u->present && u->hub == hub && (hub ? u->hub_port == port : u->root_port == root_port))
            return u;
    }
    return NULL;
}

static void unplug(struct usb_device *u)
{
    u->failed = true;
    for (unsigned i = 0; i < USB_DEVICES; i++)
        if (usb_devices[i].present && usb_devices[i].hub == u)
            unplug(usb_devices + i);
    xhci_stop(u);
    if (u->driver)
        u->driver->unbind(u);
    klog(KERN_INFO, "usb: %x:%x removed", (unsigned)u->vendor, (unsigned)u->product);
    xhci_free(u);
    u->present = false;
}

static void read_name(struct usb_device *u, unsigned index)
{
    unsigned char text[128];
    int n = index ? usb_control(u, 0x80, 6, 0x300 | index, 0x409, text, sizeof text) : 0;
    unsigned used = 0;
    for (int i = 2; i + 1 < n && used < sizeof u->name - 1; i += 2)
        u->name[used++] = text[i + 1] || text[i] < 32 || text[i] > 126 ? '?' : text[i];
    if (!used)
        memcpy(u->name, "USB device", 11);
}

static bool bind(struct usb_device *u)
{
    static unsigned char config[PAGE_SIZE]; // one enumeration at a time
    int n = usb_control(u, 0x80, 6, 0x200, 0, config, 9);
    unsigned total = n == 9 ? config[2] | config[3] << 8 : 0;
    if (total < 9 || total > sizeof config ||
        usb_control(u, 0x80, 6, 0x200, 0, config, total) != (int)total)
        return false;
    u->configuration = config[5];
    static const struct usb_class *const classes[] = {&usb_hub, &usb_hid, &usb_disk};
    const unsigned char *end = config + total;
    for (const unsigned char *at = config; at + 9 <= end && at[0] >= 2; at += at[0]) {
        if (at[1] != 4 || at[3]) // default settings only
            continue;
        for (unsigned i = 0; i < sizeof classes / sizeof *classes; i++) {
            u->driver = classes[i];
            if (classes[i]->bind(u, at, end))
                return true;
        }
        u->driver = NULL;
    }
    return true; // addressed, but nobody drives it
}

static void enumerate(struct usb_device *hub, unsigned root_port, unsigned port, unsigned speed)
{
    struct usb_device *u = usb_devices;
    while (u < usb_devices + USB_DEVICES && u->present)
        u++;
    if (u == usb_devices + USB_DEVICES || (hub && hub->depth >= 5))
        return;
    memset(u, 0, sizeof *u);
    u->present = true;
    u->hub = hub;
    u->hub_port = port;
    u->root_port = root_port;
    u->speed = speed;
    if (hub) {
        u->depth = hub->depth + 1;
        u->route = hub->route | (port > 15 ? 15 : port) << 4 * hub->depth;
    }
    unsigned packet = speed >= 4 ? 512 : speed == 3 ? 64 : 8;
    unsigned char d[18];
    bool ok = xhci_enable(u) && xhci_address(u, packet);
    if (ok) {
        usb_delay(2); // SetAddress recovery
        ok = usb_control(u, 0x80, 6, 0x100, 0, d, 8) == 8;
    }
    if (ok && speed < 3 && d[7] != packet)
        ok = xhci_packet(u, d[7]);
    ok = ok && usb_control(u, 0x80, 6, 0x100, 0, d, 18) == 18;
    if (ok) {
        u->vendor = d[8] | d[9] << 8;
        u->product = d[10] | d[11] << 8;
        u->version = d[12] | d[13] << 8;
        read_name(u, d[15]);
        ok = bind(u);
    }
    if (!ok) {
        klog(KERN_WARN, "usb: device on port %u does not answer", port ? port : root_port);
        if (u->driver)
            u->driver = NULL;
        xhci_stop(u);
        xhci_free(u);
        u->present = false;
        return;
    }
    klog(KERN_INFO, "usb: %x:%x %s speed=%u port=%u%s", (unsigned)u->vendor,
         (unsigned)u->product, u->name, speed, port ? port : root_port,
         u->driver ? "" : ", no driver");
}

// PORTSC keeps change bits until written, and PED clears by writing one.
#define KEEP 0x0e00c3e0U
#define CHANGES 0x00fe0000U

static uint32_t dead[8]; // ports whose device failed, until it is replaced

static void root_port(unsigned port)
{
    uint32_t s = xhci_port(port);
    if (s & 1 << 17)
        dead[port / 32] &= ~(1U << port % 32);
    xhci_port_write(port, (s & KEEP) | (s & CHANGES));
    struct usb_device *u = behind(NULL, port, 0);
    if (u && (!(s & 1) || (s & 1 << 17) || u->failed))
        unplug(u), u = NULL;
    if (u || !(s & 1))
        return;
    if (!(s & 2)) { // SuperSpeed ports enable themselves
        usb_delay(1);
        xhci_port_write(port, (s & KEEP) | 1 << 4);
        for (unsigned ms = 0; ms < 200 && !(xhci_port(port) & 1 << 21); ms++)
            usb_delay(1);
        s = xhci_port(port);
        xhci_port_write(port, (s & KEEP) | (s & CHANGES));
        if (!(s & 2))
            return;
    }
    enumerate(NULL, port, 0, s >> 10 & 15);
    if (!behind(NULL, port, 0))
        dead[port / 32] |= 1U << port % 32;
}

static bool class_work(void)
{
    bool any = false;
    for (unsigned i = 0; i < USB_DEVICES; i++) {
        struct usb_device *u = usb_devices + i;
        if (!u->present || !u->pending)
            continue;
        u->pending = false;
        any = true;
        if (u->driver && u->driver->work)
            u->driver->work(u);
    }
    return any;
}

void usb_ports_work(void)
{
    // Ports first, so that nobody talks to a device that is already gone.
    while (changed || class_work()) {
        changed = false;
        for (unsigned port = 1; port <= xhci_ports(); port++) {
            uint32_t s = xhci_port(port);
            bool waiting = (s & 1) && !behind(NULL, port, 0) && !(dead[port / 32] >> port % 32 & 1);
            if ((s & CHANGES) || waiting)
                root_port(port);
        }
    }
}

// Hubs. The interrupt endpoint only says that something changed.
struct hub {
    unsigned ports, dci;
    unsigned char status[8];
};

static bool hub_bind(struct usb_device *u, const unsigned char *in, const unsigned char *end)
{
    unsigned char d[16];
    const unsigned char *e = usb_find(in, end, 5);
    if (in[5] != 9 || !e || u->speed >= 4)
        return false; // SuperSpeed hubs use another descriptor
    if (usb_control(u, 0, 9, u->configuration, 0, NULL, 0) < 0 ||
        usb_control(u, 0xa0, 6, 0x2900, 0, d, sizeof d) < 7)
        return false;
    struct hub *h = kmalloc(sizeof *h);
    if (!h)
        return false;
    *h = (struct hub){.ports = d[2] > 15 ? 15 : d[2], .dci = usb_dci(e[2])};
    if (!usb_endpoints(u, in, end, h->ports)) {
        kfree(h);
        return false;
    }
    u->data = h;
    for (unsigned port = 1; port <= h->ports; port++)
        usb_control(u, 0x23, 3, 8, port, NULL, 0); // power
    usb_delay(d[5] * 2);
    usb_request_work(u);
    usb_transfer(u, h->dci, &(struct segment){physical(h->status), h->ports / 8 + 1}, 1);
    return true;
}

static void hub_done(struct usb_device *u, unsigned dci, unsigned code, unsigned left)
{
    struct hub *h = u->data;
    (void)left;
    if (dci != h->dci || (code != CC_SUCCESS && code != CC_SHORT))
        return;
    usb_request_work(u);
    usb_transfer(u, h->dci, &(struct segment){physical(h->status), h->ports / 8 + 1}, 1);
}

static void hub_port(struct usb_device *u, unsigned port)
{
    uint16_t s[2];
    if (usb_control(u, 0xa3, 0, 0, port, s, 4) != 4)
        return;
    for (unsigned bit = 0; bit < 5; bit++)
        if (s[1] & 1 << bit)
            usb_control(u, 0x23, 1, 16 + bit, port, NULL, 0); // acknowledge
    struct usb_device *old = behind(u, 0, port);
    if (old && (!(s[0] & 1) || (s[1] & 1)))
        unplug(old), old = NULL;
    if (old || !(s[0] & 1))
        return;
    usb_control(u, 0x23, 3, 4, port, NULL, 0); // reset
    for (unsigned ms = 0; ms < 200; ms++) {
        usb_delay(1);
        if (usb_control(u, 0xa3, 0, 0, port, s, 4) != 4)
            return;
        if (s[1] & 1 << 4)
            break;
    }
    usb_control(u, 0x23, 1, 20, port, NULL, 0);
    if (s[0] & 2)
        enumerate(u, u->root_port, port, s[0] & 1 << 9 ? 2 : s[0] & 1 << 10 ? 3 : 1);
}

static void hub_work(struct usb_device *u)
{
    struct hub *h = u->data;
    for (unsigned port = 1; port <= h->ports && !u->failed; port++)
        hub_port(u, port);
}

static void hub_unbind(struct usb_device *u)
{
    if (!u->stuck)
        kfree(u->data);
}

const struct usb_class usb_hub = {hub_bind, hub_done, hub_work, hub_unbind};
