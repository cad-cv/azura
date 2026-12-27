// First process of the boot archive. Checks the root= disk with e2fsck,
// mounts it and replaces itself with the /sbin/init found there. Any failure
// opens a BusyBox shell in the archive and retries once that shell exits.
// "growroot" on the command line enlarges the root to its disk, see grow.c.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mntent.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>
#include "fsck.h"
#include "grow.h"

#define NEWROOT "/newroot"

static char root[256];
static bool readonly, growing;

static bool fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("[init] ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    return false;
}

// The last root= and the last of ro and rw win, as in the kernel.
static bool command_line(void)
{
    char line[1100] = "";
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f || !fgets(line, sizeof line, f))
        fail("cannot read /proc/cmdline");
    if (f)
        fclose(f);
    for (char *word = strtok(line, " \n"); word; word = strtok(NULL, " \n")) {
        if (!strncmp(word, "root=", 5))
            snprintf(root, sizeof root, "%s", word + 5);
        else if (!strcmp(word, "ro") || !strcmp(word, "rw"))
            readonly = word[1] == 'o';
        else if (!strcmp(word, "growroot"))
            growing = true;
    }
    return *root;
}

// root=PARTUUID= names a partition by its entry in the GPT. The kernel shows it
// in the uevent file of the partition.
static bool resolve(void)
{
    if (strncmp(root, "PARTUUID=", 9))
        return true;
    DIR *d = opendir("/sys/class/block");
    for (struct dirent *e; d && (e = readdir(d));) {
        char path[300], line[128];
        snprintf(path, sizeof path, "/sys/class/block/%s/uevent", e->d_name);
        FILE *f = fopen(path, "r");
        bool found = false;
        while (f && fgets(line, sizeof line, f))
            found |= !strncmp(line, "PARTUUID=", 9) && !strncasecmp(line + 9, root + 9, strcspn(line + 9, "\n")) &&
                     strlen(root + 9) == strcspn(line + 9, "\n");
        if (f)
            fclose(f);
        if (found) {
            snprintf(root, sizeof root, "/dev/%.200s", e->d_name);
            closedir(d);
            return true;
        }
    }
    if (d)
        closedir(d);
    return fail("no partition has %s", root);
}

static bool device_mounted(void)
{
    FILE *f = setmntent("/proc/mounts", "r");
    if (!f)
        return true; // Unknown counts as mounted, so nothing gets repaired.
    bool found = false;
    for (struct mntent *m; (m = getmntent(f));)
        found |= !strcmp(m->mnt_fsname, root);
    endmntent(f);
    return found;
}

static bool check(void)
{
    struct stat st;
    if (!resolve())
        return false;
    // USB disks take a moment to spin up, or are plugged in only now.
    if (!strncmp(root, "/dev/sd", 7) && stat(root, &st)) {
        printf("[init] waiting for %s\n", root);
        for (int i = 0; i < 50 && stat(root, &st); i++)
            usleep(100000);
    }
    if (stat(root, &st))
        return fail("root device %s: %s", root, strerror(errno));
    if (!S_ISBLK(st.st_mode))
        return fail("root device %s is not a block device", root);
    if (device_mounted())
        return fail("%s is already mounted, so it was not checked. Unmount it first", root);
    bool larger = growing && !readonly && (grow_partition(root), grow_wanted(root));
    printf("[init] checking %s\n", root);
    pid_t pid = fork();
    if (!pid) {
        // resize2fs insists on a full check before.
        execl("/sbin/e2fsck", "e2fsck", larger ? "-fp" : "-p", root, (char *)NULL);
        fail("/sbin/e2fsck: %s", strerror(errno));
        _exit(8);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid)
        return fail("cannot run e2fsck: %s", strerror(errno));
    if (WIFSIGNALED(status))
        return fail("e2fsck died from signal %d", WTERMSIG(status));
    switch (fsck_action(status)) {
    case FSCK_BOOT:
        if (WEXITSTATUS(status))
            printf("[init] e2fsck repaired %s\n", root);
        if (larger && !grow_volume(root)) {
            growing = false; // the next boot tries again
            return check();
        }
        return true;
    case FSCK_REBOOT:
        printf("[init] e2fsck repaired %s and asked for a reboot\n", root);
        sync();
        reboot(RB_AUTOBOOT);
        return fail("reboot: %s", strerror(errno));
    default:
        return fail("e2fsck could not repair %s (exit code %d)", root, WEXITSTATUS(status));
    }
}

