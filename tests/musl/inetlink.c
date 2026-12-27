// getifaddrs with a NIC must agree with the ifreq ioctls for lo and eth0.
// A pthread runs the same query, as btop's collector does.
#include "inet.h"
#include <ifaddrs.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <unistd.h>

static struct in_addr query(const char *name, int op)
{
    struct ifreq r = {0};
    strcpy(r.ifr_name, name);
    int s = sock(SOCK_DGRAM);
    assert(!ioctl(s, op, &r));
    close(s);
    return ((struct sockaddr_in *)&r.ifr_addr)->sin_addr;
}

static void *check(void *arg)
{
    struct ifaddrs *list = (void *)1;
    unsigned links = 0, addrs = 0;
    assert(!getifaddrs(&list));
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        int eth = !strcmp(i->ifa_name, "eth0");
        assert(eth || !strcmp(i->ifa_name, "lo"));
        assert(i->ifa_addr && i->ifa_flags & IFF_UP && i->ifa_flags & IFF_RUNNING);
        assert(eth == !(i->ifa_flags & IFF_LOOPBACK));
        if (i->ifa_addr->sa_family == AF_PACKET) {
            struct sockaddr_ll *ll = (void *)i->ifa_addr;
            assert(ll->sll_ifindex == 1 + eth && ll->sll_halen == 6 && i->ifa_data);
            unsigned *stats = i->ifa_data;
            assert(!eth || (stats[0] && stats[1] && stats[2] && stats[3]));
            links |= 1 << eth;
        } else if (i->ifa_addr->sa_family == AF_INET) {
            struct in_addr ip = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
            struct in_addr mask = ((struct sockaddr_in *)i->ifa_netmask)->sin_addr;
            assert(ip.s_addr == query(i->ifa_name, SIOCGIFADDR).s_addr);
            assert(mask.s_addr == query(i->ifa_name, SIOCGIFNETMASK).s_addr);
            if (eth)
                assert(((struct sockaddr_in *)i->ifa_broadaddr)->sin_addr.s_addr ==
                       query("eth0", SIOCGIFBRDADDR).s_addr);
            addrs |= 1 << eth;
        }
    }
    assert(links == 3 && addrs == 3);
    freeifaddrs(list);
    return arg;
}

int main(void)
{
    // Traffic in both directions so the eth0 counters are nonzero.
    struct sockaddr_in a = host(1);
    int s = sock(SOCK_STREAM);
    connect(s, SA(a), sizeof a);
    close(s);
    check(NULL);
    pthread_t t;
    assert(!pthread_create(&t, NULL, check, NULL) && !pthread_join(t, NULL));
    puts("inetlink ok");
}
