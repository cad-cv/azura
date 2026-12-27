// Duplex echo over virtio-net. Compare every byte and both checksums.
// Keep each flight below the receive window so echo can make progress.
#include "inet.h"

static void bulk(unsigned mib)
{
    int s = dial(host(19080));
    static unsigned char out[32768], in[32768];
    unsigned expected = 0, actual = 0;
    for (unsigned k = 0; k < mib * 32; k++) {
        for (unsigned j = 0; j < sizeof out; j++) {
            out[j] = j * 17 + k + (k >> 8);
            expected += out[j];
        }
        full(s, out, sizeof out, 1);
        full(s, in, sizeof in, 0);
        for (unsigned j = 0; j < sizeof in; j++)
            actual += in[j];
        assert(!memcmp(in, out, sizeof in));
    }
    assert(expected == actual);
    assert(!shutdown(s, SHUT_WR) && read(s, in, 1) == 0);
    close(s);
}
int main(void)
{
    bulk(1);
    bulk(64);
    puts("inetbulk ok");
}
