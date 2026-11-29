#include <3ds.h>
#include <citro2d.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "http.h"
#include "player.h"
#include "util.h"

#define CONFIG_DIR "sdmc:/3ds/YT3D"
#define CONFIG_PATH CONFIG_DIR "/config.txt"
#define SOC_BUFFER_BYTES 0x100000
#define THUMB_TEX_W 128
#define THUMB_TEX_H 64
#define THUMB_BYTES (THUMB_TEX_W * THUMB_TEX_H * 4)
#define THUMB_SHOWN_W 113
#define ROW_HEIGHT 48.0f
#define LIST_TOP 26.0f
#define LIST_HEIGHT 192.0f
#define SEEK_STEP_SECONDS 10

#define C_BG C2D_Color32(16, 16, 20, 255)
#define C_CARD C2D_Color32(30, 30, 38, 255)
#define C_SELECTED C2D_Color32(46, 46, 62, 255)
#define C_ACCENT C2D_Color32(255, 92, 72, 255)
#define C_TEXT C2D_Color32(238, 238, 244, 255)
#define C_DIM C2D_Color32(146, 146, 164, 255)
#define C_ERROR C2D_Color32(255, 128, 128, 255)
#define C_BAR C2D_Color32(60, 60, 76, 255)

typedef enum { SCREEN_BROWSE, SCREEN_PLAYER } Screen;

typedef struct {
    uint8_t *raw;
    C3D_Tex tex;
    Tex3DS_SubTexture sub;
    volatile int state; /* 0 pending, 1 raw ready, 2 texture ready, 3 failed */
} Thumb;

typedef struct {
    char title[104];
    char channel[56];
    bool ready;
} RowText;

static struct {
    Config cfg;
    Screen screen;
    VideoItem items[MAX_RESULTS];
    int count;
    int selected;
    float scroll;
    Thumb thumbs[MAX_RESULTS];
    RowText rows[MAX_RESULTS];
    char status[120];
    bool status_is_error;
    int playing;
    bool network_ok;
} app;

static C2D_TextBuf text_buf;
static C2D_TextBuf measure_buf;
static void *soc_buffer;

/* ---------------------------------------------------------------- helpers */

static void set_status(const char *text, bool is_error)
{
    snprintf(app.status, sizeof app.status, "%s", text);
    app.status_is_error = is_error;
}

static float text_width(const char *s, float scale)
{
    C2D_TextBufClear(measure_buf);
    C2D_Text t;
    C2D_TextParse(&t, measure_buf, s);
    float w = 0, h = 0;
    C2D_TextGetDimensions(&t, scale, scale, &w, &h);
    return w;
}

static void ellipsize(const char *in, char *out, size_t cap, float max_width, float scale)
{
    snprintf(out, cap, "%s", in);
    if (text_width(out, scale) <= max_width)
        return;
    size_t len = strlen(out);
    while (len > 1) {
        size_t cut = utf8_prefix_len(out, len - 1);
        if (cut == 0 || cut >= len)
            break;
        len = cut;
        char candidate[160];
        snprintf(candidate, sizeof candidate, "%.*s...", (int)len, in);
        if (text_width(candidate, scale) <= max_width) {
            snprintf(out, cap, "%s", candidate);
            return;
        }
    }
    snprintf(out, cap, "...");
}

static void draw_text(const char *s, float x, float y, float z, float scale, u32 color, u32 flags)
{
    C2D_Text t;
    C2D_TextParse(&t, text_buf, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor | flags, x, y, z, scale, scale, color);
}

static void draw_text_wrapped(const char *s, float x, float y, float z, float scale, u32 color,
                              float wrap_width)
{
    C2D_Text t;
    C2D_TextParse(&t, text_buf, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor | C2D_WordWrap, x, y, z, scale, scale, color, wrap_width);
}

static bool prompt_text(const char *hint, const char *initial, char *out, size_t cap)
{
    SwkbdState kb;
    swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, (int)cap - 1);
    swkbdSetHintText(&kb, hint);
    swkbdSetInitialText(&kb, initial ? initial : "");
    out[0] = '\0';
    SwkbdButton button = swkbdInputText(&kb, out, cap);
    return button == SWKBD_BUTTON_CONFIRM && out[0] != '\0';
}

