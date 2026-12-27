// Refreshes of the display, 60 a second by the clock. Clients wait for one with
// drm_wait_vblank or read events, which drm_post queues for finished page flips
// and drm_event_tick for requested refreshes.
#include "drm.h"
#include <kernel/poll.h>

static struct wait_queue readers;

void drm_wake(void) { wake_all(&readers); }

void drm_pause(struct task *t)
{
    sleep_on(t, &readers, monotonic_ns() + 16666667);
}

uint64_t drm_sequence(void) { return monotonic_ns() * 60 / 1000000000; }

bool drm_promise(struct drm_client *c)
{
    if (c->head - c->tail + c->promised >= DRM_EVENTS)
        return false;
    c->promised++;
    return true;
}

void drm_post(struct drm_client *c, uint64_t user, unsigned type)
{
    c->promised--;
    uint64_t us = monotonic_ns() / 1000;
    c->events[c->head++ % DRM_EVENTS] = (typeof(c->events[0])){
        type, sizeof c->events[0], user, us / 1000000, us % 1000000, drm_sequence(), 1};
    wake_all(&readers);
    edge(&c->edges, POLL_IN);
}

void drm_event_tick(void)
{
    uint64_t now = drm_sequence();
    for (struct drm_client *c = drm_clients; c < drm_clients + DRM_CLIENTS; c++)
        for (unsigned i = 0; c->open && i < sizeof c->waits / sizeof *c->waits; i++)
            if (c->waits[i].frame && c->waits[i].frame <= now) {
                c->waits[i].frame = 0;
                drm_post(c, c->waits[i].user, 1);
            }
}

static int queue(struct drm_client *c, uint64_t frame, uint64_t user)
{
    unsigned i = 0;
    while (i < sizeof c->waits / sizeof *c->waits && c->waits[i].frame)
        i++;
    if (i == sizeof c->waits / sizeof *c->waits || !drm_promise(c))
        return -ENOMEM;
    c->waits[i].frame = frame;
    c->waits[i].user = user;
    return 0;
}

// Block until a refresh or ask for an event. progress remembers the target
// across retries. The words are type, sequence, then the event's user data.
enum { RELATIVE = 1, EVENT = 1 << 26, NEXT_ON_MISS = 1 << 28 };
int drm_wait_vblank(struct task *t, struct drm_client *c, uint64_t *data)
{
    uint64_t now = drm_sequence(), target = t->progress;
    uint32_t type = data[0], sequence = data[0] >> 32;
    if (type & ~(uint32_t)(RELATIVE | EVENT | NEXT_ON_MISS))
        return -EINVAL; // also other CRTCs
    if (!target) {
        target = now + (type & RELATIVE ? sequence : (uint64_t)(int32_t)(sequence - (uint32_t)now));
        if ((type & NEXT_ON_MISS) && (int64_t)(target - now) <= 0)
            target = now + 1;
    }
    bool future = (int64_t)(target - now) > 0;
    if (type & EVENT) {
        data[0] = type | target << 32;
        return queue(c, future ? target : now, data[1]);
    }
    if (future && target - now < 600) {
        t->progress = target;
        sleep_on(t, &readers, (target * 1000000000 + 59) / 60);
        return 0;
    }
    uint64_t us = monotonic_ns() / 1000;
    data[0] = type | now << 32;
    data[1] = us / 1000000;
    data[2] = us % 1000000;
    return 0;
}

long drm_read(struct task *t, struct file *f, uintptr_t p, size_t len, long *offset, bool partial)
{
    struct drm_client *c = f->driver;
    long done = 0;
    (void)offset;
    if (c->head == c->tail) {
        if (partial || (f->flags & NONBLOCK))
            return -EAGAIN;
        sleep_on(t, &readers, 0);
        return 0;
    }
    while (c->tail != c->head && len - done >= sizeof c->events[0]) {
        if (copy_to_user(&t->proc->mm->space, p + done, &c->events[c->tail % DRM_EVENTS],
                         sizeof c->events[0]))
            return done ? done : -EFAULT;
        c->tail++;
        done += sizeof c->events[0];
    }
    return done;
}

int drm_events(struct file *f)
{
    struct drm_client *c = f->driver;
    return c->head != c->tail ? POLL_IN : 0;
}
