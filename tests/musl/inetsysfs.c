// /sys/class/net against ifreq and /proc/net/dev. Counters grow with traffic.
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("inetsysfs line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
static char buf[256];
static char *text(const char *name, const char *field)
{
    char path[128];
    snprintf(path, sizeof path, "/tmp/sys/class/net/%s/%s", name, field);
    FILE *f = fopen(path, "r");
    *buf = 0;
    if (f) {
        fgets(buf, sizeof buf, f);
        fclose(f);
    }
    buf[strcspn(buf, "\n")] = 0;
    return buf;
}

int main(void)
{
    CHECK(!mkdir("/tmp/sys", 0755) && !mount("sysfs", "/tmp/sys", "sysfs", 0, NULL));
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq r = {.ifr_name = "eth0"};
    CHECK(!ioctl(fd, SIOCGIFHWADDR, &r));
    unsigned char *m = (void *)r.ifr_hwaddr.sa_data;
    char mac[32];
    snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    CHECK(!strcmp(text("eth0", "address"), mac) && !strcmp(text("lo", "address"), "00:00:00:00:00:00"));
    CHECK(!strcmp(text("eth0", "operstate"), "up") && !strcmp(text("lo", "operstate"), "unknown"));
    CHECK(!strcmp(text("eth0", "flags"), "0x1003") && !strcmp(text("lo", "flags"), "0x9"));
    CHECK(!ioctl(fd, SIOCGIFINDEX, &r) && atoi(text("eth0", "ifindex")) == r.ifr_ifindex);
    r.ifr_mtu = 1400;
    CHECK(!strcmp(text("eth0", "mtu"), "1500") && !ioctl(fd, SIOCSIFMTU, &r) && !strcmp(text("eth0", "mtu"), "1400"));
    long bytes = atol(text("eth0", "statistics/tx_bytes")), packets = atol(text("eth0", "statistics/tx_packets"));
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(0x0a000202)};
    CHECK(sendto(fd, mac, 17, 0, (void *)&to, sizeof to) == 17);
    usleep(200000);
    CHECK(atol(text("eth0", "statistics/tx_bytes")) >= bytes + 17 && atol(text("eth0", "statistics/tx_packets")) > packets);
    CHECK(!strcmp(text("eth0", "statistics/rx_errors"), "0"));
    CHECK(!close(fd) && !umount("/tmp/sys") && !rmdir("/tmp/sys"));
    puts("inetsysfs ok");
    return 0;
}
