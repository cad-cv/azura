// Devices in sysfs that udev and libdrm can find, and the events about them.
#pragma once
#include <kernel/nodefs.h>

struct sys_device {
    const char *path;  // below /sys, the last part names the device
    const char *group; // "class/input", "bus/platform"
    unsigned major, minor; // major is zero without a node in /dev
    node_show *event;  // lines of the uevent file
    uintptr_t arg;
};
// A directory with uevent, dev and subsystem, and the links that lead to it.
struct dentry *sysdev_create(struct dentry *root, const struct sys_device *);
void sysdev_remove(struct dentry *root, const struct sys_device *);
// Give an existing directory a uevent file that takes "add", and its subsystem.
bool sysdev_uevent(struct dentry *dir, const char *group, node_show *event, uintptr_t arg);
// Tell udev. more is one further "NAME=value" or NULL.
void sysdev_event(struct dentry *dir, const char *action, const char *more);
// The same for a path, in the first mounted sysfs. Nothing without one.
void sysdev_announce(const char *path, const char *action, const char *more);
struct dentry *node_find(struct dentry *root, const char *path); // NULL if a part is missing
void text_add(char *out, size_t size, const char *text); // both cut what does not fit
void text_number(char *out, size_t size, unsigned n);
void uevent_broadcast(const char *data, size_t n); // kernel/uevent.c
