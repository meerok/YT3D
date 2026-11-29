#include "stream.h"

#include <stdio.h>
#include <string.h>

#include "http.h"

#define NET_STACK_BYTES (64 * 1024)
#define CHUNK_BYTES 8192

static void stream_thread(void *arg)
{
    Stream *s = arg;
    HttpConn conn;
    s->state = STREAM_CONNECTING;
    int r = http_open(&conn, s->ip, s->port, s->path, &s->stop);
    if (r != HTTP_OK) {
        if (r == HTTP_ERR_STATUS)
            s->http_status = conn.status;
        s->state = s->stop ? STREAM_IDLE : STREAM_ERROR;
        return;
    }
    s->state = STREAM_RUNNING;

    uint8_t chunk[CHUNK_BYTES];
    while (!s->stop) {
        LightLock_Lock(&s->lock);
        size_t space = ring_space(&s->ring);
        LightLock_Unlock(&s->lock);
        if (space == 0) {
            svcSleepThread(5 * 1000 * 1000LL);
            continue;
        }
        size_t want = space < sizeof chunk ? space : sizeof chunk;
        long n = http_read(&conn, chunk, want, &s->stop);
        if (n > 0) {
            LightLock_Lock(&s->lock);
            ring_write(&s->ring, chunk, (size_t)n);
            LightLock_Unlock(&s->lock);
        } else if (n == 0) {
            s->state = STREAM_EOF;
            http_close(&conn);
            return;
        } else {
            s->state = s->stop ? STREAM_IDLE : STREAM_ERROR;
            http_close(&conn);
            return;
        }
    }
    http_close(&conn);
}

bool stream_start(Stream *s, uint32_t ip, uint16_t port, const char *path, size_t ring_bytes)
{
    memset(s, 0, sizeof *s);
    if (!ring_init(&s->ring, ring_bytes))
        return false;
    LightLock_Init(&s->lock);
    s->ip = ip;
    s->port = port;
    snprintf(s->path, sizeof s->path, "%s", path);
    s->state = STREAM_CONNECTING;

    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    prio = prio > 0x19 ? prio - 1 : prio;
    s->thread = threadCreate(stream_thread, s, NET_STACK_BYTES, prio, -2, false);
    if (!s->thread) {
        ring_free(&s->ring);
        s->state = STREAM_ERROR;
        return false;
    }
    s->thread_valid = true;
    return true;
}

size_t stream_available(Stream *s)
{
    LightLock_Lock(&s->lock);
    size_t n = ring_count(&s->ring);
    LightLock_Unlock(&s->lock);
    return n;
}

size_t stream_read(Stream *s, uint8_t *dst, size_t n)
{
    LightLock_Lock(&s->lock);
    size_t got = ring_read(&s->ring, dst, n);
    LightLock_Unlock(&s->lock);
    return got;
}

void stream_stop(Stream *s)
{
    if (s->thread_valid) {
        s->stop = 1;
        threadJoin(s->thread, U64_MAX);
        threadFree(s->thread);
        s->thread_valid = false;
    }
    ring_free(&s->ring);
    s->state = STREAM_IDLE;
}
