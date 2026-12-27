// lwIP compiler port for freestanding EL1.
// Kernel logging handles assertion failures.
#pragma once
#include <kernel/boot.h>
#define LWIP_PLATFORM_DIAG(x) ((void)0)
#define LWIP_PLATFORM_ASSERT(s) panic(s)
#define LWIP_NO_CTYPE_H 1
#define LWIP_NO_INTTYPES_H 1
#define LWIP_RAND() net_random()
uint32_t net_random(void);
#define LWIP_NO_UNISTD_H 1
typedef long ssize_t;
