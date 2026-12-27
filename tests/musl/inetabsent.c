// A dual-stack guest with no NIC must reject both internet families.
// Unix sockets must remain available.
#include "inet.h"

int main(void)
{
    FAIL(socket(AF_INET, SOCK_STREAM, 0), ENODEV);
    FAIL(socket(AF_INET6, SOCK_DGRAM, 0), ENODEV);
    close(endpoint(SOCK_STREAM));
    puts("inetabsent ok");
}
