// Verified HTTPS GET transport for the BusyBox wget applet.
// A single request uses Mbed TLS for trust, SNI, hostname and record checks.
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>

static mbedtls_ssl_context ssl;
static mbedtls_ssl_config conf;
static mbedtls_x509_crt roots;
static mbedtls_entropy_context entropy;
static mbedtls_ctr_drbg_context rng;
static mbedtls_net_context conn;

static void fail(const char *reason)
{
    fprintf(stderr, "wget: %s\n", reason);
    exit(1);
}
static void connect_tls(const char *host, const char *port, const char *ca)
{
    mbedtls_net_init(&conn);
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_x509_crt_init(&roots);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&rng);
    if (psa_crypto_init() != PSA_SUCCESS ||
        mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &entropy, NULL, 0))
        fail("TLS initialization failed");
    if (mbedtls_x509_crt_parse_file(&roots, ca) < 0 || !roots.raw.p)
        fail("cannot load CA certificates");
    if (mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT))
        fail("TLS configuration failed");
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &rng);
    mbedtls_ssl_conf_ca_chain(&conf, &roots, NULL);
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    if (mbedtls_ssl_setup(&ssl, &conf) || mbedtls_ssl_set_hostname(&ssl, host))
        fail("invalid TLS server name");
    if (mbedtls_net_connect(&conn, host, port, MBEDTLS_NET_PROTO_TCP))
        fail("connection failed");
    mbedtls_ssl_set_bio(&ssl, &conn, mbedtls_net_send, mbedtls_net_recv, NULL);
    int r;
    do
        r = mbedtls_ssl_handshake(&ssl);
    while (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE);
    if (r || mbedtls_ssl_get_verify_result(&ssl))
        fail("TLS handshake or certificate verification failed");
}
static int read_tls(unsigned char *buf, size_t n)
{
    int r;
    do
        r = mbedtls_ssl_read(&ssl, buf, n);
    while (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE);
    if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
        return 0;
    if (r <= 0)
        fail("incomplete TLS response");
    return r;
}
static void fetch(const char *authority, const char *path, const char *out)
{
    static unsigned char buf[16384];
    int len = snprintf((char *)buf, sizeof buf,
                       "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", path, authority);
    if (len < 0 || (size_t)len >= sizeof buf)
        fail("URL too long");
    for (int pos = 0; pos < len;) {
        int r = mbedtls_ssl_write(&ssl, buf + pos, len - pos);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE)
            continue;
        if (r <= 0)
            fail("request failed");
        pos += r;
    }
    size_t used = 0;
    while (used < 4 || memcmp(buf + used - 4, "\r\n\r\n", 4)) {
        if (used == sizeof buf - 1 || !read_tls(buf + used, 1) || !buf[used])
            fail("invalid HTTP headers");
        used++;
    }
    buf[used] = 0;
    char *save, *line = strtok_r((char *)buf, "\r\n", &save);
    unsigned code;
    if (!line || sscanf(line, "HTTP/1.%*u %u", &code) != 1 || code != 200)
        fail(line ? line : "invalid status");
    unsigned long long remain = 0;
    int known = 0;
    while ((line = strtok_r(NULL, "\r\n", &save))) {
        if (!strncasecmp(line, "Transfer-Encoding:", 18))
            fail("unsupported transfer encoding");
        if (strncasecmp(line, "Content-Length:", 15))
            continue;
        char *p = line + 15, *end;
        while (*p == ' ' || *p == '\t')
            p++;
        errno = 0;
        remain = strtoull(p, &end, 10);
        if (known || *p < '0' || *p > '9' || errno || *end)
            fail("invalid Content-Length");
        known = 1;
    }
    FILE *file = !strcmp(out, "-") ? stdout : fopen(out, "wb");
    if (!file)
        fail("cannot open output");
    while (!known || remain) {
        size_t n = read_tls(buf, known && remain < sizeof buf ? (size_t)remain : sizeof buf);
        if (!n) {
            if (known)
                fail("short HTTP response");
            break;
        }
        if (fwrite(buf, 1, n, file) != n)
            fail("write failed");
        if (known)
            remain -= n;
    }
    if (fclose(file))
        fail("write failed");
    mbedtls_ssl_close_notify(&ssl);
    mbedtls_net_free(&conn);
}
int main(int argc, char **argv)
{
    const char *ca = "/etc/ca-certificates.crt", *out = NULL, *url = NULL;
    for (int i = 1; i < argc; i++) {
        const char *opt = argv[i];
        if (!strcmp(opt, "-q"))
            continue;
        if (!strcmp(opt, "-O") && i + 1 < argc)
            out = argv[++i];
        else if (!strncmp(opt, "-O", 2) && opt[2])
            out = opt + 2;
        else if (!strcmp(opt, "--ca-certificate") && i + 1 < argc)
            ca = argv[++i];
        else if (!strncmp(opt, "--ca-certificate=", 17))
            ca = opt + 17;
        else if (!url && !strncmp(opt, "https://", 8))
            url = opt + 8;
        else
            fail("use wget [-q] [-O FILE] [--ca-certificate FILE] https://host/path");
    }
    if (!url || !*url)
        fail("missing URL");
    for (const unsigned char *p = (const unsigned char *)url; *p; p++)
        if (*p <= 32 || *p == 127)
            fail("invalid URL");
    size_t n = strcspn(url, "/?#");
    char host[320], authority[320];
    if (n >= sizeof host || !n)
        fail("invalid host");
    memcpy(authority, url, n);
    authority[n] = 0;
    strcpy(host, authority);
    char *name = host, *port = "443", *sep = strchr(host, ':');
    if (*host == '[') {
        name++;
        sep = strchr(name, ']');
        if (!sep)
            fail("invalid IPv6 literal");
        *sep++ = 0;
        if (!*sep)
            sep = NULL;
    }
    if (sep) {
        if (*sep != ':')
            fail("invalid authority");
        *sep++ = 0;
        if (!*sep || strspn(sep, "0123456789") != strlen(sep) || strtoul(sep, NULL, 10) > 65535)
            fail("invalid port");
        port = sep;
    }
    if (!*name || strchr(name, '@'))
        fail("invalid host");
    const char *path = url + n;
    if (!*path)
        path = "/";
    if (*path != '/' || strchr(path, '#'))
        fail("invalid request path");
    if (!out) {
        out = strrchr(path, '/') + 1;
        if (!*out || !strcmp(out, ".") || !strcmp(out, ".."))
            out = "index.html";
    }
    signal(SIGPIPE, SIG_IGN);
    connect_tls(name, port, ca);
    fetch(authority, path, out);
    return 0;
}
