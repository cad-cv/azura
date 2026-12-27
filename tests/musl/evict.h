// A shared mapping of /mnt/area on /dev/vda whose pages are only on the disk.
// area_cold writes them back and mounts the volume again, which empties the
// cache. Used by gpucold.c and ext4_evict.c.
#pragma once
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE 4096UL
#define AREA ((unsigned char *)0x30000000)
#define AREA_PAGES 4096UL
#define AREA_SIZE (AREA_PAGES * PAGE)

static void area_map(void)
{
    assert(!mount("/dev/vda", "/mnt", "ext4", 0, NULL));
    int fd = open("/mnt/area", O_RDWR | O_CREAT, 0600);
    assert(fd >= 0 && !ftruncate(fd, AREA_SIZE));
    assert(mmap(AREA, AREA_SIZE, 3, MAP_SHARED | MAP_FIXED, fd, 0) == AREA && !close(fd));
}

static bool resident(const void *p)
{
    unsigned char in;
    assert(!mincore((void *)((uintptr_t)p & ~(PAGE - 1)), PAGE, &in));
    return in & 1;
}

static void area_unmap(void)
{
    assert(!munmap(AREA, AREA_SIZE) && !umount("/mnt"));
}

static void area_cold(void)
{
    area_unmap();
    area_map();
    for (size_t i = 0; i < AREA_PAGES; i += 512)
        assert(!resident(AREA + i * PAGE));
}
