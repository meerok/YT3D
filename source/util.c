#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- texture layout ---- */

size_t morton_offset(unsigned x, unsigned y)
{
    return (x & 1u) | ((y & 1u) << 1) | ((x & 2u) << 1) | ((y & 2u) << 2) |
           ((x & 4u) << 2) | ((y & 4u) << 3);
}

size_t tiled_index(unsigned tex_w, unsigned x, unsigned ty)
{
    size_t tile = (size_t)(ty >> 3) * (tex_w >> 3) + (x >> 3);
    return tile * 64 + morton_offset(x & 7u, ty & 7u);
}

void swizzle_rgb565_row(uint16_t *tex, unsigned tex_w, unsigned tex_h,
                        unsigned y, const uint8_t *rgb, unsigned width)
{
    unsigned ty = tex_h - 1u - y;
    for (unsigned x = 0; x < width; x++) {
        unsigned r = rgb[x * 3 + 0], g = rgb[x * 3 + 1], b = rgb[x * 3 + 2];
        tex[tiled_index(tex_w, x, ty)] =
            (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    }
}

void swizzle_u32_image(uint32_t *tex, unsigned tex_w, unsigned tex_h,
                       const uint32_t *src, unsigned w, unsigned h)
{
    for (unsigned y = 0; y < h; y++) {
        unsigned ty = tex_h - 1u - y;
        for (unsigned x = 0; x < w; x++)
            tex[tiled_index(tex_w, x, ty)] = src[(size_t)y * w + x];
    }
}

/* ---- text and network helpers ---- */

bool parse_ipv4(const char *s, size_t len, uint32_t *out)
{
    uint32_t value = 0;
    size_t i = 0;
    for (int part = 0; part < 4; part++) {
        if (i >= len || s[i] < '0' || s[i] > '9')
            return false;
        unsigned v = 0, digits = 0;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            v = v * 10 + (unsigned)(s[i] - '0');
            if (++digits > 3 || v > 255)
                return false;
            i++;
        }
        value = (value << 8) | v;
        if (part < 3) {
            if (i >= len || s[i] != '.')
                return false;
            i++;
        }
    }
    if (i != len)
        return false;
    *out = value;
    return true;
}

bool parse_server_addr(const char *s, uint32_t *ip, uint16_t *port)
{
    while (*s == ' ' || *s == '\t')
        s++;
    if (strncmp(s, "http://", 7) == 0)
        s += 7;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '/' || s[len - 1] == ' ' || s[len - 1] == '\r' ||
                       s[len - 1] == '\n' || s[len - 1] == '\t'))
        len--;
    const char *colon = memchr(s, ':', len);
    size_t host_len = colon ? (size_t)(colon - s) : len;
    uint32_t addr;
    if (!parse_ipv4(s, host_len, &addr))
        return false;
    unsigned p = DEFAULT_PORT;
    if (colon) {
        size_t i = host_len + 1;
        if (i >= len)
            return false;
        p = 0;
        for (; i < len; i++) {
            if (s[i] < '0' || s[i] > '9')
                return false;
            p = p * 10 + (unsigned)(s[i] - '0');
            if (p > 65535)
                return false;
        }
        if (p == 0)
            return false;
    }
    *ip = addr;
    *port = (uint16_t)p;
    return true;
}

void format_server_addr(uint32_t ip, uint16_t port, char *out, size_t cap)
{
    snprintf(out, cap, "%u.%u.%u.%u:%u", (unsigned)(ip >> 24) & 255u, (unsigned)(ip >> 16) & 255u,
             (unsigned)(ip >> 8) & 255u, (unsigned)ip & 255u, (unsigned)port);
}

size_t url_encode(const char *in, char *out, size_t cap)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t n = 0;
    for (; *in; in++) {
        unsigned char c = (unsigned char)*in;
        bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                     (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        size_t need = plain ? 1 : 3;
        if (n + need + 1 > cap)
            return 0;
        if (plain) {
            out[n++] = (char)c;
        } else {
            out[n++] = '%';
            out[n++] = hex[c >> 4];
            out[n++] = hex[c & 15];
        }
    }
    if (n + 1 > cap)
        return 0;
    out[n] = '\0';
    return n;
}

size_t utf8_prefix_len(const char *s, size_t max_bytes)
{
    size_t len = strlen(s);
    if (len <= max_bytes)
        return len;
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0u) == 0x80u)
        cut--;
    return cut;
}

void format_time(uint32_t seconds, char *out, size_t cap)
{
    uint32_t h = seconds / 3600, m = (seconds / 60) % 60, s = seconds % 60;
    if (h > 0)
        snprintf(out, cap, "%u:%02u:%02u", (unsigned)h, (unsigned)m, (unsigned)s);
    else
        snprintf(out, cap, "%u:%02u", (unsigned)m, (unsigned)s);
}

static void copy_field(char *dst, size_t cap, const char *src, size_t len)
{
    size_t keep = len < cap - 1 ? len : cap - 1;
    char tmp[256];
    if (keep >= sizeof tmp)
        keep = sizeof tmp - 1;
    memcpy(tmp, src, keep);
    tmp[keep] = '\0';
    size_t cut = utf8_prefix_len(tmp, cap - 1);
    memcpy(dst, tmp, cut);
    dst[cut] = '\0';
}

