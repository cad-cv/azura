// Repeated mount teardown must return all VFS metadata and cache pages.
// Compare the actual guest allocator counters after each cycle.
#include <assert.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    long pages = syscall(10000), heap = syscall(10005);
    for (int i = 0; i < 1000; i++) {
        assert(!mount("/dev/vda", "/mnt", "ext4", MS_RDONLY, NULL));
        assert(!umount("/mnt"));
        assert(syscall(10000) == pages && syscall(10005) == heap);
    }
    assert(!rmdir("/mnt"));
    return 0;
}
