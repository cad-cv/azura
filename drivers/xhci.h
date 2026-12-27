// xHCI rings and USB devices. xhci.c moves transfers, xhci_port.c enumerates
// devices and hubs, usb_hid.c and usb_disk.c are the class drivers.
#pragma once
#include <kernel/driver.h>

struct trb {
    uint64_t param;
    uint32_t status, control;
};
#define RING_SIZE 256 // one page, the last entry links back
struct ring {
    volatile struct trb *trb;
    unsigned index, cycle;
    uint64_t *streams; // stream contexts, or NULL
};
#define TRB(type) ((type) << 10)
enum { CC_SUCCESS = 1, CC_STALL = 6, CC_SHORT = 13, CC_TIMEOUT = 255 };

struct usb_device;
struct usb_class {
    // Runs with a complete configuration descriptor, may use usb_control.
    bool (*bind)(struct usb_device *, const unsigned char *interface, const unsigned char *end);
    // A transfer on one of its endpoints ended. Interrupts are masked.
    void (*done)(struct usb_device *, unsigned dci, unsigned code, unsigned left);
    void (*work)(struct usb_device *); // from the scheduler, after usb->pending
    void (*unbind)(struct usb_device *);
};
struct usb_device {
    bool present, pending;
    bool failed; // no more transfers
    bool stuck;  // the controller did not let go of its memory
    bool streams; // use stream 1 on bulk endpoints that have streams
    unsigned slot, root_port, route, depth, speed;
    struct usb_device *hub; // NULL on a root port
    unsigned hub_port;
    uintptr_t input, output; // contexts
    struct ring rings[32];   // by device context index
    unsigned waiting, code, left; // events a control transfer still expects
    unsigned polled;              // endpoint whose next completion goes to code and left
    uint16_t vendor, product, version;
    unsigned configuration;
    char name[64];
    const struct usb_class *driver;
    void *data;
};
#define USB_DEVICES 16
extern struct usb_device usb_devices[USB_DEVICES];

// Control transfer through a bounce page. Returns the length or a negative code.
int usb_control(struct usb_device *, unsigned type, unsigned request, unsigned value,
                unsigned index, void *data, unsigned size);
struct segment { uintptr_t pa; unsigned size; };
bool usb_transfer(struct usb_device *, unsigned dci, const struct segment *, unsigned count);
bool usb_endpoints(struct usb_device *, const unsigned char *interface, const unsigned char *end,
                   unsigned hub_ports);
bool usb_recover(struct usb_device *, unsigned dci);
void usb_request_work(struct usb_device *);
static inline unsigned usb_dci(unsigned address) // bEndpointAddress
{
    return (address & 15) * 2 + (address >> 7);
}
// Next descriptor of this type inside one interface, or NULL.
const unsigned char *usb_find(const unsigned char *at, const unsigned char *end, unsigned type);

extern const struct usb_class usb_hid, usb_disk, usb_hub;
void hid_tick(void);
void disk_tick(void);
void volume_work(void);
bool usb_connected(struct usb_device *); // as far as the root port knows

// Between xhci.c, xhci_context.c and xhci_port.c.
extern unsigned xhci_context, xhci_streams; // the latter as the exponent in HCCPARAMS
extern uint64_t *xhci_contexts;
uintptr_t xhci_page(void); // a zeroed page or zero
bool ring_init(struct ring *);
unsigned xhci_command(uint64_t param, uint32_t status, uint32_t control, unsigned *slot);
bool xhci_enable(struct usb_device *);
bool xhci_address(struct usb_device *, unsigned packet);
bool xhci_packet(struct usb_device *, unsigned packet);
void xhci_stop(struct usb_device *);
void xhci_free(struct usb_device *);
unsigned xhci_ports(void);
uint32_t xhci_port(unsigned port);
void xhci_port_write(unsigned port, uint32_t value);
void usb_ports_changed(void);
void usb_delay(unsigned ms);
void usb_ports_work(void);
void xhci_poll(void);
