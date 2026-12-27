// Console input boundary. Drivers push bytes through tty_receive,
// VFS consumers use tty_read and tty_events with IRQs masked.
#pragma once
#include <kernel/vfs.h>
void tty_receive(unsigned char);
int tty_events(struct file *);
long tty_read(struct task *, struct file *, uintptr_t, size_t, bool);

struct termios {
    unsigned input, output, control, local;
    unsigned char line, cc[19];
};
struct tty {
    struct dentry *slave;
    unsigned index, slaves, out_head, out_tail;
    bool locked, hung, opened;
    struct wait_queue writers;
    struct edges edges[2]; // console or slave side, master side
    unsigned char output[16384];
    struct termios attr;
    uint16_t winsize[4];
    unsigned foreground, sid, generation;
    struct wait_queue readers;
    unsigned head, ready, tail;
    bool literal;
    unsigned char data[16384], mark[16384];
};
extern struct tty console_tty;
void tty_output(struct tty *, unsigned char);
long tty_ioctl(struct task *, struct file *, unsigned, uintptr_t);
void tty_signal_pgrp(struct tty *, int);
unsigned tty_available(void);

long session_call(struct task *, int nr, int pid, int pgid);
long tty_control(struct task *, struct tty *, unsigned, uintptr_t);
void tty_release(struct task *);
void tty_hangup(struct tty *);
void tty_defaults(struct tty *);
void tty_input_byte(struct tty *, unsigned char);
int pty_open(struct task *, struct file *);
void pty_close(struct file *);
int pty_events(struct file *);
long pty_io(struct task *, struct file *, uintptr_t, size_t, bool, bool);
void tty_open(struct task *, struct file *);
int tty_access(struct task *, struct file *, bool);
