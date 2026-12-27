// io_uring over TCP and UDP loopback: accept, connect, full duplex bulk data
// from one thread, refused connections and a receive that outlives its task.
#include "uring.h"
#include "inet.h"
#undef CHECK
#define CHECK assert
#define P(x) ((uint64_t)(uintptr_t)(x))
#define TOTAL (4 << 20)
static unsigned char out[65536], in[65536];

int main(void)
{
    struct ring r;
    for (unsigned i = 0; i < sizeof out; i++)
        out[i] = i * 31 + i / 256;
    CHECK(!ring_open(&r, 16, 0, 0));
    struct sockaddr_in a = loop(7100), from;
    int l = server(a, 4), c = sock(SOCK_STREAM);
    socklen_t len = sizeof from;
    push(&r, (struct sqe){.op = 13, .fd = l, .addr = P(&from), .off = P(&len), .data = 1});
    CHECK(enter(&r, 1, 0) == 1 && !ready(&r));
    push(&r, (struct sqe){.op = 16, .fd = c, .addr = P(&a), .off = sizeof a, .data = 2});
    CHECK(enter(&r, 1, 2) == 1);
    int s = -1;
    for (int i = 0; i < 2; i++) {
        struct cqe q = pop(&r);
        if (q.data == 1)
            s = q.res;
        else
            CHECK(!q.res);
    }
    CHECK(s >= 0 && len == sizeof from && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    long sent = 0, got = 0;
    int sending = 0, receiving = 0;
    while (got < TOTAL) {
        unsigned n = 0;
        if (!sending && sent < TOTAL) {
            push(&r, (struct sqe){.op = 26, .fd = c, .addr = P(out + sent % 65536), .len = 65536 - sent % 65536, .data = 3});
            sending = 1, n++;
        }
        if (!receiving) {
            push(&r, (struct sqe){.op = 27, .fd = s, .addr = P(in), .len = sizeof in, .data = 4});
            receiving = 1, n++;
        }
        CHECK(enter(&r, n, 1) == (int)n);
        while (ready(&r)) {
            struct cqe q = pop(&r);
            CHECK(q.res > 0);
            if (q.data == 3)
                sent += q.res, sending = 0;
            else {
                for (int i = 0; i < q.res; i++)
                    CHECK(in[i] == out[(got + i) % 65536]);
                got += q.res, receiving = 0;
            }
        }
    }
    CHECK(sent == TOTAL);
    if (!receiving)
        push(&r, (struct sqe){.op = 27, .fd = s, .addr = P(in), .len = 9, .data = 5});
    enter(&r, !receiving, 0);
    CHECK(!close(c) && !enter(&r, 0, 1) && pop(&r).res == 0); // end of stream
    a.sin_port = htons(7199);
    c = sock(SOCK_STREAM);
    CHECK(one(&r, (struct sqe){.op = 16, .fd = c, .addr = P(&a), .off = sizeof a}) == -ECONNREFUSED);
    int u = sock(SOCK_DGRAM), v = sock(SOCK_DGRAM);
    a.sin_port = htons(7101);
    CHECK(!bind(u, SA(a), sizeof a));
    push(&r, (struct sqe){.op = 27, .fd = u, .addr = P(in), .len = 100, .data = 6});
    push(&r, (struct sqe){.op = 26, .fd = v, .addr = P("datagram"), .len = 8, .off = P(&a), .file = sizeof a, .data = 7});
    CHECK(enter(&r, 2, 2) == 2 && pop(&r).res == 8 && pop(&r).res == 8 && !memcmp(in, "datagram", 8));
    // A pending receive holds the socket open until it is cancelled.
    push(&r, (struct sqe){.op = 27, .fd = u, .addr = P(in), .len = 100, .data = 8});
    CHECK(enter(&r, 1, 0) == 1 && !close(u));
    CHECK(one(&r, (struct sqe){.op = 14, .addr = 8}) == -7777 && pop(&r).res == 0);
    close(v); close(c); close(s); close(l);
    ring_close(&r);
    puts("inet_uring ok");
    return 0;
}
