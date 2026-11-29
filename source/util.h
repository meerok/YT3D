/* Pure helpers: no libctru, no I/O. Everything here is covered by tests/. */
#ifndef YT3D_UTIL_H
#define YT3D_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DEFAULT_PORT 8765
#define MAX_RESULTS 30

/* ---- GPU texture layout (PICA200: 8x8 tiles, Morton order inside a tile) ---- */

/* Offset in pixels inside one 8x8 tile for x, y in 0..7. */
size_t morton_offset(unsigned x, unsigned y);

/* Pixel index of (x, ty) in a tiled texture. ty counts from texture row 0,
 * which is the bottom of the image when sampled with v = 0. */
size_t tiled_index(unsigned tex_w, unsigned x, unsigned ty);

/* Writes one image row (top-down y) of 8-bit RGB into an RGB565 tiled texture.
 * The image is stored flipped so v = 1.0 is the top of the picture. */
void swizzle_rgb565_row(uint16_t *tex, unsigned tex_w, unsigned tex_h,
                        unsigned y, const uint8_t *rgb, unsigned width);

/* Copies a linear 32-bit image (top-down rows) into a tiled texture, flipped
 * the same way as swizzle_rgb565_row. Texture pixels outside w x h are untouched. */
void swizzle_u32_image(uint32_t *tex, unsigned tex_w, unsigned tex_h,
                       const uint32_t *src, unsigned w, unsigned h);

/* ---- text and network helpers ---- */

/* Parses "a.b.c.d" into a host-order address. */
bool parse_ipv4(const char *s, size_t len, uint32_t *out);

/* Accepts "a.b.c.d", "a.b.c.d:port", optionally prefixed by "http://" and
 * followed by "/". Port defaults to DEFAULT_PORT. */
bool parse_server_addr(const char *s, uint32_t *ip, uint16_t *port);

/* Formats an address back to "a.b.c.d:port". */
void format_server_addr(uint32_t ip, uint16_t port, char *out, size_t cap);

/* Percent-encodes a string for a URL query. Returns bytes written (without
 * the terminator) or 0 if the buffer is too small. */
size_t url_encode(const char *in, char *out, size_t cap);

/* Largest prefix length <= max_bytes that does not split a UTF-8 sequence. */
size_t utf8_prefix_len(const char *s, size_t max_bytes);

/* mm:ss or h:mm:ss */
void format_time(uint32_t seconds, char *out, size_t cap);

typedef struct {
    char id[12];
    char title[96];
    char channel[48];
    uint32_t duration;
} VideoItem;

/* One tab separated line: id, title, channel, duration. */
bool parse_search_line(const char *line, size_t len, VideoItem *out);

/* Splits a response body into items. Returns the number parsed (<= max). */
size_t parse_search_body(const char *body, size_t len, VideoItem *items, size_t max);

/* Video stream preamble: "YT3V" + u16 width + u16 height + u16 fps (little endian). */
#define STREAM_HEADER_BYTES 10
bool parse_stream_header(const uint8_t *p, size_t len, uint16_t *w, uint16_t *h, uint16_t *fps);

/* Finds the end of an HTTP response header. On success fills status and the
 * offset of the first body byte. Returns false while the header is incomplete
 * or if the response is not HTTP/1.x. */
bool http_parse_status(const char *buf, size_t len, int *status, size_t *body_offset);

/* ---- settings file ---- */

typedef struct {
    bool has_server;
    uint32_t ip;
    uint16_t port;
    bool has_profile;
    int profile;
} Config;

void config_parse(const char *text, size_t len, Config *out);
int config_format(const Config *cfg, char *out, size_t cap);

/* ---- single producer / single consumer byte ring (caller provides locking) ---- */

typedef struct {
    uint8_t *data;
    size_t cap;
    size_t head;
    size_t count;
} Ring;

bool ring_init(Ring *r, size_t cap);
void ring_free(Ring *r);
size_t ring_count(const Ring *r);
size_t ring_space(const Ring *r);
size_t ring_write(Ring *r, const uint8_t *src, size_t n);
size_t ring_read(Ring *r, uint8_t *dst, size_t n);

#endif
