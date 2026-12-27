// kmain brings up serial output and selects the boot path. PID 1 is /init from
// the boot archive if there is one, otherwise /sbin/init of the mounted root.
// Test images run exactly one registered case per boot.
#include <kernel/boot.h>
#include <kernel/vfs.h>
#ifdef CONFIG_KTEST
#include "ktest.h"
#endif

void kmain(void)
{
    serial_init();
    console_bind(&serial_console);
    ram_detect();
#ifdef CONFIG_KTEST
    ktest_run();
#else
    vfs_init();
    static struct task init;
    init.root = init.cwd = vfs_root;
    const char *argv[] = {"init",
#ifdef BOOT_ASH
        "ash",
#endif
        NULL}, *env[] = {
#ifdef BOOT_ASH
        "BOOT_SHELL=ash",
#endif
        NULL};
    if ((lookup(&init, CWD, "/init", true, &init.exe) &&
         lookup(&init, CWD, "/sbin/init", true, &init.exe)) ||
        !elf_inode(&init.image, init.exe->node, argv, env) ||
        !run_tasks(&init, 1))
        panic("init startup");
    panic("init exited");
#endif
}
