// First process when make bench-linux boots Alpine's kernel. main loads the
// modules listed in /modules/order, mounts the root disk and pseudo file
// systems, sets up lo and eth0 like QEMU's DHCP would and execs /sbin/init.
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <net/route.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static void check(int bad, const char *what)
{
    if (!bad)
        return;
    perror(what);
    sleep(1);
    exit(1);
}

static void modules(void)
{
    char name[128], path[160];
    FILE *f = fopen("/modules/order", "r");
    check(!f, "order");
    while (fscanf(f, "%127s", name) == 1) {
        snprintf(path, sizeof path, "/modules/%s", name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        check(fd < 0 || syscall(SYS_finit_module, fd, "", 0), name);
        close(fd);
    }
    fclose(f);
}

static void address(int s, struct ifreq *r, unsigned long request, const char *text)
{
    struct sockaddr_in *in = (void *)&r->ifr_addr;
    memset(in, 0, sizeof *in);
    in->sin_family = AF_INET;
    in->sin_addr.s_addr = inet_addr(text);
    check(ioctl(s, request, r), text);
}

static void network(void)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq r = {.ifr_name = "lo"};
    r.ifr_flags = IFF_UP | IFF_RUNNING;
    check(ioctl(s, SIOCSIFFLAGS, &r), "lo");
    strcpy(r.ifr_name, "eth0");
    address(s, &r, SIOCSIFADDR, "10.0.2.15");
    address(s, &r, SIOCSIFNETMASK, "255.255.255.0");
    r.ifr_flags = IFF_UP | IFF_RUNNING;
    check(ioctl(s, SIOCSIFFLAGS, &r), "eth0");
    struct rtentry route = {.rt_flags = RTF_UP | RTF_GATEWAY};
    struct sockaddr_in in = {.sin_family = AF_INET};
    memcpy(&route.rt_dst, &in, sizeof in);
    memcpy(&route.rt_genmask, &in, sizeof in);
    in.sin_addr.s_addr = inet_addr("10.0.2.2");
    memcpy(&route.rt_gateway, &in, sizeof in);
    check(ioctl(s, SIOCADDRT, &route), "route");
    close(s);
}

int main(void)
{
    mkdir("/dev", 0755);
    mkdir("/newroot", 0755);
    check(mount("dev", "/dev", "devtmpfs", 0, "mode=755"), "devtmpfs");
    // The kernel had no /dev/console to open for us.
    int fd = open("/dev/console", O_RDWR);
    for (int i = 0; i < 3; i++)
        dup2(fd, i);
    if (fd > 2)
        close(fd);
    modules();
    for (int i = 0; i < 1000 && access("/dev/vda", F_OK); i++)
        usleep(10000); // The driver probes on its own time.
    check(mount("/dev/vda", "/newroot", "ext4", 0, ""), "root");
    check(mount("/dev", "/newroot/dev", 0, MS_MOVE, 0), "move /dev");
    check(mount("proc", "/newroot/proc", "proc", 0, ""), "proc");
    check(mount("sys", "/newroot/sys", "sysfs", 0, ""), "sysfs");
    check(mkdir("/newroot/dev/pts", 0755) || mkdir("/newroot/dev/shm", 01777), "mkdir");
    check(mount("devpts", "/newroot/dev/pts", "devpts", 0, "gid=5,mode=620"), "devpts");
    check(mount("shm", "/newroot/dev/shm", "tmpfs", 0, "mode=1777"), "shm");
    // This kernel mounts these two as well.
    check(mount("tmpfs", "/newroot/tmp", "tmpfs", 0, "mode=1777"), "tmp");
    check(mount("tmpfs", "/newroot/run", "tmpfs", 0, "mode=755"), "run");
    network();
    check(chdir("/newroot") || mount(".", "/", 0, MS_MOVE, 0) || chroot(".") || chdir("/"), "switch root");
    execl("/sbin/init", "init", (char *)0);
    check(1, "/sbin/init");
}
