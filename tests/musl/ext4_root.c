// Boot the same disk with default, ro and rw options. Leave it clean
// by remounting the live root read-only before each guest exits.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <unistd.h>

int main(void)
{
    struct statfs fs;
    assert(!statfs("/", &fs) && fs.f_type == 0xef53);
    int reader = open("/sbin/init", O_RDONLY);
    assert(reader >= 0);
    if (fs.f_flags & MS_RDONLY) {
        assert(open("/count", O_WRONLY) == -1 && errno == EROFS);
        assert(!mount(NULL, "/", NULL, MS_REMOUNT, NULL));
    }
    int writer = open("/count", O_RDWR);
    assert(writer >= 0);
    assert(mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL) == -1 && errno == EBUSY);
    char count = 0;
    assert(read(writer, &count, 1) == 1);
    assert(count < 3 && !!(fs.f_flags & MS_RDONLY) == (count == 1));
    count++;
    assert(pwrite(writer, &count, 1, 0) == 1 && !close(writer));
    assert(!mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL));
    assert(open("/count", O_RDWR) == -1 && errno == EROFS);
    assert(!close(reader));
    return 0;
}
