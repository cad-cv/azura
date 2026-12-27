// Decide what a finished e2fsck means for the boot. fsck_action takes the
// wait(2) status. tests/fsck.c checks every exit bit on the host.
#include <sys/wait.h>

enum fsck_action {
    FSCK_BOOT,   // clean, or every problem was corrected
    FSCK_REBOOT, // corrected, but e2fsck asks for a restart first
    FSCK_SHELL,  // errors remain, or the check itself failed
};

// The exit code is a bit mask: 1 corrected, 2 reboot needed, 4 errors left,
// 8 operational error, 16 usage, 32 cancelled, 128 shared library error.
// Anything besides 1 and 2, or a death by signal, leaves the disk unproven.
static inline enum fsck_action fsck_action(int status)
{
    if (!WIFEXITED(status) || (WEXITSTATUS(status) & ~3))
        return FSCK_SHELL;
    return WEXITSTATUS(status) & 2 ? FSCK_REBOOT : FSCK_BOOT;
}
