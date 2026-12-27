// Network calls that need privilege: low ports, raw sockets and interface
// changes. A child without capabilities is refused what main may do.
#include "cred.h"
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>

static int low(int type)
{
    int fd = socket(AF_INET, type, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(81)};
    CHECK(fd >= 0);
    int err = bind(fd, (void *)&a, sizeof a);
    CHECK(!close(fd) || 1);
    return err;
}

static void user(void)
{
    DENY(low(SOCK_STREAM), EACCES);
    DENY(low(SOCK_DGRAM), EACCES);
    DENY(socket(AF_INET, SOCK_RAW, IPPROTO_ICMP), EPERM);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(8081)};
    CHECK(fd >= 0 && !bind(fd, (void *)&a, sizeof a));
    struct ifreq r = {.ifr_name = "eth0"};
    CHECK(!ioctl(fd, SIOCGIFFLAGS, &r));
    DENY(ioctl(fd, SIOCSIFFLAGS, &r), EPERM);
    CHECK(!ioctl(fd, SIOCGIFMTU, &r));
    DENY(ioctl(fd, SIOCSIFMTU, &r), EPERM);
    CHECK(!close(fd));
}

int main(void)
{
    CHECK(!low(SOCK_STREAM) && !low(SOCK_DGRAM));
    int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    CHECK(fd >= 0 && !close(fd));
    CHECK(!as_user(1000, 1000, NULL, 0, user));
    puts("inetuser ok");
}
