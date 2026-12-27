// Slot and endpoint contexts of xHCI.
#include "xhci.h"

static void ring_free(struct ring *r)
{
    if (r->trb)
        free_pages(physical((void *)r->trb), 1);
    if (r->streams)
        free_pages(physical(r->streams), 1);
    r->streams = NULL;
    r->trb = NULL;
}

static uint32_t *entry(uintptr_t page, unsigned index)
{
    return (uint32_t *)((char *)direct(page) + index * xhci_context);
}

// Input contexts carry a control context first, so all others move up by one.
static void endpoint_context(struct usb_device *u, unsigned dci, unsigned type, unsigned packet,
                             unsigned burst, unsigned interval)
{
    uint32_t *e = entry(u->input, dci + 1);
    uint64_t at = physical((void *)(u->rings[dci].trb + u->rings[dci].index));
    e[0] = interval << 16;
    e[1] = 3 << 1 | type << 3 | burst << 8 | packet << 16;
    if (u->rings[dci].streams) { // four contexts, the first is reserved
        u->rings[dci].streams[2] = at | 1 << 1 | u->rings[dci].cycle;
        at = physical(u->rings[dci].streams);
        e[0] |= 1 << 10 | 1 << 15;
        e[2] = at;
    } else
        e[2] = at | u->rings[dci].cycle;
    e[3] = at >> 32;
    e[4] = (type & 3) == 3 ? packet << 16 | packet : type == 4 ? 8 : PAGE_SIZE;
}

static void input_control(struct usb_device *u, uint32_t add)
{
    uint32_t *c = entry(u->input, 0);
    c[0] = 0;
    c[1] = add;
}

bool xhci_enable(struct usb_device *u)
{
    if (xhci_command(0, 0, TRB(9), &u->slot) != CC_SUCCESS || !u->slot)
        return false;
    u->input = xhci_page();
    u->output = xhci_page();
    if (!u->input || !u->output || !ring_init(&u->rings[1]))
        return false;
    xhci_contexts[u->slot] = u->output;
    return true;
}

bool xhci_address(struct usb_device *u, unsigned packet)
{
    uint32_t *s = entry(u->input, 1);
    input_control(u, 3);
    s[0] = u->route | u->speed << 20 | 1 << 27;
    s[1] = u->root_port << 16;
    // Slow devices behind a fast hub go through its transaction translator.
    struct usb_device *h = u->hub, *below = u;
    while (h && h->speed != 3) {
        below = h;
        h = h->hub;
    }
    s[2] = u->speed < 3 && h ? h->slot | below->hub_port << 8 : 0;
    endpoint_context(u, 1, 4, packet, 0, 0);
    return xhci_command(u->input, 0, TRB(11) | u->slot << 24, NULL) == CC_SUCCESS;
}

bool xhci_packet(struct usb_device *u, unsigned packet)
{
    input_control(u, 2);
    endpoint_context(u, 1, 4, packet, 0, 0);
    return xhci_command(u->input, 0, TRB(13) | u->slot << 24, NULL) == CC_SUCCESS;
}

// End all transfers. Buffers of the device may only be freed afterwards.
void xhci_stop(struct usb_device *u)
{
    if (u->slot)
        u->stuck = xhci_command(0, 0, TRB(10) | u->slot << 24, NULL) != CC_SUCCESS;
}

void xhci_free(struct usb_device *u)
{
    if (u->stuck)
        return; // the controller may still use them
    if (u->slot)
        xhci_contexts[u->slot] = 0;
    for (unsigned i = 0; i < 32; i++)
        ring_free(&u->rings[i]);
    if (u->input)
        free_pages(u->input, 1);
    if (u->output)
        free_pages(u->output, 1);
}

static unsigned exponent(unsigned n)
{
    return n ? 31 - __builtin_clz(n) : 0;
}

bool usb_endpoints(struct usb_device *u, const unsigned char *at, const unsigned char *end,
                   unsigned hub_ports)
{
    uint32_t add = 1;
    unsigned last = entry(u->output, 0)[0] >> 27;
    while ((at = usb_find(at, end, 5))) {
        unsigned dci = usb_dci(at[2]), kind = at[3] & 3, packet = (at[4] | at[5] << 8) & 0x7ff;
        unsigned burst = 0, interval = at[6], streams = 0;
        if (at + at[0] + 6 <= end && at[at[0] + 1] == 0x30) { // SuperSpeed companion
            burst = at[at[0] + 2];
            streams = at[at[0] + 3] & 31;
        }
        if (kind == 3)
            interval = u->speed >= 3 ? (interval ? interval - 1 : 0) : exponent(interval * 8);
        else
            interval = 0;
        if (kind == 1 || dci < 2 || u->rings[dci].trb || !ring_init(&u->rings[dci]))
            continue;
        if (kind == 2 && u->streams && streams && xhci_streams) {
            uintptr_t pa = xhci_page();
            u->rings[dci].streams = pa ? direct(pa) : NULL;
        }
        endpoint_context(u, dci, kind | (at[2] >> 7) << 2, packet, burst, interval);
        add |= 1U << dci;
        last = dci > last ? dci : last;
    }
    uint32_t *s = entry(u->input, 1);
    memcpy(s, entry(u->output, 0), xhci_context);
    s[0] = (s[0] & ~(31U << 27)) | last << 27 | (hub_ports ? 1U << 26 : 0);
    if (hub_ports)
        s[1] = (s[1] & 0xffffff) | hub_ports << 24;
    s[3] = 0;
    input_control(u, add);
    return add != 1 && xhci_command(u->input, 0, TRB(12) | u->slot << 24, NULL) == CC_SUCCESS;
}

// Restart an endpoint that halted, behind everything it had queued.
bool usb_recover(struct usb_device *u, unsigned dci)
{
    struct ring *r = &u->rings[dci];
    unsigned at = u->slot << 24 | dci << 16;
    if (xhci_command(0, 0, TRB(14) | at, NULL) != CC_SUCCESS)
        xhci_command(0, 0, TRB(15) | at, NULL); // was running, stop it
    uint64_t next = physical((void *)(r->trb + r->index)) | r->cycle;
    if (r->streams)
        return xhci_command(next | 1 << 1, 1 << 16, TRB(16) | at, NULL) == CC_SUCCESS;
    return xhci_command(next, 0, TRB(16) | at, NULL) == CC_SUCCESS;
}
