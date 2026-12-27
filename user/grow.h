// The root takes over a disk that is larger than its image, see grow.c.
#pragma once
#include <stdbool.h>

bool grow_partition(const char *part); // "/dev/nvme0n1p2", false if it stays as it is
bool grow_wanted(const char *part);    // its ext4 volume is smaller than the partition
bool grow_volume(const char *part);    // right after e2fsck -f
