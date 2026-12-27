// Internal raw API adapters. Each socket owns one PCB until close or error.
// All callbacks run with IRQs masked and never sleep.
#pragma once
#include <kernel/net.h>
#include <kernel/unix.h>
#include <lwip/tcp.h>
#include <lwip/udp.h>
#include <lwip/raw.h>
#include <lwip/sys.h>
struct inet {
    union {
        struct tcp_pcb *tcp;
        struct udp_pcb *udp;
        struct raw_pcb *raw;
        struct ip_pcb *ip;
    };
    bool connecting, connected, eof, v6, v6only;
    bool starved; // a writer found no room since the last OUT edge
    bool ping, recvttl; // ping: SOCK_DGRAM ICMP, kept as local type 3
    uint16_t ident;     // echo identifier, host order
    uint32_t filter;    // ICMP_FILTER, set bits drop that type
    uint32_t deadline;
    int reuseport;
    bool recverr, recverr6; // IP_RECVERR, IPV6_RECVERR
    struct message *errors; // read with MSG_ERRQUEUE
    bool lent; // SO_REUSEADDR set for a moment, see netns_share
};
struct ipv4 {
    uint16_t family, port;
    uint32_t ip;
    char pad[8];
};
struct ipv6 {
    uint16_t family, port;
    uint32_t flow, ip[4], scope;
};
extern struct netif eth;
extern bool inet_short; // a writer waits for lwIP memory, not for its peer
bool inet_pin(struct message *, struct pbuf *, unsigned);
void inet_errors_init(void);
void inet_errors_drop(struct inet *);
// net/netns.c
bool netns_address(uint32_t ip);
uint32_t netns_inner(struct netns *, uint32_t ip);
void netns_share(struct local *, bool);
bool netns_ioctl(struct task *, uint64_t *, int *result);
bool netns_proc(struct netns *, const char *);
void inet_tick(void);
unsigned inet_room(struct local *);
bool inet_writable(struct local *);
bool inet_enqueue(struct local *, struct pbuf *, unsigned, const ip_addr_t *, unsigned);
int inet_ident(struct local *, unsigned);
void inet_echo(struct inet *, struct pbuf *);
u8_t inet_icmp(void *, struct raw_pcb *, struct pbuf *, const ip_addr_t *);
void inet_name(struct local *, struct name *, const ip_addr_t *, unsigned);
int inet_option(struct task *, struct local *, uint64_t *);
err_t inet_accept(void *, struct tcp_pcb *, err_t);
err_t inet_connected(void *, struct tcp_pcb *, err_t);
int inet_config(unsigned, const void *);
void inet_manual(void);
void inet_resolver(void);
void inet_addresses6(void);
