// /sys/class/net: attributes and counters of lo and eth0.
#include "internal.h"
#include <kernel/sysdev.h>

enum { ADDRESS, BROADCAST, MTU, STATE, FLAGS, CARRIER, INDEX, KIND, QUEUE, ADDR_LEN, ZERO_FIELD,
       RX_BYTES, RX_PACKETS, TX_BYTES, TX_PACKETS, TX_DROPS };

static void show(struct inode *n)
{
    bool lo = n->arg & 1, up = lo || netif_is_up(&eth);
    switch (n->arg >> 1) {
    case ADDRESS: case BROADCAST:
        for (unsigned i = 0; i < 6; i++)
            emit("%s%02x", i ? ":" : "", lo ? 0UL : n->arg >> 1 == BROADCAST ? 255UL : (uint64_t)eth.hwaddr[i]);
        emit("\n");
        return;
    case MTU: emit("%u\n", lo ? 65536u : (unsigned)eth.mtu); return;
    case STATE: emit("%s\n", lo ? "unknown" : up ? "up" : "down"); return;
    // IFF_UP with LOOPBACK or BROADCAST and MULTICAST. RUNNING is not part of it.
    case FLAGS: emit("0x%x\n", lo ? 0x9UL : up ? 0x1003UL : 0x1002UL); return;
    case CARRIER: emit("%u\n", (unsigned)up); return;
    case INDEX: emit("%u\n", lo ? 1u : 2u); return;
    case KIND: emit("%u\n", lo ? 772u : 1u); return;
    case QUEUE: emit("128\n"); return;
    case ADDR_LEN: emit("6\n"); return;
    case RX_BYTES: emit("%l\n", lo ? 0UL : rx_bytes); return;
    case RX_PACKETS: emit("%l\n", lo ? 0UL : rx_packets); return;
    case TX_BYTES: emit("%l\n", lo ? 0UL : tx_bytes); return;
    case TX_PACKETS: emit("%l\n", lo ? 0UL : tx_packets); return;
    case TX_DROPS: emit("%l\n", lo ? 0UL : tx_drops); return;
    default: emit("0\n"); return;
    }
}

static bool interface(struct dentry *root, struct dentry *class, bool lo)
{
    static const struct { const char *name; unsigned field; } files[] = {
        {"address", ADDRESS}, {"broadcast", BROADCAST}, {"mtu", MTU}, {"operstate", STATE},
        {"flags", FLAGS}, {"carrier", CARRIER}, {"ifindex", INDEX}, {"iflink", INDEX},
        {"type", KIND}, {"tx_queue_len", QUEUE}, {"addr_len", ADDR_LEN}, {"dev_id", ZERO_FIELD},
    }, counters[] = {
        {"rx_bytes", RX_BYTES}, {"rx_packets", RX_PACKETS}, {"tx_bytes", TX_BYTES},
        {"tx_packets", TX_PACKETS}, {"tx_dropped", TX_DROPS}, {"rx_dropped", ZERO_FIELD},
        {"rx_errors", ZERO_FIELD}, {"tx_errors", ZERO_FIELD}, {"collisions", ZERO_FIELD},
        {"multicast", ZERO_FIELD}, {"rx_crc_errors", ZERO_FIELD}, {"rx_frame_errors", ZERO_FIELD},
        {"rx_fifo_errors", ZERO_FIELD}, {"tx_fifo_errors", ZERO_FIELD}, {"tx_carrier_errors", ZERO_FIELD},
    };
    struct dentry *dir = node_path(root, lo ? "devices/virtual/net/lo" : "devices/platform/virtio/net/eth0");
    struct dentry *stats = node_dir(dir, "statistics");
    bool ok = stats != NULL;
    for (unsigned i = 0; ok && i < sizeof files / sizeof *files; i++)
        ok = node_file(dir, files[i].name, show, files[i].field << 1 | lo);
    for (unsigned i = 0; ok && i < sizeof counters / sizeof *counters; i++)
        ok = node_file(stats, counters[i].name, show, counters[i].field << 1 | lo);
    return ok && sysdev_uevent(dir, "class/net", node_text,
                           (uintptr_t)(lo ? "INTERFACE=lo\nIFINDEX=1" : "INTERFACE=eth0\nIFINDEX=2")) &&
           node_link(class, lo ? "lo" : "eth0",
                     lo ? "../../devices/virtual/net/lo" : "../../devices/platform/virtio/net/eth0");
}

bool sysfs_net(struct dentry *root)
{
    struct dentry *class = node_path(root, "class/net");
    return class && (!net_active || (interface(root, class, true) && interface(root, class, false)));
}