bool parse_search_line(const char *line, size_t len, VideoItem *out)
{
    const char *end = line + len;
    const char *f[4];
    size_t n[4];
    const char *p = line;
    for (int i = 0; i < 4; i++) {
        const char *tab = i < 3 ? memchr(p, '\t', (size_t)(end - p)) : NULL;
        const char *stop = tab ? tab : end;
        if (i < 3 && !tab)
            return false;
        f[i] = p;
        n[i] = (size_t)(stop - p);
        p = stop + 1;
    }
    if (n[0] != 11)
        return false;
    uint32_t duration = 0;
    for (size_t i = 0; i < n[3]; i++) {
        if (f[3][i] < '0' || f[3][i] > '9')
            break;
        if (duration > 40000000u)
            break;
        duration = duration * 10 + (uint32_t)(f[3][i] - '0');
    }
    memset(out, 0, sizeof *out);
    memcpy(out->id, f[0], 11);
    copy_field(out->title, sizeof out->title, f[1], n[1]);
    copy_field(out->channel, sizeof out->channel, f[2], n[2]);
    out->duration = duration;
    return out->title[0] != '\0';
}

size_t parse_search_body(const char *body, size_t len, VideoItem *items, size_t max)
{
    size_t count = 0, pos = 0;
    while (pos < len && count < max) {
        const char *nl = memchr(body + pos, '\n', len - pos);
        size_t line_len = nl ? (size_t)(nl - (body + pos)) : len - pos;
        size_t trimmed = line_len;
        if (trimmed > 0 && body[pos + trimmed - 1] == '\r')
            trimmed--;
        if (trimmed > 0 && parse_search_line(body + pos, trimmed, &items[count]))
            count++;
        pos += line_len + 1;
    }
    return count;
}

bool parse_stream_header(const uint8_t *p, size_t len, uint16_t *w, uint16_t *h, uint16_t *fps)
{
    if (len < STREAM_HEADER_BYTES || memcmp(p, "YT3V", 4) != 0)
        return false;
    *w = (uint16_t)(p[4] | (p[5] << 8));
    *h = (uint16_t)(p[6] | (p[7] << 8));
    *fps = (uint16_t)(p[8] | (p[9] << 8));
    return true;
}

bool http_parse_status(const char *buf, size_t len, int *status, size_t *body_offset)
{
    if (len < 12 || memcmp(buf, "HTTP/1.", 7) != 0)
        return false;
    size_t end = 0;
    bool found = false;
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            end = i + 4;
            found = true;
            break;
        }
    }
    if (!found)
        return false;
    if (buf[8] != ' ' || buf[9] < '0' || buf[9] > '9' || buf[10] < '0' || buf[10] > '9' ||
        buf[11] < '0' || buf[11] > '9')
        return false;
    *status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
    *body_offset = end;
    return true;
}

/* ---- settings file ---- */

void config_parse(const char *text, size_t len, Config *out)
{
    memset(out, 0, sizeof *out);
    size_t pos = 0;
    while (pos < len) {
        const char *nl = memchr(text + pos, '\n', len - pos);
        size_t line_len = nl ? (size_t)(nl - (text + pos)) : len - pos;
        char line[160];
        size_t keep = line_len < sizeof line - 1 ? line_len : sizeof line - 1;
        memcpy(line, text + pos, keep);
        line[keep] = '\0';
        pos += line_len + 1;

        char *eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq = '\0';
        const char *key = line;
        const char *value = eq + 1;
        if (strcmp(key, "server") == 0) {
            uint32_t ip;
            uint16_t port;
            if (parse_server_addr(value, &ip, &port)) {
                out->has_server = true;
                out->ip = ip;
                out->port = port;
            }
        } else if (strcmp(key, "profile") == 0) {
            if (value[0] >= '0' && value[0] <= '9') {
                out->has_profile = true;
                out->profile = atoi(value);
            }
        }
    }
}

int config_format(const Config *cfg, char *out, size_t cap)
{
    char addr[32];
    format_server_addr(cfg->ip, cfg->port, addr, sizeof addr);
    return snprintf(out, cap, "server=%s\nprofile=%d\n", addr, cfg->profile);
}

/* ---- ring ---- */

bool ring_init(Ring *r, size_t cap)
{
    r->data = malloc(cap);
    r->cap = r->data ? cap : 0;
    r->head = 0;
    r->count = 0;
    return r->data != NULL;
}

void ring_free(Ring *r)
{
    free(r->data);
    memset(r, 0, sizeof *r);
}

size_t ring_count(const Ring *r) { return r->count; }
size_t ring_space(const Ring *r) { return r->cap - r->count; }

size_t ring_write(Ring *r, const uint8_t *src, size_t n)
{
    size_t space = ring_space(r);
    if (n > space)
        n = space;
    size_t tail = (r->head + r->count) % r->cap;
    size_t first = r->cap - tail;
    if (first > n)
        first = n;
    memcpy(r->data + tail, src, first);
    memcpy(r->data, src + first, n - first);
    r->count += n;
    return n;
}

size_t ring_read(Ring *r, uint8_t *dst, size_t n)
{
    if (n > r->count)
        n = r->count;
    size_t first = r->cap - r->head;
    if (first > n)
        first = n;
    memcpy(dst, r->data + r->head, first);
    memcpy(dst + first, r->data, n - first);
    r->head = (r->head + n) % r->cap;
    r->count -= n;
    return n;
}
