// Console line discipline.
#include <kernel/tty.h>
#include <kernel/boot.h>

enum { INTR, QUIT, ERASE, KILL, EOF_CHAR, TIME, MIN, SUSP=10, EOL,
       WERASE=14, LNEXT, EOL2 };
enum { IGNCR=128, ICRNL=256, INLCR=64, OPOST=1, ONLCR=4,
       ISIG=1, ICANON=2, ECHO=8, ECHOE=16, ECHOK=32, ECHONL=64,
       NOFLSH=128, ECHOCTL=512, ECHOKE=2048, IEXTEN=32768 };
enum { BYTE, END, EOF_MARK };
_Static_assert(sizeof(struct termios) == 36, "arm64 TCGETS");

#define DEFAULT_ATTR {ICRNL | 1024, OPOST | ONLCR, 0xbf, \
    ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN, \
    0, {3,28,127,21,4,0,1,0,17,19,26,0,18,15,23,22}}
struct tty console_tty = {
    .attr = DEFAULT_ATTR,
    .winsize = {24,80}
};
void tty_defaults(struct tty *tty)
{
    tty->attr = (struct termios)DEFAULT_ATTR;
    tty->winsize[0] = 24;
    tty->winsize[1] = 80;
}
#define SLOT(i) ((i) % sizeof tty->data)

static void notify(struct tty *tty)
{
    wake_all(&tty->writers);
    wake_all(&tty->readers);
    edge(&tty->edges[0], POLL_IN);
    edge(&tty->edges[1], POLL_OUT);
}

static void emit_byte(struct tty *tty, unsigned char c)
{
    if (!tty->slave)
        console_putc(c);
    else if (tty->out_tail - tty->out_head < sizeof tty->output) {
        tty->output[tty->out_tail++ % sizeof tty->output] = c;
        wake_all(&tty->writers);
        edge(&tty->edges[1], POLL_IN);
    }
}

void tty_output(struct tty *tty, unsigned char c)
{
    if (c == '\n' && (tty->attr.output & (OPOST | ONLCR)) == (OPOST | ONLCR))
        emit_byte(tty, '\r');
    emit_byte(tty, c);
}

static bool caret(struct tty *tty, unsigned char c)
{
    return (tty->attr.local & ECHOCTL) && ((c < 32 && c != '\t' && c != '\n') || c == 127);
}

static void echo(struct tty *tty, unsigned char c)
{
    if (caret(tty, c)) {
        tty_output(tty, '^');
        c ^= 64;
    }
    tty_output(tty, c);
}

static bool space(unsigned char c)
{
    return c == ' ' || c == '\t';
}

static void erase(struct tty *tty, unsigned char c, int op)
{
    unsigned flags = tty->attr.local;
    bool visual = (flags & ECHOE) && (op != KILL || (flags & ECHOKE));
    bool word = false;
    while (tty->tail != tty->ready) {
        unsigned char last = tty->data[SLOT(tty->tail - 1)];
        if (op == WERASE && word && space(last))
            break;
        word |= !space(last);
        tty->tail--;
        if ((flags & ECHO) && visual)
            for (int i = 0; i <= (int)caret(tty, last); i++) {
                tty_output(tty, '\b');
                tty_output(tty, ' ');
                tty_output(tty, '\b');
            }
        if (op == ERASE)
            break;
    }
    if ((flags & ECHO) && !visual) {
        echo(tty, c);
        if (op == KILL && (flags & ECHOK))
            tty_output(tty, '\n');
    }
}

static void flush(struct tty *tty)
{
    tty->head = tty->ready = tty->tail;
    tty->literal = false;
    notify(tty);
}

void tty_receive(unsigned char c)
{
    tty_input_byte(&console_tty, c);
}

void tty_input_byte(struct tty *tty, unsigned char c)
{
    struct termios *a = &tty->attr;
    unsigned flags = a->local;
    bool canon = flags & ICANON;
    int mark = BYTE;
    if (!tty->literal) {
        if (c == '\r') {
            if (a->input & IGNCR)
                return;
            if (a->input & ICRNL)
                c = '\n';
        } else if (c == '\n' && (a->input & INLCR))
            c = '\r';
        if (c && (flags & ISIG)) {
            int sig = c == a->cc[INTR] ? 2 : c == a->cc[QUIT] ? 3 : c == a->cc[SUSP] ? 20 : 0;
            if (sig) {
                if (!(flags & NOFLSH))
                    flush(tty);
                if (flags & ECHO)
                    echo(tty, c);
                tty_signal_pgrp(tty, sig);
                return;
            }
        }
        if (canon && c) {
            if (c == a->cc[ERASE] || (a->cc[ERASE] == 127 && c == 8))
                return erase(tty, c, ERASE);
            if (c == a->cc[KILL])
                return erase(tty, c, KILL);
            if ((flags & IEXTEN) && c == a->cc[WERASE])
                return erase(tty, c, WERASE);
            if ((flags & IEXTEN) && c == a->cc[LNEXT]) {
                tty->literal = true;
                if ((flags & ECHO) && (flags & ECHOCTL)) {
                    tty_output(tty, '^');
                    tty_output(tty, '\b');
                }
                return;
            }
            if (c == a->cc[EOF_CHAR])
                mark = EOF_MARK;
            else if (c == '\n' || c == a->cc[EOL] || ((flags & IEXTEN) && c == a->cc[EOL2]))
                mark = END;
        }
    }
    tty->literal = false;
    // Reserve the last slot for a delimiter, even on an overlong line.
    if (tty->tail - tty->head >= sizeof tty->data - (canon && !mark) ||
        (canon && !mark && tty->tail - tty->ready >= 4095))
        return;
    if (mark != EOF_MARK && ((flags & ECHO) || (canon && c == '\n' && (flags & ECHONL))))
        echo(tty, c);
    tty->data[SLOT(tty->tail)] = c;
    tty->mark[SLOT(tty->tail)] = mark;
    tty->tail++;
    if (!canon || mark) {
        tty->ready = tty->tail;
        notify(tty);
    }
}

