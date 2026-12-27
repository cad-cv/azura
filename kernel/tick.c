// The timer of each CPU: a 100 Hz tick while it runs something, and one-shot
// deadlines. deadline_add asks for an interrupt at a point in time, timer_irq
// serves both. Housekeeping belongs to no CPU, whoever ticks first does it.
// An idle CPU stops its tick, tick_resume brings it back.
#include <kernel/cgroup.h>
#include <kernel/net.h>
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/signal.h>
#include <kernel/smp.h>
#include <kernel/timer.h>
#include <kernel/uring.h>

#define NEVER UINT64_MAX
#define STRETCH 10 // ticks CPU 0 may sleep through while everything is idle

// In units of the counter. Only the CPU itself touches its timer.
static struct { uint64_t tick, armed, since; bool stopped; } __attribute__((aligned(64))) local[MAX_CPUS];
static uint64_t frequency, interval, due; // due is the next housekeeping
static volatile uint64_t ticks;
// No deadline is earlier than nearest, and the owner's timer fires by then. A
// deadline that is no longer wanted stays and costs one interrupt.
static uint64_t nearest = NEVER; // ns
static unsigned owner;

uint64_t timer_ticks(void)
{
    return ticks;
}

// Rounded up, so that monotonic_ns has reached ns when the timer fires.
static uint64_t count_at(uint64_t ns)
{
    return ns == NEVER ? NEVER : ns / SECOND * frequency + (ns % SECOND * frequency + SECOND - 1) / SECOND;
}

static void program(unsigned id)
{
    uint64_t at = local[id].tick;
    if (owner == id && nearest != NEVER && count_at(nearest) < at)
        at = count_at(nearest);
    if (at == local[id].armed)
        return;
    local[id].armed = at;
    timer_program(at);
}

void deadline_add(uint64_t ns)
{
    if (ns >= nearest)
        return;
    nearest = ns;
    owner = this_cpu()->id;
    program(owner);
}

// The wall clock moved, so every deadline has to be worked out again.
void deadline_reset(void)
{
    alarms_reset();
    deadline_add(0);
}

void tick_start(void)
{
    unsigned id = this_cpu()->id;
    frequency = counter_frequency();
    interval = frequency / 100;
    local[id].stopped = false;
    local[id].tick = counter_read() + interval;
    if (!id)
        due = local[id].tick;
    local[id].armed = 0;
    program(id);
}

void tick_resume(void)
{
    unsigned id = this_cpu()->id;
    if (!local[id].stopped)
        return;
    local[id].stopped = false;
    local[id].tick = counter_read() + interval;
    program(id);
}

// What cpu_idle_wait has not counted yet for a CPU without a tick.
uint64_t tick_idle_ns(unsigned id)
{
    return local[id].stopped && id != this_cpu()->id ? monotonic_ns() - local[id].since : 0;
}

// Every interrupt that ends an idle wait. The wait has just been counted.
void tick_woken(void)
{
    unsigned id = this_cpu()->id;
    if (local[id].stopped)
        local[id].since = monotonic_ns();
}

static void housekeeping(uint64_t now)
{
    // Outside of run_tasks nobody sleeps through a tick.
    uint64_t n = processes[0] ? (now - due) / interval + 1 : 1;
    due = processes[0] ? due + n * interval : now + interval;
    for (n = n < 1000 ? n : 1000; n; n--) {
        ticks++;
        if (!(ticks % 32))
            sched_review();
        cache_tick(ticks);
        if (!(ticks % 500))
            load_tick();
    }
    net_pending = net_active;
    signal_tick();
    drivers_tick();
}

// End what has come due and find out what comes next.
static void expire(uint64_t now)
{
    nearest = NEVER;
    owner = this_cpu()->id;
    alarms_expire(now);
    deadline_add(tasks_expire(now));
    // The worker looks for overdue requests on the way out of here. If the
    // disk keeps it from that, the end of the transfer will wake it.
    uint64_t next = uring_next(), group = cgroup_next();
    if (next > now)
        deadline_add(next);
    if (group > now)
        deadline_add(group);
}

// Until CPU 0 has to do the housekeeping if no other CPU does.
static uint64_t rest(void)
{
    if (drivers_active() || cache_behind || power_caller)
        return interval;
    uint64_t ms = net_rest();
    uint64_t most = STRETCH * interval;
    ms = ms < 1000 ? ms * (frequency / 1000) : most;
    return ms < interval ? interval : ms < most ? ms : most;
}

// True if a time slice is over.
bool timer_irq(void)
{
    struct cpu *c = this_cpu();
    unsigned id = c->id;
    uint64_t now = counter_read();
    bool tick = now >= local[id].tick;
    local[id].armed = 0; // write the register again in any case
    if (tick) {
        if (now >= due)
            housekeeping(now);
        local[id].tick = now + interval;
        if (!c->current && processes[0]) {
            if (!local[id].stopped)
                local[id].since = monotonic_ns();
            local[id].stopped = true;
            local[id].tick = id ? NEVER : now + rest();
        }
    }
    if (owner == id && now >= count_at(nearest))
        expire(monotonic_ns());
    program(id);
    return tick;
}
