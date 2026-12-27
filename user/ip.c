// BusyBox ip for the single virtio interface. Display through ifconfig
// and route, mutate via standard link ioctls and atomic address requests.
#include "libbb.h"
#include "netctl.h"
#include <net/if.h>
#include <arpa/inet.h>

static void configure(unsigned op, void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0 || ioctl(s, op, arg) < 0)
        bb_perror_msg_and_die("ip");
    close(s);
}
static int action(const char *word)
{
    if (!strcmp(word, "add"))
        return NET_ADD;
    if (!strcmp(word, "replace"))
        return NET_REPLACE;
    if (!strcmp(word, "del"))
        return NET_DELETE;
    bb_show_usage();
}
static void device(char *dst, const char *name)
{
    if (!name || strlen(name) >= IFNAMSIZ)
        bb_show_usage();
    strcpy(dst, name);
}
static int change_link(int argc, char **argv)
{
    struct ifreq r = {0};
    int i = 3;
    if (i < argc && !strcmp(argv[i], "dev"))
        i++;
    if (i + 2 > argc)
        bb_show_usage();
    device(r.ifr_name, argv[i++]);
    if (!strcmp(argv[i], "mtu") && argc == i + 2) {
        r.ifr_mtu = xatou_range(argv[i + 1], 1280, 1500);
        configure(SIOCSIFMTU, &r);
    } else if (argc == i + 1 && (!strcmp(argv[i], "up") || !strcmp(argv[i], "down"))) {
        r.ifr_flags = !strcmp(argv[i], "up") ? IFF_UP : 0;
        configure(SIOCSIFFLAGS, &r);
    } else
        bb_show_usage();
    return 0;
}
static int change_ip(int argc, char **argv, int route)
{
    struct net_config req = {0};
    req.action = action(argv[2]);
    int i = 3;
    if (route) {
        if (i == argc || strcmp(argv[i++], "default"))
            bb_show_usage();
        if (req.action != NET_DELETE) {
            if (i + 2 > argc || strcmp(argv[i++], "via") ||
                inet_pton(AF_INET, argv[i++], req.bytes) != 1)
                bb_show_usage();
        }
        req.family = AF_INET;
    } else {
        if (i == argc)
            bb_show_usage();
        char *addr = argv[i++], *prefix = strchr(addr, '/');
        if (prefix)
            *prefix++ = 0;
        req.family = strchr(addr, ':') ? AF_INET6 : AF_INET;
        unsigned bits = req.family == AF_INET6 ? 128 : 32;
        req.prefix = prefix ? xatou_range(prefix, 0, bits) : bits;
        if (inet_pton(req.family, addr, req.bytes) != 1)
            bb_show_usage();
    }
    if (i == argc && route)
        device(req.name, "eth0");
    else if (argc == i + 2 && !strcmp(argv[i], "dev"))
        device(req.name, argv[i + 1]);
    else
        bb_show_usage();
    configure(route ? NET_GATEWAY : NET_ADDRESS, &req);
    return 0;
}
int ip_main(int argc, char **argv) MAIN_EXTERNALLY_VISIBLE;
int ip_main(int argc, char **argv)
{
    if (argc < 2)
        bb_show_usage();
    const char *cmd = argv[1];
    int route = !strcmp(cmd, "route") || !strcmp(cmd, "r");
    int link = !strcmp(cmd, "link") || !strcmp(cmd, "l");
    int addr = !strcmp(cmd, "addr") || !strcmp(cmd, "address") || !strcmp(cmd, "a");
    if (!route && !link && !addr)
        bb_show_usage();
    int i = 2;
    if (i < argc) {
        if (!strcmp(argv[i], "show") || !strcmp(argv[i], "list"))
            i++;
        else if (link && !strcmp(argv[i], "set"))
            return change_link(argc, argv);
        else if (!link && strcmp(argv[i], "dev"))
            return change_ip(argc, argv, route);
    }
    if (route) {
        if (i != argc)
            bb_show_usage();
        execl("/bin/busybox", "route", "-n", (char *)NULL);
    } else {
        if (i < argc && !strcmp(argv[i], "dev"))
            i++;
        if (argc > i + 1)
            bb_show_usage();
        execl("/bin/busybox", "ifconfig", argv[i], (char *)NULL);
    }
    bb_perror_msg_and_die("ip");
}
