// Single CPU raw API. The scheduler runs timers and netif input.
// Fixed pools bound control blocks, queued segments and packet storage.
#define NO_SYS 1
#define LWIP_SOCKET 0
#define LWIP_NETCONN 0
#define LWIP_STATS 0
#define LWIP_IPV6 1
// AArch64 reassembly metadata exceeds the inline fragment header.
#define IPV6_FRAG_COPYHEADER 1
#define LWIP_DHCP 1
#define LWIP_DHCP_DOES_ACD_CHECK 0
#define LWIP_DNS 1
#define LWIP_RAW 1
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_HAVE_LOOPIF 1
#define LWIP_NETIF_STATUS_CALLBACK 1
#define LWIP_TCP_KEEPALIVE 1
#define SO_REUSE 1
#define IP_SOF_BROADCAST 1
#define IP_FRAG 1
// Packets on the loopbacks of other network namespaces, see net/netns.c.
struct pbuf;
struct netif;
int netns_input(struct pbuf *, struct netif *);
#define LWIP_HOOK_IP4_INPUT(p, in) netns_input(p, in)
#define IP_REASSEMBLY 1
#define IP_REASS_MAX_PBUFS 128
#define MEMP_NUM_FRAG_PBUF 128
#define ARP_QUEUEING 1
#define ARP_QUEUE_LEN 48
#define MEMP_NUM_ARP_QUEUE 64
#define MEM_ALIGNMENT 8
#define MEM_SIZE (8 * 1024 * 1024)
#define MEMP_NUM_TCP_PCB 1024
#define MEMP_NUM_TCP_PCB_LISTEN 64
#define MEMP_NUM_UDP_PCB 1028
#define MEMP_NUM_RAW_PCB 18 // two belong to net/errors.c
#define MEMP_NUM_TCP_SEG 2048
#define PBUF_POOL_SIZE 512
#define PBUF_POOL_BUFSIZE 1536
// Loopback segment size. A device limits both directions by its MTU instead.
// The window stays below the default receive budget of a socket, so queued
// segments are never refused. SNDLOWAT, unused here, fails lwIP's own check.
#define TCP_MSS 32768
#define TCP_WND (6 * TCP_MSS)
#define LWIP_WND_SCALE 1
#define TCP_RCV_SCALE 2
#define TCP_SND_BUF (4 * TCP_MSS)
#define TCP_SND_QUEUELEN 512
#define TCP_OVERSIZE 1460
#define TCP_WND_UPDATE_THRESHOLD 16384
#define LWIP_DISABLE_TCP_SANITY_CHECKS 1
#define LWIP_CHECKSUM_CTRL_PER_NETIF 1 // none for TCP and UDP on loopback
#define TCP_LOCAL_PORT_RANGE_START 32768
// tcp_new_port checks after increment, udp_new_port before increment.
#define TCP_LOCAL_PORT_RANGE_END 61000
#define TCP_ENSURE_LOCAL_PORT_RANGE(p) (32768 + (p) % 28232)
#define UDP_LOCAL_PORT_RANGE_START 32768
#define UDP_LOCAL_PORT_RANGE_END 60999
#define UDP_ENSURE_LOCAL_PORT_RANGE(p) TCP_ENSURE_LOCAL_PORT_RANGE(p)
#define SYS_LIGHTWEIGHT_PROT 0