static bool usable(void)
{
    struct stat st;
    if (access(NEWROOT "/sbin/init", X_OK) || stat(NEWROOT "/sbin/init", &st) || !S_ISREG(st.st_mode))
        return fail("%s has no executable /sbin/init", root);
    const char *needed[] = {NEWROOT "/dev", NEWROOT "/proc", NEWROOT "/tmp", NEWROOT "/run"};
    for (int i = 0; i < 4; i++)
        if (stat(needed[i], &st) || !S_ISDIR(st.st_mode))
            return fail("%s has no directory %s", root, needed[i] + strlen(NEWROOT));
    return true;
}

static bool mount_root(void)
{
    if (mount(root, NEWROOT, "ext4", MS_RDONLY, NULL))
        return fail("mount %s: %s", root, strerror(errno));
    if (!usable()) {
        umount(NEWROOT);
        return false;
    }
    if (!readonly && mount(root, NEWROOT, NULL, MS_REMOUNT, NULL))
        fail("WARNING: %s stays read-only: %s", root, strerror(errno));
    return true;
}

// Free the archive's memory. Never leave the filesystem that dev names.
static void discard(int dir, dev_t dev)
{
    DIR *d = fdopendir(dir);
    if (!d)
        return;
    for (struct dirent *e; (e = readdir(d));) {
        struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") ||
            fstatat(dir, e->d_name, &st, AT_SYMLINK_NOFOLLOW) || st.st_dev != dev)
            continue;
        if (S_ISDIR(st.st_mode)) {
            int sub = openat(dir, e->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (sub >= 0)
                discard(sub, dev);
        }
        unlinkat(dir, e->d_name, S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0);
    }
    closedir(d);
}

// Disks from before sysfs have no mount point. Do without it on a read-only one.
static bool sysfs(void)
{
    if (!access("/sys/devices", F_OK) && (!mkdir(NEWROOT "/sys", 0755) || errno == EEXIST) &&
        mount("/sys", NEWROOT "/sys", NULL, MS_MOVE, NULL))
        return false;
    return true;
}

// Only returns if a step failed. Past the move there is no way back, and
// leaving main makes the kernel report the dead init.
static bool switch_root(char **argv)
{
    struct stat old, new;
    if (mount("/dev", NEWROOT "/dev", NULL, MS_MOVE, NULL) ||
        mount("/proc", NEWROOT "/proc", NULL, MS_MOVE, NULL) ||
        mount("tmpfs", NEWROOT "/tmp", "tmpfs", 0, NULL) ||
        mount("tmpfs", NEWROOT "/run", "tmpfs", 0, NULL) ||
        mount("tmpfs", NEWROOT "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") ||
        chmod(NEWROOT "/tmp", 01777) || chmod(NEWROOT "/run", 0755) ||
        !sysfs() ||
        stat("/", &old) || chdir(NEWROOT) || stat(".", &new) || old.st_dev == new.st_dev ||
        mount(".", "/", NULL, MS_MOVE, NULL))
        return fail("switch root: %s", strerror(errno));
    int dir = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0)
        discard(dir, old.st_dev);
    if (chroot(".") || chdir("/"))
        return fail("chroot: %s", strerror(errno));
    execv("/sbin/init", argv);
    return fail("/sbin/init: %s", strerror(errno));
}

// A session leader that exits revokes the console from everyone who had it
// open, this process included.
static void reopen(void)
{
    int fd = open("/dev/console", O_RDWR);
    if (fd < 0)
        return;
    for (int i = 0; i < 3; i++)
        if (fd != i)
            dup2(fd, i);
    if (fd > 2)
        close(fd);
}

static void emergency(void)
{
    printf("[init] EMERGENCY SHELL, %s is not mounted\n"
           "  e2fsck -f %s       repair by hand\n"
           "  mount -t ext4 -o ro %s /mnt    look at the files\n"
           "  exit                       check again and boot\n"
           "  poweroff -f, reboot -f     stop here\n", root, root, root);
    pid_t pid = fork();
    if (!pid) {
        setsid();
        reopen();
        ioctl(0, TIOCSCTTY, 1);
        execl("/bin/sh", "-sh", (char *)NULL);
        fail("/bin/sh: %s", strerror(errno));
        _exit(127);
    }
    // Orphans of the shell end up here too.
    for (pid_t got; (got = wait(NULL)) != pid;)
        if (got < 0 && errno != EINTR)
            break;
    sleep(1);
    reopen();
}

int main(int argc, char **argv)
{
    (void)argc;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!command_line()) {
        execv("/sbin/init", argv);
        fail("/sbin/init: %s", strerror(errno));
        return 1;
    }
    while (!check() || !mount_root())
        emergency();
    switch_root(argv);
    return 1;
}
