/* Audio/video playback: MJPEG frames decoded on the second core, PCM through ndsp.
 * Video presentation follows the audio clock. */
#ifndef YT3D_PLAYER_H
#define YT3D_PLAYER_H

#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    const char *name;
    uint16_t width;
    uint16_t height;
    uint16_t fps;
    uint16_t quality; /* ffmpeg -q:v, lower is better */
} QualityProfile;

#define PROFILE_COUNT 3
extern const QualityProfile PROFILES[PROFILE_COUNT];

typedef enum {
    PLAYER_IDLE = 0,
    PLAYER_LOADING,
    PLAYER_PLAYING,
    PLAYER_PAUSED,
    PLAYER_ENDED,
    PLAYER_ERROR
} PlayerState;

bool player_init(void);
void player_exit(void);

void player_start(const char *video_id, uint32_t start_seconds, uint32_t ip, uint16_t port,
                  const QualityProfile *profile);
void player_stop(void);
void player_update(void);
void player_toggle_pause(void);
void player_set_volume(float volume);
float player_volume(void);

PlayerState player_state(void);
const char *player_message(void);
bool player_has_audio(void);
double player_position_seconds(void);

/* Returns false until the first frame has been decoded. */
bool player_frame(C2D_Image *image, uint16_t *width, uint16_t *height);

#endif
