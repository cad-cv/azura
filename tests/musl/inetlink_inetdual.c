// The _inetdual suffix boots with net=dual. getifaddrs must list the IPv6
// loopback address and at least the link-local address of eth0.
#include "inet.h"
#include <ifaddrs.h>
#include <net/if.h>
#include <unistd.h>

int main(void)
{
    struct ifaddrs *list = NULL;
    unsigned seen = 0;
    assert(!getifaddrs(&list));
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        assert(i->ifa_addr);
        if (i->ifa_addr->sa_family != AF_INET6)
            continue;
        struct sockaddr_in6 *a = (void *)i->ifa_addr, *m = (void *)i->ifa_netmask;
        int eth = !strcmp(i->ifa_name, "eth0");
        assert(eth || !strcmp(i->ifa_name, "lo"));
        assert(m->sin6_addr.s6_addr[7] == 255 && m->sin6_addr.s6_addr[8] == (eth ? 0 : 255));
        if (!eth)
            assert(IN6_IS_ADDR_LOOPBACK(&a->sin6_addr));
        else if (IN6_IS_ADDR_LINKLOCAL(&a->sin6_addr)) {
            assert(a->sin6_scope_id == 2);
            seen |= 2;
        }
        seen |= !eth;
    }
    assert(seen == 3);
    freeifaddrs(list);
    puts("inetlink6 ok");
}
