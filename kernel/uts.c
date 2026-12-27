// Host and domain name. uts_call serves uname, sethostname and setdomainname.
#include <kernel/sysno.h>
#include <kernel/vfs.h>
#include <kernel/ns.h>
#include <arch/abi.h>

long uts_call(struct task *t, uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    struct utsns *u = uts_of(t);
    if (a[8] == SYS_uname) {
        char uts[6][65] = {"Azura", "", "0.1", "M10", MACHINE_NAME, ""};
        memcpy(uts[1], u->node, sizeof u->node);
        memcpy(uts[5], u->domain, sizeof u->domain);
        return copy_to_user(s, a[0], uts, sizeof uts);
    }
    if (!ns_capable(t, u->ns.owner, CAP_SYS_ADMIN))
        return -EPERM;
    if ((int)a[1] < 0 || (int)a[1] > 64)
        return -EINVAL;
    char name[65] = {0};
    if (a[1] && copy_from_user(s, name, a[0], (int)a[1]))
        return -EFAULT;
    memcpy(a[8] == SYS_sethostname ? u->node : u->domain, name, sizeof name);
    return 0;
}
