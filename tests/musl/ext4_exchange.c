// RENAME_EXCHANGE on ext4, before and after a remount.
#define EXT4
#include "exchange.c"

int main(void)
{
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    exchange();
    ino_t one = ino_of("one"), sub = ino_of("e/sub");
    CHECK(!chdir("/") && !umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    CHECK(ino_of("one") == one && ino_of("e/sub") == sub && ino_of("e/sub/..") == ino_of("e"));
    remove_all();
    CHECK(!chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    puts("exchange ok");
    return 0;
}
