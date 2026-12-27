// Ownership, modes and permission checks on ext4, kept across a remount.
// An unprivileged child writes, main verifies as root after mounting again.
#include "cred.h"

static void user(void) // 1000:1000 with group 500
{
    CHECK(!chdir("/mnt"));
    DENY(open("root600", O_RDONLY), EACCES);
    DENY(open("new", O_CREAT | O_WRONLY, 0600), EACCES);
    DENY(mkdir("new", 0700), EACCES);
    DENY(unlink("sticky/root"), EPERM);
    DENY(chown("sticky/root", 1000, -1), EPERM);
    int fd = open("team/file", O_CREAT | O_RDWR, 0660);
    CHECK(fd >= 0 && write(fd, "mine", 4) == 4 && !close(fd));
    CHECK(!mkdir("team/dir", 0770) && !symlink("file", "team/link"));
    CHECK(!chmod("team/file", 06750));
    fd = open("team/file", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && !close(fd) && mode_of("team/file") == 0750);
    CHECK(!chmod("team/file", 02750));
}

int main(void)
{
    umask(0);
    CHECK(!mkdir("/mnt", 0755) && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    CHECK(!chmod("/mnt", 0755) && !mkdir("/mnt/team", 0770) && !chown("/mnt/team", 0, 500));
    CHECK(!chmod("/mnt/team", 02770) && !mkdir("/mnt/sticky", 01777));
    put("/mnt/root600", 0600, 0, 0);
    put("/mnt/sticky/root", 0666, 0, 0);
    put("/mnt/big", 0644, 70000, 80000); // IDs above 16 bits
    const gid_t team = 500;
    CHECK(!as_user(1000, 1000, &team, 1, user));
    CHECK(!umount("/mnt") && !mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    struct stat st;
    CHECK(!stat("/mnt/team/file", &st) && st.st_uid == 1000 && st.st_gid == 500);
    CHECK((st.st_mode & 07777) == 02750 && st.st_size == 4);
    CHECK(!stat("/mnt/team/dir", &st) && st.st_uid == 1000 && st.st_gid == 500 && (st.st_mode & 07777) == 02770);
    CHECK(!lstat("/mnt/team/link", &st) && st.st_uid == 1000);
    CHECK(!stat("/mnt/big", &st) && st.st_uid == 70000 && st.st_gid == 80000);
    CHECK(!umount("/mnt") && !rmdir("/mnt"));
    puts("ext4_users ok");
}
