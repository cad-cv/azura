// Waiters on futex words, shared by kernel/futex.c and kernel/futex_fast.c.
// The kernel lock or a share and the lock of the bucket guard them.
#pragma once
#include <kernel/spin.h>
#include <kernel/user.h>

struct bucket { struct wait_queue queue; struct spin lock; };
struct bucket *futex_bucket(struct futex_key);
bool futex_key_fast(struct space *, uintptr_t, bool priv, struct futex_key *);
struct task *futex_collect(struct bucket *, struct futex_key, unsigned count, unsigned mask, long *n); // for share_wake
