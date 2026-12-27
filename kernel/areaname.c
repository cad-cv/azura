// Names of anonymous memory, given by prctl(PR_SET_VMA) and shown in maps.
// mdwe_prctl keeps memory from turning executable (PR_SET_MDWE), for good.
// Equal names are one object, which goes with the last region that has it.
#include <kernel/vfs.h>
#include <kernel/ref.h>

#define NAME sizeof((struct area_name *)0)->text // with the final 0
static struct area_name *names;

// The last owner needs the kernel lock, see discard in kernel/regions.c.
void area_name_put(struct area_name *a)
{
    if (!a || !ref_drop(&a->refs))
        return;
    struct area_name **p = &names;
    while (*p != a)
        p = &(*p)->next;
    *p = a->next;
    kfree(a);
}

static struct area_name *intern(const char *text)
{
    struct area_name *a = names;
    while (a && !same(a->text, text))
        a = a->next;
    if (!a && (a = kmalloc(sizeof *a))) {
        a->next = names;
        a->refs = 0;
        memcpy(a->text, text, length(text) + 1);
        names = a;
    }
    if (a)
        ref_get(&a->refs);
    return a;
}

long area_prctl(struct task *t, const uint64_t *a)
{
    struct space *s = &t->proc->mm->space;
    char name[NAME];
    struct area_name *label = NULL;
    if (a[1]) // only PR_SET_VMA_ANON_NAME
        return -EINVAL;
    for (unsigned i = 0; a[4]; i++) {
        if (i == NAME)
            return -EINVAL;
        if (copy_from_user(s, name + i, a[4] + i, 1))
            return -EFAULT;
        char c = name[i];
        if (!c)
            break;
        if (c < 32 || c > 126 || c == '\\' || c == '`' || c == '$' || c == '[' || c == ']')
            return -EINVAL;
    }
    uintptr_t lo = a[2], hi = lo + ((a[3] + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1));
    if (lo % PAGE_SIZE || hi < lo || (a[3] && hi == lo))
        return -EINVAL;
    if (hi == lo)
        return 0;
    if (hi > USER_TOP)
        return -ENOMEM;
    if (a[4] && !(label = intern(name)))
        return -ENOMEM;
    long err = region_name(s, lo, hi, label);
    area_name_put(label);
    return err;
}

long mdwe_prctl(struct image *im, const uint64_t *a)
{
    bool set = a[0] == 65;
    if (a[2] || a[3] || a[4] || (!set && a[1]))
        return -EINVAL;
    if (!set)
        return im->mdwe;
    if ((a[1] & ~3UL) || a[1] == 2) // REFUSE_EXEC_GAIN, NO_INHERIT only with it
        return -EINVAL;
    if (im->mdwe && im->mdwe != a[1])
        return -EPERM;
    im->mdwe = a[1];
    return 0;
}

bool mdwe_denies(struct image *im, uintptr_t lo, uintptr_t hi, unsigned prot)
{
    if (!(im->mdwe & 1) || !(prot & 4) || lo == hi)
        return false;
    for (struct region *r; lo < hi; lo = r->end) {
        if (!(r = region_find(im->space.root, lo)))
            return false; // region_protect reports the hole
        if ((prot & 2) || !(r->prot & 4))
            return true;
    }
    return false;
}
