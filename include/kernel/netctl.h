// Single-interface configuration ABI for the BusyBox ip adapter.
// Private device ioctls carry an address and prefix in one transaction.
#pragma once
#define NET_ADDRESS 0x89f0
#define NET_GATEWAY 0x89f1
enum net_action { NET_ADD, NET_REPLACE, NET_DELETE };
struct net_config {
    char name[16];
    unsigned char action, family, prefix, reserved;
    unsigned char bytes[16];
    unsigned pad;
};
