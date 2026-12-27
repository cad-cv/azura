// File capabilities on ext4: the common cases, a remount with and without
// nosuid. tests/disk.py reads those of full with debugfs.
#define EXT4
#define SELF "/bin/ext4_filecaps"
#include "filecaps.c"

int main(int argc, char **argv)
{
    if (argc == 4)
        return child(argv);
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chmod("/mnt", 0755) && !chdir("/mnt"));
    filecaps();
    CHECK(!chdir("/") && !umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    CHECK(granted("full") && !granted("quiet"));
    expect("full", RAW | BIND, RAW | BIND, 1);
    CHECK(!as_user(1000, 1000, NULL, 0, launch));
    CHECK(!chdir("/") && !umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", MS_NOSUID, NULL) && !chdir("/mnt"));
    expect("full", 0, 0, 0);
    CHECK(!as_user(1000, 1000, NULL, 0, launch));
    CHECK(!chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    puts("filecaps ok");
    return 0;
}
