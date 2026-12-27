// The graphics card in sysfs. libdrm finds the bus behind /dev/dri/card0 here,
// udev passes the card on to compositors.
#include "drm.h"
#include <kernel/sysdev.h>

#define BUS "devices/platform/virtio-gpu"

static void show_card(struct inode *n)
{
    (void)n;
    emit("MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\nDEVTYPE=drm_minor\n");
}

static void show_modes(struct inode *n)
{
    (void)n;
    struct drm_modeinfo all[DRM_MODES];
    unsigned count = drm_modes(all);
    for (unsigned i = 0; i < count; i++)
        emit("%s\n", all[i].name);
}

static void show_enabled(struct inode *n)
{
    (void)n;
    emit("%s\n", drm_state.mode ? "enabled" : "disabled");
}

static const struct sys_device bus = {BUS, "bus/platform", 0, 0, node_text,
                                      (uintptr_t)"DRIVER=virtio_gpu\nMODALIAS=platform:virtio-gpu"};
static const struct sys_device card = {BUS "/drm/card0", "class/drm", 226, 0, show_card, 0};
static const struct sys_device output = {BUS "/drm/card0/card0-Virtual-1", "class/drm", 0, 0, node_text,
                                         (uintptr_t)"DEVTYPE=drm_connector"};

bool drm_sysfs(struct dentry *root)
{
    if (!gpu.present)
        return true;
    struct dentry *b = sysdev_create(root, &bus), *c = sysdev_create(root, &card), *o = sysdev_create(root, &output);
    return b && node_file(b, "modalias", node_text, (uintptr_t)"platform:virtio-gpu") &&
           node_link(c, "device", "../../../virtio-gpu") && node_link(o, "device", "../../card0") &&
           node_file(o, "status", node_text, (uintptr_t)"connected") && node_file(o, "enabled", show_enabled, 0) &&
           node_file(o, "modes", show_modes, 0) && node_file(o, "connector_id", node_text, (uintptr_t)"2");
}

void drm_hotplug(void)
{
    sysdev_announce(card.path, "change", "HOTPLUG=1");
}
