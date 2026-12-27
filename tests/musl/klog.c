// Check the first ENOSYS record and whole-record overflow
// through both syslog snapshots and the character device.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/klog.h>
#include <unistd.h>

static char buf[65537];
int main(void)
{
    int fd = open("/dev/kmsg", O_RDWR);
    assert(fd >= 0 && klogctl(10, NULL, 0) == 65536);
    assert(syscall(9999) == -1);
    assert(read(fd, buf, sizeof buf) > 0 && !strncmp(buf, "6,0,", 4));
    assert(strstr(buf, ",-;[ENOSYS] nr=9999") && strchr(buf, '\n'));
    int n = klogctl(3, buf, 65536);
    assert(n > 0);
    buf[n] = 0;
    assert(strstr(buf, "[ENOSYS] nr=9999"));
    char line[1000];
    memset(line, 'x', sizeof line);
    line[999] = '\n';
    for (int i = 0; i < 100; i++)
        assert(write(fd, line, sizeof line) == sizeof line);
    n = klogctl(3, buf, 65536);
    assert(n >= 60000 && n % 1000 == 0);
    for (int i = 0; i < n; i += 1000)
        assert(!memcmp(buf + i, line, sizeof line));
    assert(read(fd, buf, sizeof buf) > 1000 && !strncmp(buf, "6,", 2));
    puts("klog ok");
}
