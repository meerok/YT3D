#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../source/util.h"

static void test_morton(void)
{
    assert(morton_offset(0, 0) == 0);
    assert(morton_offset(1, 0) == 1);
    assert(morton_offset(0, 1) == 2);
    assert(morton_offset(1, 1) == 3);
    assert(morton_offset(2, 0) == 4);
    assert(morton_offset(0, 2) == 8);
    assert(morton_offset(4, 0) == 16);
    assert(morton_offset(0, 4) == 32);
    assert(morton_offset(7, 7) == 63);
    /* every position inside a tile maps to a unique slot */
    int seen[64] = {0};
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            size_t o = morton_offset(x, y);
            assert(o < 64 && !seen[o]);
            seen[o] = 1;
        }
}

static void test_tiling(void)
{
    assert(tiled_index(512, 0, 0) == 0);
    assert(tiled_index(512, 8, 0) == 64);
    assert(tiled_index(512, 0, 8) == (size_t)(512 / 8) * 64);
    assert(tiled_index(512, 9, 9) == ((size_t)(512 / 8) + 1) * 64 + 3);

    /* the whole texture is covered exactly once */
    enum { W = 32, H = 16 };
    static unsigned char hit[W * H];
    memset(hit, 0, sizeof hit);
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            size_t i = tiled_index(W, x, y);
            assert(i < W * H && !hit[i]);
            hit[i] = 1;
        }
}

static void test_swizzle(void)
{
    enum { W = 16, H = 16 };
    static uint16_t tex[W * H];
    uint8_t row[W * 3];
    memset(tex, 0, sizeof tex);
    for (unsigned x = 0; x < W; x++) {
        row[x * 3 + 0] = 255;
        row[x * 3 + 1] = 0;
        row[x * 3 + 2] = 0;
    }
    swizzle_rgb565_row(tex, W, H, 0, row, W); /* top image row lands on the top texture row */
    assert(tex[tiled_index(W, 3, H - 1)] == 0xF800);
    assert(tex[tiled_index(W, 3, 0)] == 0);

    static uint32_t out[16 * 8];
    uint32_t src[4 * 2] = {1, 2, 3, 4, 5, 6, 7, 8};
    memset(out, 0, sizeof out);
    swizzle_u32_image(out, 16, 8, src, 4, 2);
    assert(out[tiled_index(16, 0, 7)] == 1);
    assert(out[tiled_index(16, 3, 7)] == 4);
    assert(out[tiled_index(16, 0, 6)] == 5);
    assert(out[tiled_index(16, 3, 6)] == 8);
}

static void test_addresses(void)
{
    uint32_t ip;
    uint16_t port;
    assert(parse_ipv4("192.168.1.20", 12, &ip) && ip == 0xC0A80114u);
    assert(!parse_ipv4("192.168.1", 9, &ip));
    assert(!parse_ipv4("256.1.1.1", 9, &ip));
    assert(!parse_ipv4("1.2.3.4.5", 9, &ip));
    assert(!parse_ipv4("1.2.3.", 6, &ip));
    assert(!parse_ipv4("a.b.c.d", 7, &ip));

    assert(parse_server_addr("192.168.1.20", &ip, &port) && port == DEFAULT_PORT);
    assert(parse_server_addr("10.0.0.5:9000", &ip, &port) && port == 9000 && ip == 0x0A000005u);
    assert(parse_server_addr("  http://10.0.0.5:9000/ ", &ip, &port) && port == 9000);
    assert(!parse_server_addr("10.0.0.5:", &ip, &port));
    assert(!parse_server_addr("10.0.0.5:0", &ip, &port));
    assert(!parse_server_addr("10.0.0.5:70000", &ip, &port));
    assert(!parse_server_addr("example.com", &ip, &port));
    assert(!parse_server_addr("", &ip, &port));

    char text[32];
    format_server_addr(0xC0A80114u, 8765, text, sizeof text);
    assert(strcmp(text, "192.168.1.20:8765") == 0);
}

static void test_url_encode(void)
{
    char out[64];
    assert(url_encode("lofi beats & chill", out, sizeof out) > 0);
    assert(strcmp(out, "lofi%20beats%20%26%20chill") == 0);
    assert(url_encode("caf\xc3\xa9", out, sizeof out) > 0);
    assert(strcmp(out, "caf%C3%A9") == 0);
    assert(url_encode("a-b_c.d~e", out, sizeof out) == 9);
    char small[4];
    assert(url_encode("abcd", small, sizeof small) == 0);
    assert(url_encode("a b", small, sizeof small) == 0);
}

static void test_text(void)
{
    assert(utf8_prefix_len("hello", 10) == 5);
    assert(utf8_prefix_len("hello", 3) == 3);
    assert(utf8_prefix_len("caf\xc3\xa9", 4) == 3); /* would split the two byte e-acute */
    assert(utf8_prefix_len("\xe3\x81\x82\xe3\x81\x84", 4) == 3);

    char t[16];
    format_time(65, t, sizeof t);
    assert(strcmp(t, "1:05") == 0);
    format_time(3725, t, sizeof t);
    assert(strcmp(t, "1:02:05") == 0);
    format_time(0, t, sizeof t);
    assert(strcmp(t, "0:00") == 0);
}