/* ---------------------------------------------------------------- config */

static void config_load(void)
{
    memset(&app.cfg, 0, sizeof app.cfg);
    FILE *f = fopen(CONFIG_PATH, "rb");
    if (f) {
        char text[512];
        size_t n = fread(text, 1, sizeof text, f);
        fclose(f);
        config_parse(text, n, &app.cfg);
    }
    if (!app.cfg.has_profile) {
        bool is_new = false;
        APT_CheckNew3DS(&is_new);
        app.cfg.profile = is_new ? 1 : 0;
    }
    if (app.cfg.profile < 0 || app.cfg.profile >= PROFILE_COUNT)
        app.cfg.profile = 0;
}

static void config_save(void)
{
    mkdir("sdmc:/3ds", 0777);
    mkdir(CONFIG_DIR, 0777);
    char text[128];
    int n = config_format(&app.cfg, text, sizeof text);
    FILE *f = fopen(CONFIG_PATH, "wb");
    if (f) {
        if (n > 0)
            fwrite(text, 1, (size_t)n, f);
        fclose(f);
    }
}

static void edit_server(void)
{
    char current[40] = "";
    if (app.cfg.has_server)
        format_server_addr(app.cfg.ip, app.cfg.port, current, sizeof current);
    char input[64];
    if (!prompt_text("Server address, e.g. 192.168.1.20:8765", current, input, sizeof input))
        return;
    uint32_t ip;
    uint16_t port;
    if (!parse_server_addr(input, &ip, &port)) {
        set_status("That is not a valid address. Use numbers like 192.168.1.20:8765", true);
        return;
    }
    app.cfg.has_server = true;
    app.cfg.ip = ip;
    app.cfg.port = port;
    config_save();
    set_status("Server saved. Press Y to search.", false);
}

/* ---------------------------------------------------------------- jobs */

typedef struct {
    Thread thread;
    bool running;
    volatile int cancel;
    volatile int state; /* 0 idle, 1 running, 2 done, 3 failed */
    char query[128];
    char error[100];
    VideoItem items[MAX_RESULTS];
    int count;
    uint32_t ip;
    uint16_t port;
} SearchJob;

typedef struct {
    Thread thread;
    bool running;
    volatile int cancel;
    char ids[MAX_RESULTS][12];
    int count;
    uint32_t ip;
    uint16_t port;
} ThumbJob;

static SearchJob search_job;
static ThumbJob thumb_job;

static void job_priority(s32 *prio)
{
    *prio = 0x30;
    svcGetThreadPriority(prio, CUR_THREAD_HANDLE);
    if (*prio > 0x19)
        *prio -= 1;
}

static void search_thread(void *arg)
{
    SearchJob *job = arg;
    char encoded[400];
    if (url_encode(job->query, encoded, sizeof encoded) == 0) {
        snprintf(job->error, sizeof job->error, "That search is too long");
        job->state = 3;
        return;
    }
    char path[480];
    snprintf(path, sizeof path, "/search?q=%s&n=15", encoded);

    uint8_t *body = NULL;
    size_t length = 0;
    int r = http_get_all(job->ip, job->port, path, 128 * 1024, &body, &length, &job->cancel);
    if (r == HTTP_ERR_CANCELLED) {
        job->state = 0;
        return;
    }
    if (r != HTTP_OK) {
        snprintf(job->error, sizeof job->error,
                 r == HTTP_ERR_STATUS ? "The server could not search (see its log)"
                                      : "Cannot reach the server. Check the address (X).");
        job->state = 3;
        return;
    }
    job->count = (int)parse_search_body((const char *)body, length, job->items, MAX_RESULTS);
    free(body);
    if (job->count == 0) {
        snprintf(job->error, sizeof job->error, "No results");
        job->state = 3;
        return;
    }
    job->state = 2;
}

static void thumb_thread(void *arg)
{
    ThumbJob *job = arg;
    for (int i = 0; i < job->count && !job->cancel; i++) {
        char path[40];
        snprintf(path, sizeof path, "/thumb/%s", job->ids[i]);
        uint8_t *data = NULL;
        size_t length = 0;
        int r = http_get_all(job->ip, job->port, path, THUMB_BYTES + 1, &data, &length, &job->cancel);
        if (r == HTTP_OK && length == THUMB_BYTES) {
            app.thumbs[i].raw = data;
            app.thumbs[i].state = 1;
        } else {
            free(data);
            if (r == HTTP_ERR_CANCELLED)
                return;
            app.thumbs[i].state = 3;
        }
    }
}

