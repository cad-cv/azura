// Linux evdev keyboard selection and US layout for fbterm-lite.
// translate emits up to four bytes per event, including an Alt prefix.
#pragma once
#include <fcntl.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <unistd.h>
struct input_event {
    long sec, usec;
    uint16_t type, code;
    int value;
};

static int keyboard(void)
{
    char path[] = "/dev/input/event0";
    for (char *digit = path + sizeof path - 2; *digit <= '9'; ++*digit) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue;
        uint64_t keys = 0;
        if (ioctl(fd, 0x80084521, &keys) == 8 && (keys & (1UL << 30)))
            return fd;
        close(fd);
    }
    return -1;
}

static int translate(int fd, struct input_event e, char *out)
{
    static unsigned char held[128];
    static int caps, dropped;
    if (e.type == 0 && e.code == 3)
        dropped = 1;
    if (dropped) {
        if (!e.type && !e.code) {
            unsigned char state[16] = {0};
            ioctl(fd, 0x80104518, state);
            for (unsigned i = 0; i < 128; i++)
                held[i] = (state[i / 8] >> (i % 8)) & 1;
            dropped = 0;
        }
        return 0;
    }
    unsigned k = e.code;
    if (e.type != 1 || k >= 128)
        return 0;
    held[k] = !!e.value;
    if (k == 58 && e.value == 1)
        caps ^= 1;
    if (!e.value)
        return 0;
    int n = 0;
    if (held[56] || held[100])
        out[n++] = 27;
    if (k == 103 || k == 108 || k == 106 || k == 105) {
        out[n++] = 27;
        out[n++] = '[';
        out[n++] = k == 103 ? 'A' : k == 108 ? 'B' : k == 106 ? 'C' : 'D';
        return n;
    }
    static const char plain[] =
        "\0\0331234567890-=\177\tqwertyuiop[]\r\0asdfghjkl;'\x60\0\\zxcvbnm,./\0*\0 ";
    static const char shifted[] =
        "\0\033!@#$%^&*()_+\177\tQWERTYUIOP{}\r\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0*\0 ";
    if (k >= sizeof plain || !plain[k])
        return 0;
    int shift = held[42] || held[54];
    if (plain[k] >= 'a' && plain[k] <= 'z')
        shift ^= caps;
    char c = shift ? shifted[k] : plain[k];
    if (held[29] || held[97]) {
        if ((c >= '@' && c <= '_') || (c >= 'a' && c <= 'z') || c == ' ')
            c &= 31;
        else if (c == '?')
            c = 127;
    }
    out[n++] = c;
    return n;
}
