// Inject bytes without PL011 or EL0. tty_input checks record boundaries,
// literal input, mapping precedence and recovery from line overflow.
#include "ktest.h"
#include <kernel/tty.h>

static void inject(const char *s)
{
    while (*s)
        tty_receive(*s++);
}

void tty_input(void)
{
    struct tty *t = &console_tty;
    t->attr.local &= ~8u;
    inject("abc\177d");
    KASSERT_EQ(tty_events(NULL), 4);
    inject("\r");
    KASSERT_EQ(tty_available(), 4);
    KASSERT_EQ(t->data[2], 'd');
    KASSERT_EQ(t->data[3], '\n');
    inject("bad\025a b  \027\026\003\004\004");
    KASSERT_EQ(tty_available(), 7);
    KASSERT_EQ(t->data[6], 3);
    KASSERT_EQ(t->ready, 9);
    t->attr.input = 128 | 256 | 64;
    t->attr.cc[11] = ';';
    inject("\r\n;");
    KASSERT_EQ(t->data[9], '\r');
    KASSERT_EQ(tty_available(), 9);
    t->attr.input = 0;
    for (int i = 0; i < 5000; i++)
        tty_receive('x');
    KASSERT_EQ(t->tail - t->ready, 4095);
    inject("\by\n");
    KASSERT_EQ(tty_available(), 4105);
    KASSERT_EQ(t->data[t->ready - 2], 'y');
    inject("next\n");
    KASSERT_EQ(tty_available(), 4110);

    // Block the foreground signals to inspect the recorded group bits.
    static struct frame frame;
    static struct task fg, bg;
    static struct process front, back;
    front.head = &fg;
    back.head = &bg;
    front.refs = back.refs = 1;
    bg.slot = 1;
    fg.proc = &front;
    bg.proc = &back;
    fg.stack = alloc_pages(TASK_PAGES);
    bg.stack = alloc_pages(TASK_PAGES);
    KASSERT(fg.stack && bg.stack);
    fg.saved = bg.saved = &frame;
    fg.sigmask = bg.sigmask = UINT64_MAX;
    front.pgid = t->foreground = 7;
    back.pgid = 8;
    processes[0] = &fg;
    processes[1] = &bg;
    inject("\003\034\032");
    KASSERT_EQ(front.pending, (1UL << 1) | (1UL << 2) | (1UL << 19));
    KASSERT_EQ(back.pending, 0);
    KASSERT_EQ(tty_available(), 0);
    processes[0] = processes[1] = NULL;
    KASSERT(free_pages(fg.stack, TASK_PAGES));
    KASSERT(free_pages(bg.stack, TASK_PAGES));
}
