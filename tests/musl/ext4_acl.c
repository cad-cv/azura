// POSIX ACLs on ext4: the common cases, a remount, and lists that Linux tools
// wrote. tests/disk.py reads the ones left here with debugfs.
#define EXT4
#include "acl.c"

static void guest(void) // 4321, named by the host
{
    int fd = open("foreign", O_RDWR);
    CHECK(fd >= 0 && !close(fd));
    CHECK(!close(open("foreigndir/new", O_CREAT | O_RDWR, 0666)));
}

int main(void)
{
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    CHECK(is("foreign", ACCESS, 5, acl(5, UO, 6, NO, U, 6, 4321, GO, 4, NO, M, 6, NO, O, 0, NO)) && !as_user(4321, 4321, NULL, 0, guest));
    CHECK(is("foreigndir/new", ACCESS, 5, acl(5, UO, 6, NO, U, 7, 4321, GO, 5, NO, M, 6, NO, O, 4, NO)));
    acls();
    CHECK(!setxattr("masked", "user.note", "hi", 2, 0));
    CHECK(!chdir("/") && !umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL) && !chdir("/mnt"));
    CHECK(is("masked", ACCESS, 5, acl(5, UO, 6, NO, U, 7, 1000, GO, 4, NO, M, 4, NO, O, 0, NO)) && mode_of("masked") == 0640);
    CHECK(is("team/sub", DEFAULT, 5, acl(5, UO, 7, NO, U, 7, 1000, GO, 5, NO, M, 7, NO, O, 5, NO)));
    CHECK(getxattr("masked", "user.note", NULL, 0) == 2 && !as_user(1002, 1002, NULL, 0, eve));
    CHECK(!removexattr("barred", ACCESS) && mode_of("barred") == 0674);
    CHECK(!chdir("/") && !umount("/mnt") && !rmdir("/mnt"));
    puts("acl ok");
    return 0;
}
