// sigaltstack: altstack_call sets the stack, arch/*/sigframe.c asks altstack_active
// and altstack_state while it builds a signal frame.
#include <kernel/signal.h>
#include <arch/abi.h>

bool altstack_active(struct task *t)
{
    return t->saved->usp - t->alt.sp < t->alt.size;
}

struct altstack altstack_state(struct task *t)
{
    struct altstack s = t->alt;
    s.flags = s.size ? altstack_active(t) : 2;
    return s;
}

long altstack_call(struct task *t, uint64_t *a)
{
    struct altstack old = altstack_state(t), new;
    if (a[0]) {
        if (copy_from_user(&t->proc->mm->space, &new, a[0], sizeof new))
            return -EFAULT;
        if (altstack_active(t))
            return -EPERM;
        if (new.flags == 2)
            new = (struct altstack){0};
        else if (new.flags)
            return -EINVAL;
        else if (new.size < MIN_ALTSTACK)
            return -ENOMEM;
    }
    if (a[1] && copy_to_user(&t->proc->mm->space, a[1], &old, sizeof old))
        return -EFAULT;
    if (a[0])
        t->alt = new;
    return 0;
}