static void stop_search_job(void)
{
    if (search_job.running) {
        search_job.cancel = 1;
        threadJoin(search_job.thread, U64_MAX);
        threadFree(search_job.thread);
        search_job.running = false;
    }
    search_job.state = 0;
}

static void stop_thumb_job(void)
{
    if (thumb_job.running) {
        thumb_job.cancel = 1;
        threadJoin(thumb_job.thread, U64_MAX);
        threadFree(thumb_job.thread);
        thumb_job.running = false;
    }
}

static void clear_results(void)
{
    stop_thumb_job();
    for (int i = 0; i < MAX_RESULTS; i++) {
        if (app.thumbs[i].state == 2)
            C3D_TexDelete(&app.thumbs[i].tex);
        free(app.thumbs[i].raw);
        memset(&app.thumbs[i], 0, sizeof app.thumbs[i]);
    }
    memset(app.rows, 0, sizeof app.rows);
    app.count = 0;
    app.selected = 0;
    app.scroll = 0;
}

static void start_search(const char *query)
{
    stop_search_job();
    clear_results();
    snprintf(search_job.query, sizeof search_job.query, "%s", query);
    search_job.cancel = 0;
    search_job.count = 0;
    search_job.ip = app.cfg.ip;
    search_job.port = app.cfg.port;
    search_job.state = 1;
    s32 prio;
    job_priority(&prio);
    search_job.thread = threadCreate(search_thread, &search_job, 64 * 1024, prio, -2, false);
    if (!search_job.thread) {
        search_job.state = 0;
        set_status("Could not start the search", true);
        return;
    }
    search_job.running = true;
    set_status("Searching...", false);
}

static void prepare_rows(void)
{
    for (int i = 0; i < app.count; i++) {
        char meta[96];
        char time_text[16];
        format_time(app.items[i].duration, time_text, sizeof time_text);
        snprintf(meta, sizeof meta, "%s  %s", app.items[i].channel, time_text);
        ellipsize(app.items[i].title, app.rows[i].title, sizeof app.rows[i].title, 232.0f, 0.46f);
        ellipsize(meta, app.rows[i].channel, sizeof app.rows[i].channel, 232.0f, 0.38f);
        app.rows[i].ready = true;
    }
}

static void poll_search(void)
{
    if (!search_job.running || search_job.state < 2)
        return;
    threadJoin(search_job.thread, U64_MAX);
    threadFree(search_job.thread);
    search_job.running = false;

    if (search_job.state == 2) {
        memcpy(app.items, search_job.items, sizeof(VideoItem) * (size_t)search_job.count);
        app.count = search_job.count;
        prepare_rows();
        set_status("", false);

        thumb_job.cancel = 0;
        thumb_job.count = app.count;
        thumb_job.ip = app.cfg.ip;
        thumb_job.port = app.cfg.port;
        for (int i = 0; i < app.count; i++)
            snprintf(thumb_job.ids[i], sizeof thumb_job.ids[i], "%s", app.items[i].id);
        s32 prio;
        job_priority(&prio);
        thumb_job.thread = threadCreate(thumb_thread, &thumb_job, 64 * 1024, prio, -2, false);
        thumb_job.running = thumb_job.thread != NULL;
    } else {
        set_status(search_job.error, true);
    }
    search_job.state = 0;
}

