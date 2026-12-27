// State of an input device, shared by input.c (events, evdev) and input_sys.c
// (its directories in sysfs).
#pragma once
#include <kernel/vfs.h>
#include <kernel/virtio.h>
#include <kernel/driver.h>
#include <kernel/poll.h>

#define QUEUE 64
#define EVENTS 512
struct packet {
    uint16_t type, code;
    int32_t value;
};
struct event {
    long sec, usec;
    struct packet data;
};
#define DEVICES 8
struct input_device {
    bool used_slot;
    unsigned generation; // open nodes of an earlier device in this slot
    struct virtio virtio; // irq is zero for the others
    struct {
        uint64_t addr;
        uint32_t len;
        uint16_t flags, next;
    } desc[QUEUE] __attribute__((aligned(16)));
    volatile struct {
        uint16_t flags, idx, ring[QUEUE], event;
    } avail;
    volatile struct {
        uint16_t flags, idx;
        struct {
            uint32_t id, len;
        } ring[QUEUE];
        uint16_t event;
    } used;
    uint16_t seen;
    struct packet buffers[QUEUE];
    char name[129];
    uint16_t id[4];
    unsigned char bits[4][128], prop[8], keys[96];
    struct {
        int value, min, max, fuzz, flat, resolution;
    } abs[64];
    struct wait_queue wait;
    struct edges edges;
    long head;
    struct event ring[EVENTS];
};
void input_appear(struct dentry *sysfs, const void *index); // for sysfs_each
void input_vanish(struct dentry *sysfs, const void *index);
void input_announce(unsigned index, const char *action);
extern struct input_device input_devices[DEVICES];
extern unsigned input_count; // slots in use or used before
