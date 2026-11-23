// video.h - Video playback on top of vdec: raylib texture, audio output and A/V clock
#ifndef ELECTRA_VIDEO_H
#define ELECTRA_VIDEO_H

#include "raylib.h"
#include <stdbool.h>

typedef struct Video Video;

// One shared audio stream; only the most recently played video is audible
void video_audio_init(void);
void video_audio_shutdown(void);

Video *video_open(const char *path, char *err, int errlen);
void video_close(Video *v);

void video_update(Video *v);   // every frame, for every open video
void video_draw(Video *v, Rectangle area);   // letterboxed frame

const char *video_path(const Video *v);
const char *video_title(const Video *v);
int video_width(const Video *v);
int video_height(const Video *v);
double video_time(const Video *v);
double video_duration(const Video *v);
bool video_playing(const Video *v);
bool video_seeking(const Video *v);   // waiting for the first frame after a seek
bool video_has_audio(const Video *v);

void video_play(Video *v);
void video_pause(Video *v);
void video_seek(Video *v, double t);
double video_speed(const Video *v);
void video_set_speed(Video *v, double speed);   // 0.5..4; audio is time-stretched, not pitched up
float video_volume(const Video *v);
void video_set_volume(Video *v, float volume);

#endif
