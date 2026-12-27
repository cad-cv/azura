// Wait queues. All of it runs under the kernel lock and touches no state but
// its own.
#include <kernel/boot.h>
#include <kernel/vfs.h>
#include <kernel/poll.h>
#include <kernel/uring.h>

static struct wait_queue pollers; // tasks that only wait for links or a timeout

static void unlink(struct poll_link *l)
{
    if ((*l->prev = l->next))
        l->next->prev = l->prev;
}

// IRQs remain masked from the predicate check through enqueue, and from
// unlink through descriptor teardown.
void cancel_wait(struct task *t)
{
    if (t->queue) {
        if ((*t->wait_prev = t->wait_next))
            t->wait_next->wait_prev = t->wait_prev;
        t->queue = NULL;
        t->wait_next = NULL;
    }
    if (t->links) {
        for (unsigned i = 0; i < t->nlinks; i++)
            unlink(&t->links[i]);
        if (t->links != t->near)
            kfree(t->links);
        t->links = NULL;
        t->nlinks = 0;
    }
    t->wake = 0;
    t->wall = false;
}

void sleep_on(struct task *t, struct wait_queue *q, uint64_t deadline)
{
    if (t->queue) // would tie the list into a loop, which wake_all never leaves
        panic("task is on a wait queue already");
    t->queue = q;
    if ((t->wait_next = q->head))
        q->head->wait_prev = &t->wait_next;
    t->wait_prev = &q->head;
    q->head = t;
    t->wake = deadline;
    if (deadline)
        task_timed(t);
    t->state = WAITING;
}

static void wake(struct task *t)
{
    cancel_wait(t);
    task_ready(t);
}

void wake_all(struct wait_queue *q)
{
    while (q->head)
        wake(q->head);
}

// Everybody who sleeps until this object changes, without counting an edge.
void edges_wake(struct edges *e)
{
    if (e->requests.head)
        uring_wake(e);
    else if (uring_loose)
        uring_kick = true; // some request may be able to finish
    while (e->links)
        wake(e->links->task);
}

// Room for n links. poll_add must not be called more often than that.
bool poll_reserve(struct task *t, unsigned n)
{
    t->nlinks = 0;
    t->links = n <= sizeof t->near / sizeof *t->near ? t->near : kmalloc(n * sizeof *t->links);
    return t->links;
}

void poll_add(struct task *t, struct file *f)
{
    if (!f || !f->edges)
        return;
    struct poll_link *l = &t->links[t->nlinks++], **head = &f->edges->links;
    *l = (struct poll_link){.next = *head, .prev = head, .task = t, .file = f};
    if (*head)
        (*head)->prev = &l->next;
    *head = l;
}

void poll_sleep(struct task *t, uint64_t deadline)
{
    sleep_on(t, &pollers, deadline);
}

// Until either object changes. The second one may be absent.
void sleep_on_files(struct task *t, struct file *a, struct file *b)
{
    poll_reserve(t, 2);
    poll_add(t, a);
    if (b != a)
        poll_add(t, b);
    poll_sleep(t, 0);
}

// The description goes away, so those who polled it look again.
void edges_leave(struct file *f)
{
    for (struct poll_link *l = f->edges->links; l;)
        if (l->file == f) {
            wake(l->task); // may remove more than one link
            l = f->edges->links;
        } else
            l = l->next;
}
