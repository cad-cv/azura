// Where RAM lies on QEMU virt, and the window of map_page behind it.
#pragma once
#define KBASE 0xffffff8000000000UL
#define RAM_BASE 0x40000000UL
#define RAM_LIMIT (RAM_BASE + (8UL << 30)) // sizes static tables
#define RAM_MOST RAM_LIMIT
#define MAP_BASE (KBASE + RAM_LIMIT)
