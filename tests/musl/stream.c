// Drive blocking reads, full-ring writes and close-induced EOF.
// Verify every round trip and the entire bulk transfer.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned char data[1 << 20];

static void atomic_records(void)
{
    int p[2], pid[2], status, count[2] = {0};
    assert(!pipe(p));
    for (int i = 0; i < 2; i++) {
        pid[i] = fork();
        assert(pid[i] >= 0);
        if (!pid[i]) {
            assert(!close(p[0]));
            memset(data, i, 4096);
            struct iovec v[] = {{data, 101}, {data + 101, 3995}};
            for (int j = 0; j < 100; j++)
                assert(writev(p[1], v, 2) == 4096);
            _exit(0);
        }
    }
    assert(!close(p[1]));
    for (int i = 0; i < 200; i++) {
        assert(read(p[0], data, 4096) == 4096 && data[0] < 2);
        for (int j = 1; j < 4096; j++)
            assert(data[j] == data[0]);
        count[data[0]]++;
    }
    assert(read(p[0], data, 1) == 0 && !close(p[0]));
    for (int i = 0; i < 2; i++)
        assert(count[i] == 100 && waitpid(pid[i], &status, 0) == pid[i] && !status);
}

int main(void)
{
    int a[2], b[2], status;
    assert(!pipe(a) && !pipe(b));
    int pid = fork();
    assert(pid >= 0);
    int in = pid ? b[0] : a[0], out = pid ? a[1] : b[1];
    assert(!close(pid ? a[0] : b[0]) && !close(pid ? b[1] : a[1]));
    for (int i = 0; i < 1000; i++) {
        int x;
        if (pid)
            assert(write(out, &i, sizeof i) == sizeof i);
        assert(read(in, &x, sizeof x) == sizeof x && x == i);
        if (!pid)
            assert(write(out, &x, sizeof x) == sizeof x);
    }
    if (!pid) {
        for (size_t i = 0; i < sizeof data; i++)
            data[i] = (i * 37) ^ (i >> 13);
        assert(write(out, data, sizeof data) == sizeof data);
        assert(!close(out) && read(in, data, 1) == 0);
        _exit(17);
    }
    size_t got = 0;
    while (got < sizeof data) {
        ssize_t n = read(in, data + got, 7777 < sizeof data - got ? 7777 : sizeof data - got);
        assert(n > 0);
        got += n;
    }
    for (size_t i = 0; i < got; i++)
        assert(data[i] == (unsigned char)((i * 37) ^ (i >> 13)));
    assert(read(in, data, 1) == 0 && !close(out));
    assert(waitpid(pid, &status, 0) == pid && status == (17 << 8));
    atomic_records();
    puts("stream ok");
}