static void test_search(void)
{
    VideoItem item;
    const char *line = "dQw4w9WgXcQ\tA title\tSome channel\t212";
    assert(parse_search_line(line, strlen(line), &item));
    assert(strcmp(item.id, "dQw4w9WgXcQ") == 0);
    assert(strcmp(item.title, "A title") == 0);
    assert(strcmp(item.channel, "Some channel") == 0);
    assert(item.duration == 212);

    assert(!parse_search_line("short\tt\tc\t1", 12, &item));
    const char *missing = "dQw4w9WgXcQ\tonly title";
    assert(!parse_search_line(missing, strlen(missing), &item));
    const char *empty_title = "dQw4w9WgXcQ\t\tchan\t5";
    assert(!parse_search_line(empty_title, strlen(empty_title), &item));
    const char *bad_duration = "dQw4w9WgXcQ\tT\tC\tabc";
    assert(parse_search_line(bad_duration, strlen(bad_duration), &item) && item.duration == 0);

    char long_line[512];
    int n = snprintf(long_line, sizeof long_line, "dQw4w9WgXcQ\t");
    for (int i = 0; i < 200; i++)
        long_line[n++] = 'x';
    n += snprintf(long_line + n, sizeof long_line - (size_t)n, "\tC\t7");
    assert(parse_search_line(long_line, (size_t)n, &item));
    assert(strlen(item.title) == sizeof item.title - 1);

    const char *body = "dQw4w9WgXcQ\tOne\tA\t10\r\n\nbad line\naaaaaaaaaaa\tTwo\tB\t20\n";
    VideoItem items[4];
    assert(parse_search_body(body, strlen(body), items, 4) == 2);
    assert(strcmp(items[1].title, "Two") == 0);
    assert(parse_search_body(body, strlen(body), items, 1) == 1);
}

static void test_protocol(void)
{
    uint16_t w, h, fps;
    const uint8_t header[10] = {'Y', 'T', '3', 'V', 0x40, 0x01, 0xB4, 0x00, 15, 0};
    assert(parse_stream_header(header, sizeof header, &w, &h, &fps));
    assert(w == 320 && h == 180 && fps == 15);
    assert(!parse_stream_header(header, 9, &w, &h, &fps));
    const uint8_t bad[10] = {'X', 'T', '3', 'V', 0, 0, 0, 0, 0, 0};
    assert(!parse_stream_header(bad, sizeof bad, &w, &h, &fps));

    int status;
    size_t body;
    const char *ok = "HTTP/1.0 200 OK\r\nContent-Type: x\r\n\r\nBODY";
    assert(http_parse_status(ok, strlen(ok), &status, &body));
    assert(status == 200 && strcmp(ok + body, "BODY") == 0);
    const char *partial = "HTTP/1.0 200 OK\r\nContent-Type: x\r\n";
    assert(!http_parse_status(partial, strlen(partial), &status, &body));
    const char *notfound = "HTTP/1.1 404 Not Found\r\n\r\n";
    assert(http_parse_status(notfound, strlen(notfound), &status, &body) && status == 404);
    const char *junk = "GET / HTTP/1.0\r\n\r\n";
    assert(!http_parse_status(junk, strlen(junk), &status, &body));
}

static void test_config(void)
{
    Config c;
    const char *text = "server=192.168.1.20:9000\nprofile=2\nunknown=1\n";
    config_parse(text, strlen(text), &c);
    assert(c.has_server && c.ip == 0xC0A80114u && c.port == 9000);
    assert(c.has_profile && c.profile == 2);

    config_parse("server=nonsense\n", 16, &c);
    assert(!c.has_server && !c.has_profile);
    config_parse("", 0, &c);
    assert(!c.has_server);

    Config in = {.has_server = true, .ip = 0x0A000001u, .port = 8765, .has_profile = true, .profile = 1};
    char out[128];
    int n = config_format(&in, out, sizeof out);
    assert(n > 0);
    Config back;
    config_parse(out, (size_t)n, &back);
    assert(back.has_server && back.ip == in.ip && back.port == in.port && back.profile == 1);
}

static void test_ring(void)
{
    Ring r;
    assert(ring_init(&r, 8));
    uint8_t in[12], out[12];
    for (int i = 0; i < 12; i++)
        in[i] = (uint8_t)(i + 1);
    assert(ring_write(&r, in, 6) == 6);
    assert(ring_read(&r, out, 4) == 4 && out[0] == 1 && out[3] == 4);
    assert(ring_write(&r, in + 6, 6) == 6); /* wraps around */
    assert(ring_count(&r) == 8 && ring_space(&r) == 0);
    assert(ring_write(&r, in, 1) == 0);
    assert(ring_read(&r, out, 12) == 8);
    const uint8_t expected[8] = {5, 6, 7, 8, 9, 10, 11, 12};
    assert(memcmp(out, expected, 8) == 0);
    assert(ring_count(&r) == 0);
    ring_free(&r);
}

int main(void)
{
    test_morton();
    test_tiling();
    test_swizzle();
    test_addresses();
    test_url_encode();
    test_text();
    test_search();
    test_protocol();
    test_config();
    test_ring();
    puts("util tests passed");
    return 0;
}
