// Read the metadata of an EC2 instance, only with a session token (IMDSv2).
// Usage: imds path, for example imds latest/meta-data/instance-id. main waits
// up to 30 s for network and service. Exit code 2 means that there is no such
// item, 1 that there is no service.
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SERVICE "169.254.169.254"

static char answer[65536], *body;

static bool ready(int fd, short what)
{
    struct pollfd p = {fd, what, 0};
    return poll(&p, 1, 3000) == 1;
}

// One request on its own connection. Returns the HTTP status or 0.
static int ask(const char *method, const char *path, const char *header)
{
    char request[1024];
    int len = snprintf(request, sizeof request, "%s /%s HTTP/1.1\r\nHost: " SERVICE "\r\n%s\r\nConnection: close\r\n%s\r\n",
                       method, path, header, *method == 'P' ? "Content-Length: 0\r\n" : "");
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(80), .sin_addr.s_addr = inet_addr(SERVICE)};
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), error = 0, status = 0;
    size_t got = 0;
    if (fd < 0 || len >= (int)sizeof request)
        return 0;
    if ((connect(fd, (void *)&to, sizeof to) && errno != EINPROGRESS) || !ready(fd, POLLOUT) ||
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &(socklen_t){sizeof error}) || error ||
        write(fd, request, len) != len)
        goto out;
    while (got < sizeof answer - 1 && ready(fd, POLLIN)) {
        ssize_t n = read(fd, answer + got, sizeof answer - 1 - got);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        if (n <= 0)
            break;
        got += n;
        answer[got] = 0;
        // The other side may keep the connection open in spite of the header.
        char *end = strstr(answer, "\r\n\r\n"), *size = strcasestr(answer, "\r\nContent-Length:");
        if (end && size && size < end && (size_t)(answer + got - end - 4) >= strtoul(size + 17, NULL, 10))
            break;
    }
    answer[got] = 0;
    body = strstr(answer, "\r\n\r\n");
    if (body && sscanf(answer, "HTTP/1.%*d %d", &status) == 1) {
        body += 4;
        char *size = strcasestr(answer, "\r\nContent-Length:");
        if (!size || size > body || strlen(body) != strtoul(size + 17, NULL, 10))
            status = 0; // cut off, or in a form we do not know
    }
out:
    close(fd);
    return status;
}

int main(int argc, char **argv)
{
    static char token[512];
    if (argc != 2 || strpbrk(argv[1], " \r\n"))
        return fprintf(stderr, "usage: imds path\n"), 1;
    struct timespec now, start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    do {
        int status = ask("PUT", "latest/api/token", "X-aws-ec2-metadata-token-ttl-seconds: 60");
        if (status == 200 && *body && strlen(body) < 400 && !strpbrk(body, "\r\n")) {
            snprintf(token, sizeof token, "X-aws-ec2-metadata-token: %s", body);
            status = ask("GET", argv[1], token);
            if (status == 200)
                return fputs(body, stdout) < 0 || fflush(stdout);
            if (status == 404)
                return 2;
        } else if (status == 403) // turned off for this instance
            return 1;
        sleep(1);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - start.tv_sec < 30);
    return 1;
}
