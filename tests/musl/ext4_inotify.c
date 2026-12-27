// The inotify test on ext4, then a watch that ends with an unmount.
#define ROOT "/mnt"
#define MAIN on_disk
int on_disk(void);
#include "inotify.c"
#include <sys/mount.h>

int main(void)
{
    assert(!mkdir("/mnt", 0755));
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    on_disk();
    have = at = 0;
    in = inotify_init1(IN_NONBLOCK);
    assert(!mkdir("/mnt/kept", 0755));
    int w = inotify_add_watch(in, "/mnt/kept", IN_ALL_EVENTS);
    assert(!chdir("/") && w == 1 && !umount("/mnt"));
    WANT(w, IN_UNMOUNT, "");
    WANT(w, IN_IGNORED, "");
    NONE();
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    assert(!rmdir("/mnt/kept") && !umount("/mnt") && !rmdir("/mnt"));
    puts("ext4_inotify ok");
}
