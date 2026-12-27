// Clocks, expiry bookkeeping and anonymous descriptors built on them.
// kernel/time.c reads and sets clocks, posix_timer.c and timerfd.c use alarms.
#pragma once
#include <kernel/vfs.h>
#include <kernel/signal.h>
#include <arch/cpu.h>

uint64_t rtc_seconds(void); // since 1970, from the hardware clock

#define SECOND 1000000000UL
struct timespec { long sec, nsec; };
long timespec_ns(const struct timespec *); // -EINVAL unless normalized and in range
struct timespec ns_timespec(uint64_t);

// Time on a Linux clock ID, also the negative IDs of CPU clocks. Without a
// caller only IDs that name their process or thread resolve.
long clock_read(struct task *caller, int clock, uint64_t *ns);
long clock_set_call(struct task *, uint64_t *);
struct cputime { uint64_t user, system; };
struct cputime process_time(struct process *);

// The timer interrupt, see kernel/tick.c. A task that goes to sleep with wake
// set gets its deadline from the scheduler, everything else asks for one.
void tick_start(void);
void tick_resume(void);
void tick_woken(void);
uint64_t tick_idle_ns(unsigned cpu);
bool timer_irq(void);
void deadline_add(uint64_t ns);
void deadline_reset(void);
uint64_t tasks_expire(uint64_t now); // returns the next one, UINT64_MAX for none

// An absolute expiry on one clock. Zero is disarmed. alarm_advance returns how
// often it expired since last time, alarm_arm asks for the next interrupt. CPU
// clocks are only looked at in every tick.
struct alarm { int clock; uint64_t expires, interval; };
uint64_t alarm_advance(struct alarm *);
void alarm_arm(const struct alarm *);
void alarms_expire(uint64_t now);
void alarms_reset(void);
int alarm_get(struct task *, struct alarm *, uintptr_t out);
long alarm_set(struct task *, struct alarm *, int clock, bool absolute, uintptr_t spec, uintptr_t old);

void timers_tick(uint64_t now);
void timers_exit(struct process *);
void timer_taken(struct process *, struct siginfo *);
long timer_call(struct task *, uint64_t *);
long itimer_call(struct task *, uint64_t *);

void timerfd_tick(void);
void timerfd_clock_set(void);
long timerfd_call(struct task *, uint64_t *);
long signalfd_call(struct task *, uint64_t *);
void signalfd_notify(void);
bool signalfd_any(void);

long nice_call(struct task *, uint64_t *);
long sched_call(struct task *, uint64_t *);
void sched_inherit(struct task *, struct task *parent);
unsigned sched_weight(struct task *);
extern bool sched_weighted;
bool sched_better(struct task *, struct task *best, struct task *last);
void sched_review(void);
void sched_picked(struct task *);
void sched_yield_call(struct task *);
