/* A background HTTP download feeding a byte ring buffer. */
#ifndef YT3D_STREAM_H
#define YT3D_STREAM_H

#include <3ds.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util.h"

typedef enum {
    STREAM_IDLE = 0,
    STREAM_CONNECTING,
    STREAM_RUNNING,
    STREAM_EOF,
    STREAM_ERROR
} StreamState;

typedef struct {
    Ring ring;
    LightLock lock;
    Thread thread;
    bool thread_valid;
    volatile int stop;
    volatile int state;
    volatile int http_status;
    uint32_t ip;
    uint16_t port;
    char path[200];
} Stream;

bool stream_start(Stream *s, uint32_t ip, uint16_t port, const char *path, size_t ring_bytes);
size_t stream_available(Stream *s);
size_t stream_read(Stream *s, uint8_t *dst, size_t n);
void stream_stop(Stream *s);

#endif
