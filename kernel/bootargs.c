// disk_root matches whole tokens of the text that boot_command finds. The disk
// that root= names carries the ext4 volume.
// command_line keeps the text for /proc/cmdline.
#include <kernel/disk.h>
#include <kernel/driver.h>
#include <kernel/net.h>
#include <kernel/vfs.h>
#include <kernel/boot.h>
#include <kernel/timer.h>

char command_line[1024];

char root_name[16] = "", root_uuid[40] = "";

// root=/dev/vda, or a disk or partition like /dev/sda2 or /dev/nvme0n1p2.
static bool root_device(const char *token)
{
    root_name[0] = root_uuid[0] = 0;
    if (!memcmp(token, "root=PARTUUID=", 14) && length(token + 14) == 36) {
        for (unsigned i = 0; i < 36; i++) // as store_part.c writes it
            root_uuid[i] = token[14 + i] >= 'A' && token[14 + i] <= 'F' ? token[14 + i] | 32 : token[14 + i];
        return true;
    }
    if (memcmp(token, "root=/dev/", 10))
        return false;
    token += 10;
    unsigned n = 0;
    while (token[n] && n < sizeof root_name - 1) {
        root_name[n] = token[n];
        n++;
    }
    root_name[n] = 0;
    if (!token[n] && (same(root_name, "vda") || !memcmp(root_name, "sd", 2) || !memcmp(root_name, "nvme", 4)))
        return true;
    root_name[0] = 0;
    return false;
}

bool disk_root(bool *readonly)
{
    unsigned len = 0;
    const char *text = boot_command(&len);
    bool root = false;
    *readonly = false;
    if (!text)
        return false;
    memcpy(command_line, text, len < sizeof command_line ? len : sizeof command_line - 1);
    char token[64];
    for (unsigned j = 0; j < len; j++) {
        unsigned k = 0;
        while (j < len && text[j] && text[j] != ' ') {
            if (k < sizeof token - 1)
                token[k++] = text[j];
            j++;
        }
        token[k] = 0;
        if (same(token, "net=dual"))
            net_dual = true;
        else if (same(token, "quiet"))
            log_level(4);
        else if (k == 10 && token[9] >= '0' && token[9] <= '8') {
            unsigned level = token[9] - '0';
            token[9] = 0;
            if (same(token, "loglevel="))
                log_level(level);
        } else if (!memcmp(token, "root=", 5))
            root = root_device(token);
        else if (same(token, "ro") || same(token, "rw"))
            *readonly = same(token, "ro");
    }
    return root;
}

// Enumerate transports independently of driver activation (RNG is lazy).
void log_boot(void)
{
    extern const char archive_start[], archive_end[];
    extern const char _start[], rw_start[], kernel_end[];
    klog(KERN_INFO, "Azura-0.1 built " __DATE__ " " __TIME__);
    klog(KERN_INFO, "RAM 0x%lx-0x%lx free pages=%lu", RAM_BASE, RAM_END, free_page_count());
    klog(KERN_INFO, "kernel text=0x%lx data=0x%lx end=0x%lx", physical(_start), physical(rw_start),
         physical(kernel_end));
    log_cpu();
    for (unsigned i = 0; i < VIRTIO_MMIO_SLOTS; i++) {
        unsigned long addr = VIRTIO_MMIO_BASE + i * 512;
        volatile uint32_t *regs = direct(addr);
        if (regs[0] == 0x74726976 && regs[2])
            klog(KERN_INFO, "virtio type=%u mmio=0x%lx irq=%u", regs[2], addr, 48 + i);
    }
    if (disk_blocks)
        klog(KERN_INFO, "%s size=%lu bytes", disk_name, disk_blocks * PAGE_SIZE);
    klog(KERN_INFO, "block cache=%lu bytes", cache_limit() * PAGE_SIZE);
    klog(KERN_INFO, "initramfs=%lu bytes init=%s", (size_t)(archive_end - archive_start),
         early_init() ? "/init" : "/sbin/init");
    klog(KERN_DEBUG, "direct map base=0x%lx", KBASE);
}
