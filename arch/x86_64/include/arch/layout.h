// Physical memory of a PC: from zero, with holes, and above 4 GiB when there
// is more than fits below. The direct map takes the first half of the kernel's
// addresses, 64 TiB of them for RAM and as much again for devices.
#pragma once
#define KBASE 0xffff800000000000UL
#define RAM_BASE 0UL
#define RAM_LIMIT (10UL << 30) // sizes static tables, 8 GiB in QEMU end here
#define RAM_MOST (64UL << 40)  // more than RAM_LIMIT brings its own, see page_setup
#define MAP_BASE 0xffffff0000000000UL
#define KERNEL_PA 0x2000000UL // where linker.ld puts the image
#define BOOT_INFO_PA (KERNEL_PA - 0x10000) // struct boot_info of efi/loader.c
