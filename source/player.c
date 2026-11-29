#include "player.h"

#include <jpeglib.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "stream.h"
#include "util.h"

#define TEX_W 512
#define TEX_H 256
#define MAX_FRAME_BYTES (256 * 1024)
#define VIDEO_RING_BYTES (768 * 1024)
#define AUDIO_RING_BYTES (256 * 1024)
#define AUDIO_RATE 22050
#define AUDIO_BUFFERS 6
#define AUDIO_BUFFER_SAMPLES 4096
#define AUDIO_BUFFER_BYTES (AUDIO_BUFFER_SAMPLES * 2)
#define LATE_DROP_SECONDS 0.15
#define DECODE_STACK_BYTES (128 * 1024)

const QualityProfile PROFILES[PROFILE_COUNT] = {
    {"Fast", 256, 144, 12, 8},
    {"Balanced", 320, 180, 15, 6},
    {"Sharp", 400, 224, 15, 5},
};

/* ---- shared state ---- */

static Stream video_stream;
static Stream audio_stream;
static bool streams_active;
static bool audio_stream_live;

static Thread decode_thread_handle;
static bool decode_thread_valid;
static volatile int decode_stop;
static volatile int decode_finished;

static C3D_Tex video_tex[2];
static bool textures_ready;
static volatile int front_index;
static volatile uint32_t frames_published;
static LightLock frame_lock;
static Tex3DS_SubTexture frame_sub;
static volatile uint16_t frame_w, frame_h;

static volatile PlayerState state = PLAYER_IDLE;
static char message[96];
static uint32_t base_seconds;
static bool paused;
static float volume = 1.0f;

/* audio */
static bool audio_ok;
static bool audio_started;
static bool audio_fallback; /* audio stream failed: use a wall clock */
static bool audio_ended;
static ndspWaveBuf wave_bufs[AUDIO_BUFFERS];
static bool wave_counted[AUDIO_BUFFERS];
static int16_t *wave_data[AUDIO_BUFFERS];
static int next_wave;
static uint64_t samples_done;
static volatile double audio_clock;
static volatile double wall_clock;
static u64 last_tick_ms;

static void set_message(const char *text) { snprintf(message, sizeof message, "%s", text); }

/* ---- clock ---- */

static double media_clock(void)
{
    if (audio_ok && !audio_fallback)
        return audio_clock;
    return wall_clock;
}

/* ---- JPEG decoding ---- */

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
} JpegErrors;

static void jpeg_fail(j_common_ptr cinfo) { longjmp(((JpegErrors *)cinfo->err)->jump, 1); }
static void jpeg_quiet(j_common_ptr cinfo) { (void)cinfo; }

