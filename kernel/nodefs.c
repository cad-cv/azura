// Builds trees of generated files. Every function accepts a NULL parent and
// returns NULL then, so a caller can check only the end of a chain.
#include <kernel/nodefs.h>
#include <kernel/driver.h>
#include <kernel/notify.h>

struct dentry *node_dir(struct dentry *parent, const char *name)
{
    return parent ? create(parent, name, DIR | 0755, NULL) : NULL;
}

struct dentry *node_file(struct dentry *parent, const char *name, node_show *show, uintptr_t arg)
{
    struct dentry *d = parent ? create(parent, name, REG | 0444, NULL) : NULL;
    if (d) {
        d->node->show = show;
        d->node->arg = arg;
    }
    return d;
}

struct dentry *node_store(struct dentry *d, node_write *store)
{
    if (d) {
        d->node->store = store;
        d->node->mode |= 0200;
    }
    return d;
}

// One write holds the whole value, a newline at the end does not count.
long stream_write(struct task *t, struct dentry *d, uintptr_t src, size_t len)
{
    struct inode *n = d->node;
    char text[32];
    if (!n->store)
        return -EROFS;
    if (len >= sizeof text)
        return -EINVAL;
    if (copy_from_user(&t->proc->mm->space, text, src, len))
        return -EFAULT;
    text[len - (len && text[len - 1] == '\n')] = 0;
    long err = n->store(d, text);
    return err ? err : (long)len;
}

struct dentry *node_link(struct dentry *parent, const char *name, const char *target)
{
    struct dentry *d = parent ? create(parent, name, LINK | 0777, NULL) : NULL;
    if (!d || resize(d->node, length(target)))
        return NULL;
    inode_copy(d->node, 0, (void *)target, length(target), true);
    return d;
}

void node_text(struct inode *n)
{
    emit("%s\n", (const char *)n->arg);
}

struct dentry *node_path(struct dentry *d, const char *path)
{
    char name[64];
    while (d && *path) {
        size_t n = 0;
        while (*path && *path != '/' && n < sizeof name - 1)
            name[n++] = *path++;
        name[n] = 0;
        path += *path == '/';
        struct dentry *c = d->children;
        while (c && !same(c->name, name))
            c = c->next;
        d = c ? c : node_dir(d, name);
    }
    return d;
}

// Detach an entry with everything below it, unless something is mounted there.
// Open files and working directories keep their own references.
void prune_node(struct dentry *top)
{
    while (top) {
        struct dentry *d = top;
        while (d->children)
            d = d->children;
        if (d->mounts)
            return;
        bool last = d == top;
        detach(d);
        notify_entry(d, N_DELETE, 0);
        release(d);
        if (last)
            return;
    }
}
