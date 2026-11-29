/* Minimal blocking-with-cancel HTTP/1.0 client over BSD sockets (IPv4 literal only). */
#ifndef YT3D_HTTP_H
#define YT3D_HTTP_H

#include <stddef.h>
#include <stdint.h>

#define HTTP_LEAD_MAX 2048

typedef struct {
    int fd;
    int status;
    uint8_t lead[HTTP_LEAD_MAX];
    size_t lead_len;
    size_t lead_pos;
} HttpConn;

enum {
    HTTP_OK = 0,
    HTTP_ERR_NET = -1,
    HTTP_ERR_CANCELLED = -2,
    HTTP_ERR_STATUS = -3
};

/* Connects, sends GET and reads the response header. On HTTP_ERR_STATUS the
 * status code is in conn->status. On success the connection stays open. */
int http_open(HttpConn *c, uint32_t ip, uint16_t port, const char *path, volatile int *cancel);

/* Returns bytes read (>0), 0 at end of body, HTTP_ERR_NET or HTTP_ERR_CANCELLED. */
long http_read(HttpConn *c, uint8_t *dst, size_t max, volatile int *cancel);

void http_close(HttpConn *c);

/* Downloads a whole body up to max_bytes into a malloc'd buffer. */
int http_get_all(uint32_t ip, uint16_t port, const char *path, size_t max_bytes,
                 uint8_t **out, size_t *out_len, volatile int *cancel);

#endif