static bool decode_frame(const uint8_t *data, size_t len, C3D_Tex *tex, unsigned w, unsigned h,
                         uint8_t *row)
{
    struct jpeg_decompress_struct cinfo;
    JpegErrors errors;
    cinfo.err = jpeg_std_error(&errors.pub);
    errors.pub.error_exit = jpeg_fail;
    errors.pub.output_message = jpeg_quiet;
    if (setjmp(errors.jump)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = JDCT_IFAST;
    cinfo.do_fancy_upsampling = FALSE;
    jpeg_start_decompress(&cinfo);
    if (cinfo.output_width != w || cinfo.output_height != h || cinfo.output_components != 3) {
        jpeg_abort_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    while (cinfo.output_scanline < cinfo.output_height) {
        unsigned y = cinfo.output_scanline;
        JSAMPROW rows[1] = {row};
        if (jpeg_read_scanlines(&cinfo, rows, 1) != 1)
            break;
        swizzle_rgb565_row((uint16_t *)tex->data, TEX_W, TEX_H, y, row, w);
    }
    bool complete = cinfo.output_scanline == cinfo.output_height;
    if (complete)
        jpeg_finish_decompress(&cinfo);
    else
        jpeg_abort_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return complete;
}

/* ---- decode thread ---- */

static bool read_exact(uint8_t *dst, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (decode_stop)
            return false;
        size_t chunk = stream_read(&video_stream, dst + got, n - got);
        got += chunk;
        if (got >= n)
            break;
        if (chunk == 0) {
            int st = video_stream.state;
            if (st == STREAM_EOF || st == STREAM_ERROR || st == STREAM_IDLE) {
                /* Re-check once: bytes may have arrived between read and state. */
                if (stream_available(&video_stream) == 0)
                    return false;
                continue;
            }
            svcSleepThread(3 * 1000 * 1000LL);
        }
    }
    return true;
}

static void decode_thread(void *arg)
{
    (void)arg;
    uint8_t header[STREAM_HEADER_BYTES];
    uint8_t *frame = malloc(MAX_FRAME_BYTES);
    uint8_t *row = malloc(TEX_W * 3);
    uint16_t w = 0, h = 0, fps = 0;

    if (!frame || !row)
        goto fail_memory;
    if (!read_exact(header, sizeof header))
        goto done;
    if (!parse_stream_header(header, sizeof header, &w, &h, &fps) || w == 0 || h == 0 ||
        w > TEX_W || h > TEX_H || fps < 1 || fps > 60) {
        set_message("Server sent an unexpected video header");
        state = PLAYER_ERROR;
        goto done;
    }

    uint64_t index = 0;
    for (;;) {
        uint8_t length_bytes[4];
        if (!read_exact(length_bytes, 4))
            break;
        uint32_t length = (uint32_t)length_bytes[0] | ((uint32_t)length_bytes[1] << 8) |
                          ((uint32_t)length_bytes[2] << 16) | ((uint32_t)length_bytes[3] << 24);
        if (length == 0 || length > MAX_FRAME_BYTES) {
            set_message("Video stream is corrupt");
            state = PLAYER_ERROR;
            break;
        }
        if (!read_exact(frame, length))
            break;

        double pts = (double)index / (double)fps;
        index++;

        /* Frames are all key frames, so a late frame can be dropped without decoding. */
        if (media_clock() - pts > LATE_DROP_SECONDS)
            continue;

        int back = 1 - front_index;
        if (!decode_frame(frame, length, &video_tex[back], w, h, row))
            continue;
        C3D_TexFlush(&video_tex[back]);

        while (!decode_stop && media_clock() + 0.004 < pts)
            svcSleepThread(2 * 1000 * 1000LL);
        if (decode_stop)
            break;

        LightLock_Lock(&frame_lock);
        frame_w = w;
        frame_h = h;
        front_index = back;
        frames_published++;
        LightLock_Unlock(&frame_lock);
        if (state == PLAYER_LOADING)
            state = paused ? PLAYER_PAUSED : PLAYER_PLAYING;
    }
    goto done;

fail_memory:
    set_message("Out of memory");
    state = PLAYER_ERROR;
done:
    free(frame);
    free(row);
    decode_finished = 1;
}

/* ---- audio ---- */

static void audio_reset_state(void)
{
    audio_started = false;
    audio_fallback = false;
    audio_ended = false;
    next_wave = 0;
    samples_done = 0;
    audio_clock = 0.0;
    wall_clock = 0.0;
    memset(wave_bufs, 0, sizeof wave_bufs);
    memset(wave_counted, 0, sizeof wave_counted);
}

static void apply_volume(void)
{
    if (!audio_ok)
        return;
    float mix[12];
    memset(mix, 0, sizeof mix);
    mix[0] = volume;
    mix[1] = volume;
    ndspChnSetMix(0, mix);
}

static void audio_update(void)
{
    if (!audio_ok || !streams_active || !audio_stream_live)
        return;

    /* Reclaim finished buffers and account for their samples exactly once. */
    for (int i = 0; i < AUDIO_BUFFERS; i++) {
        if (wave_bufs[i].status == NDSP_WBUF_DONE && !wave_counted[i]) {
            samples_done += wave_bufs[i].nsamples;
            wave_counted[i] = true;
        }
    }

    int audio_state = audio_stream.state;
    bool audio_finished = audio_state == STREAM_EOF || audio_state == STREAM_ERROR;
    if (audio_state == STREAM_ERROR && !audio_started)
        audio_fallback = true;

    /* Fill buffers in submission order. */
    for (;;) {
        ndspWaveBuf *wb = &wave_bufs[next_wave];
        bool usable = wb->status == NDSP_WBUF_FREE || wb->status == NDSP_WBUF_DONE;
        if (!usable)
            break;
        size_t available = stream_available(&audio_stream);
        size_t need = AUDIO_BUFFER_BYTES;
        if (!audio_started && !audio_finished && available < 2 * need)
            break;
        if (available < need && !(audio_finished && available > 1))
            break;
        size_t take = available < need ? available : need;
        take &= ~(size_t)1;
        stream_read(&audio_stream, (uint8_t *)wave_data[next_wave], take);
        wb->data_vaddr = wave_data[next_wave];
        wb->nsamples = (u32)(take / 2);
        wb->looping = false;
        wb->offset = 0;
        wb->status = NDSP_WBUF_FREE;
        DSP_FlushDataCache(wave_data[next_wave], (u32)take);
        ndspChnWaveBufAdd(0, wb);
        wave_counted[next_wave] = false;
        audio_started = true;
        next_wave = (next_wave + 1) % AUDIO_BUFFERS;
    }

    /* Clock: finished samples + position inside the buffer being played. */
    uint64_t samples = samples_done;
    for (int i = 0; i < AUDIO_BUFFERS; i++) {
        if (wave_bufs[i].status == NDSP_WBUF_PLAYING)
            samples += ndspChnGetSamplePos(0);
        else if (wave_bufs[i].status == NDSP_WBUF_DONE && !wave_counted[i])
            samples += wave_bufs[i].nsamples;
    }
    audio_clock = (double)samples / (double)AUDIO_RATE;

    if (audio_started && audio_finished && stream_available(&audio_stream) == 0) {
        bool idle = true;
        for (int i = 0; i < AUDIO_BUFFERS; i++)
            if (wave_bufs[i].status == NDSP_WBUF_QUEUED || wave_bufs[i].status == NDSP_WBUF_PLAYING)
                idle = false;
        audio_ended = idle;
    }
}

/* ---- public API ---- */

bool player_init(void)
{
    LightLock_Init(&frame_lock);
    for (int i = 0; i < 2; i++) {
        if (!C3D_TexInit(&video_tex[i], TEX_W, TEX_H, GPU_RGB565))
            return false;
        C3D_TexSetFilter(&video_tex[i], GPU_LINEAR, GPU_LINEAR);
        C3D_TexSetWrap(&video_tex[i], GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    }
    textures_ready = true;

    audio_ok = R_SUCCEEDED(ndspInit());
    if (audio_ok) {
        ndspSetOutputMode(NDSP_OUTPUT_STEREO);
        ndspChnReset(0);
        ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
        ndspChnSetRate(0, (float)AUDIO_RATE);
        ndspChnSetFormat(0, NDSP_FORMAT_MONO_PCM16);
        apply_volume();
        for (int i = 0; i < AUDIO_BUFFERS; i++) {
            wave_data[i] = linearAlloc(AUDIO_BUFFER_BYTES);
            if (!wave_data[i]) {
                audio_ok = false;
                break;
            }
        }
    }
    audio_reset_state();
    return true;
}

void player_stop(void)
{
    if (decode_thread_valid) {
        decode_stop = 1;
        threadJoin(decode_thread_handle, U64_MAX);
        threadFree(decode_thread_handle);
        decode_thread_valid = false;
    }
    if (streams_active) {
        stream_stop(&video_stream);
        if (audio_stream_live)
            stream_stop(&audio_stream);
        audio_stream_live = false;
        streams_active = false;
    }
    if (audio_ok) {
        ndspChnWaveBufClear(0);
        ndspChnSetPaused(0, false);
    }
    audio_reset_state();
    paused = false;
    state = PLAYER_IDLE;
}

void player_exit(void)
{
    player_stop();
    if (audio_ok) {
        for (int i = 0; i < AUDIO_BUFFERS; i++) {
            if (wave_data[i]) {
                linearFree(wave_data[i]);
                wave_data[i] = NULL;
            }
        }
        ndspExit();
        audio_ok = false;
    }
    if (textures_ready) {
        C3D_TexDelete(&video_tex[0]);
        C3D_TexDelete(&video_tex[1]);
        textures_ready = false;
    }
}

void player_start(const char *video_id, uint32_t start_seconds, uint32_t ip, uint16_t port,
                  const QualityProfile *profile)
{
    player_stop();
    if (!textures_ready) {
        set_message("Video output is not ready");
        state = PLAYER_ERROR;
        return;
    }
    for (int i = 0; i < 2; i++) {
        memset(video_tex[i].data, 0, (size_t)TEX_W * TEX_H * 2);
        C3D_TexFlush(&video_tex[i]);
    }
    front_index = 0;
    frames_published = 0;
    frame_w = 0;
    frame_h = 0;
    base_seconds = start_seconds;
    decode_stop = 0;
    decode_finished = 0;
    last_tick_ms = osGetTime();
    set_message(audio_ok ? "" : "No audio: DSP firmware not found (see README)");

    char path[200];
    snprintf(path, sizeof path, "/a/%s?t=%u", video_id, (unsigned)start_seconds);
    audio_stream_live = audio_ok && stream_start(&audio_stream, ip, port, path, AUDIO_RING_BYTES);
    if (!audio_stream_live)
        audio_fallback = true;

    snprintf(path, sizeof path, "/v/%s?t=%u&w=%u&h=%u&fps=%u&q=%u", video_id,
             (unsigned)start_seconds, profile->width, profile->height, profile->fps,
             profile->quality);
    if (!stream_start(&video_stream, ip, port, path, VIDEO_RING_BYTES)) {
        if (audio_stream_live)
            stream_stop(&audio_stream);
        audio_stream_live = false;
        set_message("Could not start the video stream");
        state = PLAYER_ERROR;
        return;
    }
    streams_active = true;

    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    prio = prio > 0x19 ? prio - 1 : prio;
    /* Core 1 is the system core; the app gets a time slice of it (see main). */
    decode_thread_handle = threadCreate(decode_thread, NULL, DECODE_STACK_BYTES, prio, 1, false);
    if (!decode_thread_handle) {
        set_message("Could not start the decoder thread");
        player_stop();
        state = PLAYER_ERROR;
        return;
    }
    decode_thread_valid = true;
    state = PLAYER_LOADING;
}

void player_update(void)
{
    u64 now = osGetTime();
    if (!paused && streams_active)
        wall_clock += (double)(now - last_tick_ms) / 1000.0;
    last_tick_ms = now;

    if (!streams_active)
        return;
    audio_update();

    if (state == PLAYER_LOADING || state == PLAYER_PLAYING || state == PLAYER_PAUSED) {
        int vs = video_stream.state;
        if (frames_published == 0 && (vs == STREAM_ERROR || vs == STREAM_IDLE) && decode_finished) {
            if (video_stream.http_status != 0)
                snprintf(message, sizeof message, "Server error %d (see server log)",
                         video_stream.http_status);
            else
                set_message("Could not reach the server");
            state = PLAYER_ERROR;
        } else if (decode_finished && (!audio_ok || audio_fallback || audio_ended)) {
            if (state != PLAYER_ERROR)
                state = PLAYER_ENDED;
        }
    }
}

void player_toggle_pause(void)
{
    if (state != PLAYER_PLAYING && state != PLAYER_PAUSED && state != PLAYER_LOADING)
        return;
    paused = !paused;
    if (audio_ok)
        ndspChnSetPaused(0, paused);
    if (state == PLAYER_PLAYING || state == PLAYER_PAUSED)
        state = paused ? PLAYER_PAUSED : PLAYER_PLAYING;
}

void player_set_volume(float v)
{
    volume = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
    apply_volume();
}

float player_volume(void) { return volume; }
PlayerState player_state(void) { return state; }
const char *player_message(void) { return message; }
bool player_has_audio(void) { return audio_ok && !audio_fallback; }

double player_position_seconds(void)
{
    return (double)base_seconds + media_clock();
}

bool player_frame(C2D_Image *image, uint16_t *width, uint16_t *height)
{
    LightLock_Lock(&frame_lock);
    uint16_t w = frame_w, h = frame_h;
    int front = front_index;
    uint32_t published = frames_published;
    LightLock_Unlock(&frame_lock);
    if (published == 0 || w == 0 || h == 0)
        return false;
    frame_sub.width = w;
    frame_sub.height = h;
    frame_sub.left = 0.0f;
    frame_sub.right = (float)w / (float)TEX_W;
    frame_sub.top = 1.0f;
    frame_sub.bottom = 1.0f - (float)h / (float)TEX_H;
    image->tex = &video_tex[front];
    image->subtex = &frame_sub;
    *width = w;
    *height = h;
    return true;
}