static void upload_ready_thumbs(void)
{
    for (int i = 0; i < app.count; i++) {
        Thumb *t = &app.thumbs[i];
        if (t->state != 1)
            continue;
        if (C3D_TexInit(&t->tex, THUMB_TEX_W, THUMB_TEX_H, GPU_RGBA8)) {
            swizzle_u32_image((uint32_t *)t->tex.data, THUMB_TEX_W, THUMB_TEX_H,
                              (const uint32_t *)t->raw, THUMB_TEX_W, THUMB_TEX_H);
            C3D_TexFlush(&t->tex);
            C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
            C3D_TexSetWrap(&t->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
            t->sub.width = THUMB_SHOWN_W;
            t->sub.height = THUMB_TEX_H;
            t->sub.left = 0.0f;
            t->sub.right = (float)THUMB_SHOWN_W / (float)THUMB_TEX_W;
            t->sub.top = 1.0f;
            t->sub.bottom = 0.0f;
            t->state = 2;
        } else {
            t->state = 3;
        }
        free(t->raw);
        t->raw = NULL;
    }
}

/* ---------------------------------------------------------------- playback control */

static void play_index(int index)
{
    if (!app.cfg.has_server || index < 0 || index >= app.count)
        return;
    app.playing = index;
    app.screen = SCREEN_PLAYER;
    player_start(app.items[index].id, 0, app.cfg.ip, app.cfg.port, &PROFILES[app.cfg.profile]);
}

static void seek_to(double seconds)
{
    if (app.playing < 0)
        return;
    uint32_t duration = app.items[app.playing].duration;
    if (seconds < 0)
        seconds = 0;
    if (duration > 0 && seconds > (double)duration - 1.0)
        seconds = (double)duration - 1.0;
    player_start(app.items[app.playing].id, (uint32_t)seconds, app.cfg.ip, app.cfg.port,
                 &PROFILES[app.cfg.profile]);
}

/* ---------------------------------------------------------------- drawing */

static void draw_thumb(int index, float x, float y, float z, float sx, float sy)
{
    Thumb *t = &app.thumbs[index];
    if (t->state == 2) {
        C2D_Image image = {&t->tex, &t->sub};
        C2D_DrawImageAt(image, x, y, z, NULL, sx, sy);
    } else {
        C2D_DrawRectSolid(x, y, z, THUMB_SHOWN_W * sx, THUMB_TEX_H * sy, C_CARD);
    }
}

static void draw_browse_top(void)
{
    C2D_DrawRectSolid(0, 0, 0.1f, 400, 26, C_CARD);
    C2D_DrawRectSolid(0, 0, 0.2f, 5, 26, C_ACCENT);
    draw_text("YT3D", 14, 4, 0.3f, 0.6f, C_TEXT, 0);
    char addr[48] = "No server set";
    if (app.cfg.has_server)
        format_server_addr(app.cfg.ip, app.cfg.port, addr, sizeof addr);
    draw_text(addr, 388, 7, 0.3f, 0.4f, C_DIM, C2D_AlignRight);

    if (app.count == 0) {
        draw_text("Press Y to search", 200, 98, 0.3f, 0.7f, C_TEXT, C2D_AlignCenter);
        draw_text(app.status[0] ? app.status : "Press X to set the server address", 200, 132, 0.3f,
                  0.42f, app.status_is_error ? C_ERROR : C_DIM, C2D_AlignCenter);
        return;
    }
    const VideoItem *item = &app.items[app.selected];
    draw_thumb(app.selected, 14, 38, 0.3f, 2.0f, 2.0f);

    char time_text[16];
    format_time(item->duration, time_text, sizeof time_text);
    draw_text(time_text, 252, 40, 0.3f, 0.6f, C_ACCENT, 0);
    draw_text(item->channel, 252, 68, 0.3f, 0.45f, C_DIM, 0);
    char counter[24];
    snprintf(counter, sizeof counter, "%d of %d", app.selected + 1, app.count);
    draw_text(counter, 252, 92, 0.3f, 0.4f, C_DIM, 0);
    draw_text_wrapped(item->title, 14, 176, 0.3f, 0.52f, C_TEXT, 372);
}

static void draw_browse_bottom(void)
{
    float first = app.scroll;
    for (int i = 0; i < app.count; i++) {
        float y = LIST_TOP + (float)i * ROW_HEIGHT - first;
        if (y + ROW_HEIGHT < LIST_TOP || y > LIST_TOP + LIST_HEIGHT)
            continue;
        bool selected = i == app.selected;
        C2D_DrawRectSolid(0, y, 0.3f, 320, ROW_HEIGHT, selected ? C_SELECTED : C_BG);
        if (selected)
            C2D_DrawRectSolid(0, y, 0.4f, 4, ROW_HEIGHT, C_ACCENT);
        draw_thumb(i, 10, y + 8, 0.4f, 0.5f, 0.5f);
        if (app.rows[i].ready) {
            draw_text(app.rows[i].title, 76, y + 6, 0.5f, 0.46f, C_TEXT, 0);
            draw_text(app.rows[i].channel, 76, y + 27, 0.5f, 0.38f, C_DIM, 0);
        }
    }
    /* Header and footer are drawn last so scrolled rows never show through. */
    C2D_DrawRectSolid(0, 0, 0.7f, 320, LIST_TOP, C_CARD);
    draw_text("Results", 12, 5, 0.8f, 0.5f, C_TEXT, 0);
    draw_text(PROFILES[app.cfg.profile].name, 308, 7, 0.8f, 0.4f, C_DIM, C2D_AlignRight);
    C2D_DrawRectSolid(0, LIST_TOP + LIST_HEIGHT, 0.7f, 320, 240 - LIST_TOP - LIST_HEIGHT, C_CARD);
    if (app.status[0]) {
        draw_text(app.status, 8, LIST_TOP + LIST_HEIGHT + 4, 0.8f, 0.38f,
                  app.status_is_error ? C_ERROR : C_DIM, 0);
    } else {
        draw_text("A play   Y search   X server   SELECT quality", 8, LIST_TOP + LIST_HEIGHT + 4, 0.8f,
                  0.36f, C_DIM, 0);
    }
}

static void draw_player_top(void)
{
    C2D_Image image;
    uint16_t w, h;
    if (player_frame(&image, &w, &h)) {
        float scale = 400.0f / (float)w;
        if (240.0f / (float)h < scale)
            scale = 240.0f / (float)h;
        float x = (400.0f - (float)w * scale) * 0.5f;
        float y = (240.0f - (float)h * scale) * 0.5f;
        C2D_DrawImageAt(image, x, y, 0.3f, NULL, scale, scale);
        return;
    }
    PlayerState st = player_state();
    if (st == PLAYER_ERROR) {
        draw_text("Playback problem", 200, 96, 0.3f, 0.7f, C_TEXT, C2D_AlignCenter);
        draw_text(player_message(), 200, 130, 0.3f, 0.42f, C_ERROR, C2D_AlignCenter);
    } else {
        draw_text("Loading", 200, 106, 0.3f, 0.7f, C_TEXT, C2D_AlignCenter);
        draw_text("The first start can take a few seconds", 200, 138, 0.3f, 0.4f, C_DIM,
                  C2D_AlignCenter);
    }
}

#define BAR_X 20.0f
#define BAR_W 280.0f
#define BAR_Y 118.0f
#define BTN_Y 176.0f
#define BTN_BACK_X 86.0f
#define BTN_PLAY_X 160.0f
#define BTN_FWD_X 234.0f
#define BTN_R 24.0f

static void draw_player_bottom(void)
{
    const VideoItem *item = &app.items[app.playing];
    char title[104];
    ellipsize(item->title, title, sizeof title, 290.0f, 0.5f);
    draw_text(title, 16, 12, 0.3f, 0.5f, C_TEXT, 0);
    draw_text(item->channel, 16, 34, 0.3f, 0.4f, C_DIM, 0);

    double pos = player_position_seconds();
    if (item->duration > 0 && pos > item->duration)
        pos = item->duration;
    char now_text[16], total_text[16], line[40];
    format_time((uint32_t)pos, now_text, sizeof now_text);
    format_time(item->duration, total_text, sizeof total_text);
    snprintf(line, sizeof line, "%s / %s", now_text, total_text);
    draw_text(line, 160, 82, 0.3f, 0.5f, C_TEXT, C2D_AlignCenter);

    float fraction = item->duration > 0 ? (float)(pos / (double)item->duration) : 0.0f;
    if (fraction > 1.0f)
        fraction = 1.0f;
    C2D_DrawRectSolid(BAR_X, BAR_Y, 0.3f, BAR_W, 6, C_BAR);
    C2D_DrawRectSolid(BAR_X, BAR_Y, 0.4f, BAR_W * fraction, 6, C_ACCENT);
    C2D_DrawCircleSolid(BAR_X + BAR_W * fraction, BAR_Y + 3, 0.5f, 7, C_TEXT);

    C2D_DrawCircleSolid(BTN_BACK_X, BTN_Y, 0.3f, BTN_R, C_CARD);
    C2D_DrawCircleSolid(BTN_FWD_X, BTN_Y, 0.3f, BTN_R, C_CARD);
    C2D_DrawCircleSolid(BTN_PLAY_X, BTN_Y, 0.3f, BTN_R + 4, C_ACCENT);
    draw_text("-10", BTN_BACK_X, BTN_Y - 9, 0.4f, 0.5f, C_TEXT, C2D_AlignCenter);
    draw_text("+10", BTN_FWD_X, BTN_Y - 9, 0.4f, 0.5f, C_TEXT, C2D_AlignCenter);
    if (player_state() == PLAYER_PAUSED || player_state() == PLAYER_ENDED) {
        C2D_DrawTriangle(BTN_PLAY_X - 7, BTN_Y - 11, C_TEXT, BTN_PLAY_X - 7, BTN_Y + 11, C_TEXT,
                         BTN_PLAY_X + 11, BTN_Y, C_TEXT, 0.5f);
    } else {
        C2D_DrawRectSolid(BTN_PLAY_X - 8, BTN_Y - 10, 0.5f, 5, 20, C_TEXT);
        C2D_DrawRectSolid(BTN_PLAY_X + 3, BTN_Y - 10, 0.5f, 5, 20, C_TEXT);
    }

    draw_text("Vol", 20, 216, 0.3f, 0.38f, C_DIM, 0);
    C2D_DrawRectSolid(48, 221, 0.3f, 120, 4, C_BAR);
    C2D_DrawRectSolid(48, 221, 0.4f, 120 * player_volume(), 4, C_DIM);
    const char *note = player_message();
    if (note[0])
        draw_text(note, 300, 214, 0.3f, 0.34f, C_ERROR, C2D_AlignRight);
    else
        draw_text("A pause  B back  L/R seek", 300, 216, 0.3f, 0.34f, C_DIM, C2D_AlignRight);
}

/* ---------------------------------------------------------------- input */

static void update_scroll(void)
{
    float max_scroll = (float)app.count * ROW_HEIGHT - LIST_HEIGHT;
    if (max_scroll < 0)
        max_scroll = 0;
    float target = (float)app.selected * ROW_HEIGHT - ROW_HEIGHT;
    if (target < 0)
        target = 0;
    if (target > max_scroll)
        target = max_scroll;
    app.scroll += (target - app.scroll) * 0.25f;
    if ((target - app.scroll) * (target - app.scroll) < 0.04f)
        app.scroll = target;
}

static void handle_browse_input(u32 down, u32 repeat, const touchPosition *touch)
{
    if (app.count > 0) {
        if ((repeat & KEY_DOWN) && app.selected + 1 < app.count)
            app.selected++;
        if ((repeat & KEY_UP) && app.selected > 0)
            app.selected--;
        if (down & KEY_R)
            app.selected = app.selected + 4 < app.count ? app.selected + 4 : app.count - 1;
        if (down & KEY_L)
            app.selected = app.selected >= 4 ? app.selected - 4 : 0;
        if (down & KEY_A)
            play_index(app.selected);
        if ((down & KEY_TOUCH) && touch->py >= LIST_TOP && touch->py < LIST_TOP + LIST_HEIGHT) {
            int row = (int)((touch->py - LIST_TOP + app.scroll) / ROW_HEIGHT);
            if (row >= 0 && row < app.count) {
                app.selected = row;
                play_index(row);
            }
        }
    }
    if (down & KEY_Y) {
        if (!app.cfg.has_server) {
            edit_server();
        } else {
            char query[128];
            if (prompt_text("Search videos", NULL, query, sizeof query))
                start_search(query);
        }
    }
    if (down & KEY_X)
        edit_server();
    if (down & KEY_SELECT) {
        app.cfg.profile = (app.cfg.profile + 1) % PROFILE_COUNT;
        config_save();
        char text[64];
        snprintf(text, sizeof text, "Quality: %s", PROFILES[app.cfg.profile].name);
        set_status(text, false);
    }
}

static bool in_circle(const touchPosition *t, float cx, float cy, float r)
{
    float dx = (float)t->px - cx, dy = (float)t->py - cy;
    return dx * dx + dy * dy <= r * r;
}

static void handle_player_input(u32 down, u32 repeat, const touchPosition *touch)
{
    if (down & KEY_B) {
        player_stop();
        app.screen = SCREEN_BROWSE;
        return;
    }
    if (down & KEY_A)
        player_toggle_pause();
    if (down & KEY_R)
        seek_to(player_position_seconds() + SEEK_STEP_SECONDS);
    if (down & KEY_L)
        seek_to(player_position_seconds() - SEEK_STEP_SECONDS);
    if (repeat & KEY_UP)
        player_set_volume(player_volume() + 0.05f);
    if (repeat & KEY_DOWN)
        player_set_volume(player_volume() - 0.05f);

    if (down & KEY_TOUCH) {
        uint32_t duration = app.items[app.playing].duration;
        if (touch->py >= BAR_Y - 14 && touch->py <= BAR_Y + 20 && duration > 0 &&
            touch->px >= BAR_X - 4 && touch->px <= BAR_X + BAR_W + 4) {
            float f = ((float)touch->px - BAR_X) / BAR_W;
            f = f < 0 ? 0 : (f > 1 ? 1 : f);
            seek_to((double)f * (double)duration);
        } else if (in_circle(touch, BTN_PLAY_X, BTN_Y, BTN_R + 4)) {
            if (player_state() == PLAYER_ENDED)
                seek_to(0);
            else
                player_toggle_pause();
        } else if (in_circle(touch, BTN_BACK_X, BTN_Y, BTN_R)) {
            seek_to(player_position_seconds() - SEEK_STEP_SECONDS);
        } else if (in_circle(touch, BTN_FWD_X, BTN_Y, BTN_R)) {
            seek_to(player_position_seconds() + SEEK_STEP_SECONDS);
        }
    }
}

/* ---------------------------------------------------------------- main */

int main(void)
{
    gfxInitDefault();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
    C3D_RenderTarget *top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    C3D_RenderTarget *bottom = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    text_buf = C2D_TextBufNew(4096);
    measure_buf = C2D_TextBufNew(512);

    osSetSpeedupEnable(true);
    APT_SetAppCpuTimeLimit(70);

    soc_buffer = memalign(0x1000, SOC_BUFFER_BYTES);
    app.network_ok = soc_buffer && R_SUCCEEDED(socInit(soc_buffer, SOC_BUFFER_BYTES));
    player_init();
    hidSetRepeatParameters(20, 5);

    config_load();
    app.playing = -1;
    if (!app.network_ok)
        set_status("Network could not be started. Is Wi-Fi on?", true);
    else if (!app.cfg.has_server)
        edit_server();
    if (app.cfg.has_server && app.status[0] == '\0')
        set_status("Press Y to search", false);

    while (aptMainLoop()) {
        hidScanInput();
        u32 down = hidKeysDown();
        u32 repeat = hidKeysDownRepeat();
        touchPosition touch = {0, 0};
        if (down & KEY_TOUCH)
            hidTouchRead(&touch);
        if (down & KEY_START)
            break;

        poll_search();
        upload_ready_thumbs();
        player_update();

        if (app.screen == SCREEN_BROWSE)
            handle_browse_input(down, repeat, &touch);
        else
            handle_player_input(down, repeat, &touch);
        update_scroll();

        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(text_buf);
        C2D_TargetClear(top, C_BG);
        C2D_TargetClear(bottom, C_BG);

        C2D_SceneBegin(top);
        if (app.screen == SCREEN_BROWSE)
            draw_browse_top();
        else
            draw_player_top();

        C2D_SceneBegin(bottom);
        if (app.screen == SCREEN_BROWSE)
            draw_browse_bottom();
        else
            draw_player_bottom();
        C3D_FrameEnd(0);
    }

    stop_search_job();
    clear_results();
    player_exit();
    if (app.network_ok)
        socExit();
    free(soc_buffer);
    C2D_TextBufDelete(text_buf);
    C2D_TextBufDelete(measure_buf);
    C2D_Fini();
    C3D_Fini();
    gfxExit();
    return 0;
}
