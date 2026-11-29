#include "http.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "util.h"

#define POLL_SLICE_MS 100
#define CONNECT_TIMEOUT_SLICES 80   /* 8 s */
#define HEADER_TIMEOUT_SLICES 600   /* 60 s: the server may be resolving the video */
#define IDLE_TIMEOUT_SLICES 300     /* 30 s without a byte */

static bool would_block(void) { return errno == EWOULDBLOCK || errno == EAGAIN; }

/* Waits for the requested event in slices so a cancel flag is noticed quickly. */
static int wait_fd(int fd, short events, int slices, volatile int *cancel)
{
    for (int i = 0; i < slices; i++) {
        if (cancel && *cancel)
            return HTTP_ERR_CANCELLED;
        struct pollfd p = {.fd = fd, .events = events, .revents = 0};
        int r = poll(&p, 1, POLL_SLICE_MS);
        if (r > 0)
            return (p.revents & (POLLERR | POLLNVAL)) ? HTTP_ERR_NET : HTTP_OK;
        if (r < 0 && errno != EINTR)
            return HTTP_ERR_NET;
    }
    return HTTP_ERR_NET;
}

static int connect_nonblocking(uint32_t ip, uint16_t port, volatile int *cancel)
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0)
        return HTTP_ERR_NET;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return HTTP_ERR_NET;
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    sa.sin_addr.s_addr = htonl(ip);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0 && errno != EINPROGRESS &&
        errno != EALREADY && errno != EISCONN) {
        close(fd);
        return HTTP_ERR_NET;
    }
    int w = wait_fd(fd, POLLOUT, CONNECT_TIMEOUT_SLICES, cancel);
    if (w != HTTP_OK) {
        close(fd);
        return w;
    }
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0) {
        close(fd);
        return HTTP_ERR_NET;
    }
    return fd;
}

static int send_all(int fd, const char *data, size_t len, volatile int *cancel)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && would_block()) {
            int w = wait_fd(fd, POLLOUT, IDLE_TIMEOUT_SLICES, cancel);
            if (w != HTTP_OK)
                return w;
            continue;
        }
        return HTTP_ERR_NET;
    }
    return HTTP_OK;
}

int http_open(HttpConn *c, uint32_t ip, uint16_t port, const char *path, volatile int *cancel)
{
    memset(c, 0, sizeof *c);
    c->fd = -1;
    int fd = connect_nonblocking(ip, port, cancel);
    if (fd < 0)
        return fd;
    c->fd = fd;

    char request[512];
    char addr[32];
    format_server_addr(ip, port, addr, sizeof addr);
    int n = snprintf(request, sizeof request,
                     "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: YT3D/1.0\r\nConnection: close\r\n\r\n",
                     path, addr);
    if (n <= 0 || (size_t)n >= sizeof request) {
        http_close(c);
        return HTTP_ERR_NET;
    }
    int r = send_all(fd, request, (size_t)n, cancel);
    if (r != HTTP_OK) {
        http_close(c);
        return r;
    }

    char header[HTTP_LEAD_MAX];
    size_t have = 0;
    int idle = 0;
    for (;;) {
        ssize_t got = recv(fd, header + have, sizeof header - have, 0);
        if (got > 0) {
            have += (size_t)got;
            idle = 0;
            int status;
            size_t body;
            if (http_parse_status(header, have, &status, &body)) {
                c->status = status;
                c->lead_len = have - body;
                memcpy(c->lead, header + body, c->lead_len);
                if (status != 200) {
                    http_close(c);
                    c->status = status;
                    return HTTP_ERR_STATUS;
                }
                return HTTP_OK;
            }
            if (have == sizeof header) {
                http_close(c);
                return HTTP_ERR_NET;
            }
            continue;
        }
        if (got == 0) {
            http_close(c);
            return HTTP_ERR_NET;
        }
        if (!would_block()) {
            http_close(c);
            return HTTP_ERR_NET;
        }
        r = wait_fd(fd, POLLIN, 1, cancel);
        if (r == HTTP_ERR_CANCELLED || r == HTTP_ERR_NET) {
            if (r == HTTP_ERR_NET && ++idle < HEADER_TIMEOUT_SLICES)
                continue;
            http_close(c);
            return r;
        }
    }
}

long http_read(HttpConn *c, uint8_t *dst, size_t max, volatile int *cancel)
{
    if (c->lead_pos < c->lead_len) {
        size_t n = c->lead_len - c->lead_pos;
        if (n > max)
            n = max;
        memcpy(dst, c->lead + c->lead_pos, n);
        c->lead_pos += n;
        return (long)n;
    }
    int idle = 0;
    for (;;) {
        ssize_t got = recv(c->fd, dst, max, 0);
        if (got > 0)
            return (long)got;
        if (got == 0)
            return 0;
        if (!would_block())
            return HTTP_ERR_NET;
        int w = wait_fd(c->fd, POLLIN, 1, cancel);
        if (w == HTTP_ERR_CANCELLED)
            return w;
        if (w == HTTP_ERR_NET && ++idle >= IDLE_TIMEOUT_SLICES)
            return HTTP_ERR_NET;
    }
}

void http_close(HttpConn *c)
{
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
}

int http_get_all(uint32_t ip, uint16_t port, const char *path, size_t max_bytes,
                 uint8_t **out, size_t *out_len, volatile int *cancel)
{
    HttpConn c;
    int r = http_open(&c, ip, port, path, cancel);
    if (r != HTTP_OK)
        return r;
    size_t cap = 4096, len = 0;
    uint8_t *buf = malloc(cap);
    if (!buf) {
        http_close(&c);
        return HTTP_ERR_NET;
    }
    for (;;) {
        if (len == cap) {
            if (cap >= max_bytes)
                break;
            size_t next = cap * 2 > max_bytes ? max_bytes : cap * 2;
            uint8_t *grown = realloc(buf, next);
            if (!grown) {
                free(buf);
                http_close(&c);
                return HTTP_ERR_NET;
            }
            buf = grown;
            cap = next;
        }
        long n = http_read(&c, buf + len, cap - len, cancel);
        if (n == 0)
            break;
        if (n < 0) {
            free(buf);
            http_close(&c);
            return (int)n;
        }
        len += (size_t)n;
    }
    http_close(&c);
    *out = buf;
    *out_len = len;
    return HTTP_OK;
}
