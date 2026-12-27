// Network card and scheduler boundary. net_irq posts work only.
// net_schedule returns an EL1 frame when the network task is runnable.
#pragma once
#include <kernel/user.h>
bool net_probe(unsigned char *);
bool net_irq(unsigned);
struct pbuf;
bool net_send(struct pbuf *);
void net_drain(void);
void net_input(void *, unsigned, bool lent); // a lent buffer ends in net_recycle
void net_recycle(void *);
// Another card than virtio-net, with the same meanings.
struct net_lower {
    bool (*send)(struct pbuf *);
    void (*recycle)(void *);
    void (*drain)(void);
    bool (*irq)(unsigned);
};
const struct net_lower *ena_find(unsigned char *mac); // or NULL
void net_init(void);
extern bool net_active, net_pending, net_dual;
struct frame *net_schedule(void);
unsigned net_rest(void); // ms until lwIP has something to do
extern unsigned long rx_bytes, tx_bytes, rx_packets, tx_packets, tx_drops;
