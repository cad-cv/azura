// Check user/fsck.h against all 256 e2fsck exit codes and death by signal.
#include <stdio.h>
#include <stdlib.h>
#include "../user/fsck.h"

static void expect(int status, enum fsck_action want)
{
    if (fsck_action(status) != want) {
        printf("FAIL status=0x%x got=%d want=%d\n", status, fsck_action(status), want);
        exit(1);
    }
}

int main(void)
{
    for (int code = 0; code < 256; code++)
        expect(code << 8, code > 3 ? FSCK_SHELL : code > 1 ? FSCK_REBOOT : FSCK_BOOT);
    expect(9, FSCK_SHELL);          // SIGKILL
    expect(11 | 0x80, FSCK_SHELL);  // SIGSEGV with core bit
    puts("PASS fsck_codes");
}