int tty_events(struct file *f)
{
    struct tty *tty = f ? f->tty : &console_tty;
    if (tty->slave)
        return pty_events(f);
    if (f && f->tty_generation != tty->generation)
        return 1 | 4 | 8 | 16;
    return 4 | (tty->head != tty->ready);
}

static unsigned available(struct tty *tty)
{
    unsigned count = 0;
    for (unsigned i = tty->head; i != tty->ready; i++)
        count += tty->mark[SLOT(i)] != EOF_MARK;
    return count;
}

unsigned tty_available(void)
{
    return available(&console_tty);
}

long tty_read(struct task *t, struct file *f, uintptr_t p, size_t len, bool partial)
{
    struct tty *tty = f->tty;
    bool canon = tty->attr.local & ICANON;
    unsigned min = canon ? 1 : tty->attr.cc[MIN];
    uint64_t interval = canon ? 0 : tty->attr.cc[TIME] * 100000000UL;
    unsigned have = tty->ready - tty->head;
    if (min > len)
        min = len;
    if (partial || (f->flags & NONBLOCK)) {
        if (!have && (min || interval))
            return -EAGAIN;
    } else if (have < min || (!min && interval && !have)) {
        uint64_t now = monotonic_ns();
        // With VMIN>0 the clock starts on the first byte and restarts
        // after every arrival. Wakeups remove wake but preserve deadline.
        if (!interval || (min && !have))
            t->deadline = 0;
        else if (!t->deadline || (min && t->progress != tty->tail))
            t->deadline = now + interval;
        t->progress = tty->tail;
        if (!t->deadline || now < t->deadline) {
            sleep_on(t, &tty->readers, t->deadline);
            return 0;
        }
    }
    t->deadline = 0;
    size_t done = 0;
    bool full = tty->tail - tty->head >= sizeof tty->data;
    while (tty->head != tty->ready) {
        size_t i = SLOT(tty->head);
        if (tty->mark[i] == EOF_MARK) {
            tty->head++;
            break;
        }
        if (done == len)
            break;
        if (copy_to_user(&t->proc->mm->space, p + done, &tty->data[i], 1))
            return done ? (long)done : -EFAULT;
        done++;
        tty->head++;
        if (tty->mark[i] == END)
            break;
    }
    wake_all(&tty->writers);
    if (full && tty->tail - tty->head < sizeof tty->data)
        edge(&tty->edges[1], POLL_OUT);
    return done;
}

long tty_ioctl(struct task *t, struct file *f, unsigned cmd, uintptr_t arg)
{
    struct tty *tty = f->tty;
    struct space *s = &t->proc->mm->space;
    int count = 0;
    switch (cmd) {
    case 0x540e: case 0x540f: case 0x5410: case 0x5422: case 0x5429:
        return tty_control(t, tty, cmd, arg);
    case 0x5401:
        return copy_to_user(s, arg, &tty->attr, sizeof tty->attr);
    case 0x5402: case 0x5403: case 0x5404: {
        struct termios a;
        if (copy_from_user(s, &a, arg, sizeof a))
            return -EFAULT;
        if (cmd == 0x5404)
            flush(tty);
        if ((a.local ^ tty->attr.local) & ICANON) {
            tty->literal = false;
            for (unsigned i = tty->head; i != tty->tail; i++)
                tty->mark[SLOT(i)] = BYTE;
            tty->ready = tty->tail;
            if ((a.local & ICANON) && tty->head != tty->tail)
                tty->mark[SLOT(tty->tail - 1)] = END;
        }
        tty->attr = a;
        notify(tty);
        return 0;
    }
    case 0x5409: case 0x540a: case 0x5425:
        return 0;
    case 0x540b:
        if (arg > 2)
            return -EINVAL;
        if (arg != 1)
            flush(tty);
        return 0;
    case 0x5413:
        return copy_to_user(s, arg, tty->winsize, sizeof tty->winsize);
    case 0x5414: {
        uint16_t size[4];
        if (copy_from_user(s, size, arg, sizeof size))
            return -EFAULT;
        for (unsigned i = 0; i < 4; i++)
            if (size[i] != tty->winsize[i]) {
                memcpy(tty->winsize, size, sizeof size);
                tty_signal_pgrp(tty, 28);
                break;
            }
        return 0;
    }
    case 0x80045430:
        return f->master ? copy_to_user(s, arg, &tty->index, 4) : -ENOTTY;
    case 0x40045431:
        if (!f->master)
            return -ENOTTY;
        if (copy_from_user(s, &count, arg, 4))
            return -EFAULT;
        tty->locked = count != 0;
        return 0;
    case 0x541b:
        count = f->master ? tty->out_tail - tty->out_head : available(tty);
        // fall through
    case 0x5411:
        return copy_to_user(s, arg, &count, sizeof count);
    default:
        return -ENOTTY;
    }
}
